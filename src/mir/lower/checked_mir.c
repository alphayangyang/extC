/* Checked AST -> typed MIR for the root file and direct dependencies. Unsupported operations
 * remain visible and invalidate analysis of paths which execute them. */
#include "checked_mir.h"
#include "plan.h"
#include "analysis.h"
#include "typelayer.h"
#include "derived.h"
#include "sha256.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

/* Temporary checked identities. Only numeric type and family ids survive. */
typedef struct Source {
    TypeTable *tt;
    FuncDef *func;
    Type *owner;
    Vec methodTypes; /* call-specific substitutions for a generic method */
    Primitive primitive; /* generated typed prelude operation */
    bool diagnostic; /* the display uses the terminal error stream */
    bool resume; /* synthetic step, separate from the source constructor */
    struct DispatchMethod *dispatch; /* generated from a closed table of concrete targets */
    Type *display; /* a generated read-only traversal, shared by type and visibility */
    Type *cleanup; /* synthesize a complete typed cleanup for this concrete value */
    Ctx *query; /* resolve only requested layout evidence during early selection */
    unsigned layoutDepth;
    struct Source *lexical; /* generic instance surrounding a closure literal */
    struct Source *parent; /* first edge that queued this body */
    size_t ordinal; /* index in the append-only declaration vector */
    struct Source *sibling; /* next specialization of the same source template */
} Source;

typedef struct {
    FuncDef *key;
    Source *first, *last;
} Family;

typedef struct {
    Family *slots;
    size_t capacity, indexed;
} FamilyIndex;

/** @brief Resolve a checked type in the active specialization before selecting a MIR
 * representation. */
static Type *concrete(Source *s, Type *t) {
    if (!t || !ttHasParam(t)) return t;
    FuncDef *templ = s->func ? planTemplate(s->func) : NULL;
    if (templ) t = ttSubstitute(s->tt, t, &templ->typeParams, &s->func->targs);
    if (s->methodTypes.len) t = ttSubstitute(s->tt, t, &s->func->typeParams, &s->methodTypes);
    if (s->owner) t = ttSubstitute(s->tt, t, &s->owner->sdef->typeParams, &s->owner->targs);
    return s->lexical ? concrete(s->lexical, t) : t;
}

/* Temporary reverse map owned by lowering. Analysis never sees the AST. */
typedef struct {
    MirPlace place;
    Type *type;
    MirRegionId scope;
    MirInst *pending; /* evaluated operand before its enclosing expression takes ownership */
    bool stage; /* A lent pipeline owner still needs its activity end. */
} OwnedLocal;

/* Lowering-only product. An external owner has one stable place. An acquired
 * product can instead own disjoint locals, each with ordinary MIR liveness.
 * The frame and its component table never exist in the generated program. */
typedef struct StageInput {
    struct StageInput *outer, *forwarded;
    const char *key;
    MirPlace place;
    MirPlace *parts;
    const MirRecord *layout;
    bool external, alias;
    bool *referenced; /* parallel to acquired component owners */
    size_t mark, end, remaining;
} StageInput;

typedef struct MatchBorrow {
    const char *owner;
    Vec *bindings;
    struct MatchBorrow *parent;
    MirTypeId slotType;
    MirTypeId borrowedRecord; /* containing record of a borrowed resource variant */
} MatchBorrow;

typedef struct {
    const char *name;
    MirTypeId pointer;
    const char *slot;
    bool groupOnly;
} CaptureCell;

typedef struct {
    Vec cells; /* CaptureCell, one per lexical slot shared by escaping environments */
    Vec temporaries; /* OwnedLocal, receivers and projection roots */
    Vec ended; /* bindings that can become inactive before scope exit */
    Vec owned; /* OwnedLocal, in declaration order */
    Vec reserved; /* local binding keys for partial initialization */
    StageInput *inputs;
    Expr *ownStage; /* the enclosing destination requires an owned pipeline result */
    MatchBorrow *matched;
    struct Dynamic *dynamic;
    Arena *arena;
    MirModule *moduleIR;
    MirBody *fn;
    MirOrigins *origins;
    bool leavingLoop; /* break or continue through a nursery */
    bool cancelling; /* taking a suspended procedure's close edge */
    bool diagnostic; /* route generated traversal effects to diagnostics */
    Expr *evaluating; /* the one site currently expanded by the host entry */
    Vec *staticOrigins; /* declaration identities parallel to globals during lowering */
    Vec *sources;
    FamilyIndex *families;
    Source *instance;
    Vec *definitions; /* uid - firstUid -> defining block, reused between bodies */
    SourceSpan span;
    size_t firstUid;
    struct LowerProof *proof;
    MirBlock *current;
    MirBlock *again, *done;
} Builder;

/** @brief Allocate a basic block with a body-local ID and the region active at its entry. */
static MirBlock *block(Builder *b, size_t scope) {
    MirBlock *p = arenaAllocZero(b->arena, sizeof *p);
    p->scope = scope;
    p->id = b->fn->blocks.len;
    vecInit(&p->code, b->arena, sizeof(MirInst *));
    *(MirBlock **)vecPush(&b->fn->blocks) = p;
    return p;
}

/** @brief Append an instruction to the current block and register its module-wide identity and
 * source origin. */
static MirInst *registerInst(Builder *b, MirInst *i, MirCode op, int line, const char *name) {
    i->opcode = op;
    if (mirOperation(op) == MIR_COMPUTE) i->math = mirMath(name, op);
    i->uid = b->origins->lines.len;
    *(MirBlock **)vecPush(b->definitions) = b->current;
    *(int *)vecPush(&b->origins->lines) = line;
    *(SourceSpan *)vecPush(&b->origins->spans) = b->span;
    *(MirUseOrigin *)vecPush(&b->origins->uses) = (MirUseOrigin){0};
    i->name = name;
    i->id = b->current->code.len;
    *(MirInst **)vecPush(&b->current->code) = i;
    return i;
}

/** @brief Allocate an ordinary, initially empty MIR instruction. */
static MirInst *emit(Builder *b, MirCode op, int line, const char *name) {
    return registerInst(b, arenaAllocZero(b->arena, sizeof(MirInst)), op, line, name);
}

/** @brief Index source syntax by instruction even when block order differs from uid order. */
static MirUseOrigin *useOrigin(Builder *b, MirInst *i) {
    return vecAt(&b->origins->uses, i->uid);
}

/** @brief Prefer the resolved binding identity and fall back to the identifier spelling when
 * absent. */
static const char *binding(Expr *e) {
    return planCName(e) ? planCName(e) : e->u.ident.name;
}

/** @brief Only a binding with an explicit end needs a conditional cleanup. */
static bool mayEnd(Builder *b, const char *name) {
    for (size_t k = 0; k < b->ended.len; k++)
        if (!strcmp(*(const char **)vecAt(&b->ended, k), name)) return true;
    return false;
}

typedef struct {
    AstVisit children;
    Builder *builder;
} EndScan;

/** @brief Find the environment cell corresponding to a captured binding, or NULL for an
 * ordinary local. */
static CaptureCell *captureCell(Builder *b, const char *name) {
    for (size_t i = 0; i < b->cells.len; i++) {
        CaptureCell *cell = vecAt(&b->cells, i);
        if (!strcmp(cell->name, name)) return cell;
    }
    return NULL;
}

/** @brief Preserve one binding identity even if a later use needs a longer home. */
static void captureRoot(Builder *b, Expr *v, bool groupOnly) {
    if (v->kind == EX_REF) v = v->u.ref.operand;
    else if (v->kind == EX_SLICE) v = v->u.slice.obj;
    else return;
    while (v->kind == EX_FIELD || v->kind == EX_INDEX)
        v = v->kind == EX_FIELD ? v->u.field.obj : v->u.index.obj;
    if (v->kind != EX_IDENT) return;
    const char *name = binding(v);
    CaptureCell *cell = captureCell(b, name);
    if (cell) cell->groupOnly &= groupOnly;
    else *(CaptureCell *)vecPush(&b->cells) = (CaptureCell){.name = name, .groupOnly = groupOnly};
}

/** @brief Visit value blocks in the current activation, excluding nested bodies. */
static bool scanEndExpr(void *ctx, Expr *e) {
    Builder *b = ((EndScan *)ctx)->builder;
    if (e->prefix == PREFIX_MOVE && e->u.un.operand->kind == EX_IDENT) {
        const char *key = binding(e->u.un.operand);
        if (!mayEnd(b, key)) *(const char **)vecPush(&b->ended) = key;
    }
    if (e->kind == EX_CALL || e->kind == EX_GENCALL || e->kind == EX_METHOD || e->kind == EX_ASSOC) {
        FuncDef *f = planCallee(e);
        if (e->isSpawn || (f && planIsCoro(f))) {
            Vec *args = e->kind == EX_METHOD ? &e->u.method.args :
                        e->kind == EX_GENCALL ? &e->u.gencall.args :
                        e->kind == EX_ASSOC ? &e->u.assoc.args : &e->u.call.args;
            for (size_t j = 0; j < args->len; j++) captureRoot(b, *(Expr **)vecAt(args, j), e->isSpawn);
        }
    }
    if (e->kind != EX_LAMBDA) return astWalkExprChildren(e, ctx);
    StructDef *sd = e->u.lambda.sdef;
    if (!sd || sd->fields.len != e->u.lambda.inits.len) return true;
    for (size_t i = 0; i < e->u.lambda.inits.len; i++)
        if (planRetainedCapture(*(FieldDef **)vecAt(&sd->fields, i)))
            captureRoot(b, (*(FieldInit **)vecAt(&e->u.lambda.inits, i))->value, false);
    return true;
}

static MirTypeId lowerType(MirModule *m, Source *instance, Type *t);

/** @brief Check the site’s lexical permission for a concrete default, representation or raw storage. */
static bool requiresValue(Builder *b, Type *t, const Expr *site, DerivedUse use) {
    Source *s = b->instance;
    if (!s->tt->hasRestrictedValues) return false;
    const char *scope = ttExpressionModule(site, s->func ? s->func->modName : NULL);
    return ttRestricted(s->tt, concrete(s, t), scope, use) != NULL;
}

/** @brief Require both lexical zero permission and a valid empty operation before resetting storage. */
static bool resetsOnDrop(Builder *b, MirTypeId id, Expr *target) {
    if (requiresValue(b, target->type, target, DERIVE_ZERO)) return false;
    MirValueCapabilities caps = mirClassifyValue(b->moduleIR, id);
    return caps.empty == MIR_PROTOCOL_DECLARED ||
           (caps.emptyOp != MIR_GAP && (caps.empty == MIR_PROTOCOL_TRIVIAL ||
                                            caps.empty == MIR_PROTOCOL_DERIVED));
}

/** @brief Collect ends before lowering any exit, including earlier loop edges. */
static bool scanEndStmt(void *ctx, Stmt *s) {
    AstVisit *visit = ctx;
    Builder *b = ((EndScan *)ctx)->builder;
    if (s->kind == ST_DROP && !resetsOnDrop(b, lowerType(b->moduleIR, b->instance, s->u.drop_.target->type), s->u.drop_.target)) {
        const char *key = binding(s->u.drop_.target);
        if (!mayEnd(b, key)) *(const char **)vecPush(&b->ended) = key;
    }
    return astWalkStmtChildren(s, visit);
}


/** @brief Resolve the same concrete payload type for layout and protocol calls. */
static Type *payloadType(Source *instance, Type *t, size_t tag, size_t k) {
    Variant *v = *(Variant **)vecAt(&t->edef->variants, tag);
    Type *field = *(Type **)vecAt(&v->types, k);
    if (instance->query)
        return ttQueryMember(instance->tt, instance->query, t, field, v->line);
    if (t->targs.len)
        field = ttSubstitute(instance->tt, field, &t->edef->typeParams, &t->targs);
    return concrete(instance, field);
}

/** @brief Specialize positional payloads before publishing a complete enum layout. */
static void enumLayout(MirModule *m, Source *instance, MirTypeId id, Type *t) {
    TypeDef *def = t->edef;
    if (!def || def->typeParams.len != t->targs.len || !def->variants.len) return;
    size_t count = def->variants.len;
    MirVariant *items = arenaAlloc(m->arena, count * sizeof *items);
    for (size_t j = 0; j < count; j++) {
        Variant *v = *(Variant **)vecAt(&def->variants, j);
        size_t n = v->types.len;
        MirTypeId *types = n ? arenaAlloc(m->arena, n * sizeof *types) : NULL;
        for (size_t k = 0; k < n; k++) {
            Type *field = payloadType(instance, t, j, k);
            if (!field) return;
            types[k] = lowerType(m, instance, field);
        }
        items[j] = (MirVariant){v->name, n, types, NULL};
    }
    mirDefineEnum(m, id, items, count);
}

/** @brief Intern the concrete source type and supply the layouts needed by MIR for its values. */
static MirTypeId lowerType(MirModule *m, Source *instance, Type *t) {
    t = concrete(instance, t);
    if (!t) return 0;
    MirType d = {0};
    Vec *args = NULL;
    switch (t->kind) {
    case TY_VALUE: return 0; /* erased by instance selection */
    case TY_NEVER: d.kind = MT_NEVER; d.name = "never"; break;
    case TY_VOID: d.kind = MT_VOID; d.name = "void"; break;
    case TY_BUILTIN:
        d.kind = MT_BUILTIN;
        d.name = t->scalarBase ? t->scalarBase->name : t->name;
        d.nominal = t->scalarBase ? t->name : NULL;
        if (t->scalarParent) {
            d.scalarParent = lowerType(m, instance, t->scalarParent);
            d.unaryOps = t->unaryOps;
            if (d.scalarParent && t->scalarParent->scalarBase)
                d.unaryOps &= mirType(m, d.scalarParent)->unaryOps;
        }
        d.hiddenRepresentation = t->edef && t->edef->sealed;
        if (d.scalarParent && mirType(m, d.scalarParent)->hiddenRepresentation) d.hiddenRepresentation = true;
        if (t->scalarBase && t->valueDomain) d.allowed = t->valueDomain->allowed;
        break;
    case TY_STRUCT: case TY_GENERIC: {
        FuncDef *producer = t->sdef ? planCoroOf(t->sdef) : NULL;
        Type *signature = producer ? planCoroRetProto(producer) : t;
        if (signature && (isProtoType(signature, "coroutine", 1) || isProtoType(signature, "coroutine", 2))) {
            MirTypeId pair[2];
            pair[0] = lowerType(m, instance, *(Type **)vecAt(&signature->targs, 0));
            pair[1] = lowerType(m, instance, *(Type **)vecAt(&signature->targs, signature->targs.len - 1));
            return mirInternType(m, (MirType){.kind = MT_COROUTINE, .name = "handle", .argCount = 2, .argIds = pair});
        }
        d.kind = MT_RECORD;
        d.fixedLayout = t->sdef && t->sdef->frozen;
        d.hiddenRepresentation = t->sdef && t->sdef->derived && t->sdef->derived->sealed;
        d.name = t->name;
        if (ttIsViewType(t)) {
            d.writable = t->mut;
            Type *item = concrete(instance, *(Type **)vecAt(&t->targs, 0));
            d.kind = item && item->kind == TY_BUILTIN && ttIs(item, "u8") ? MT_BYTES : MT_VIEW;
            d.element = lowerType(m, instance, item);
            break;
        }
        if (t->sdef && anLamSig(t->sdef)) {
            /* This nominal environment can be shared by several instantiations
             * of the surrounding body. Select its concrete capture layout. */
            size_t n = t->sdef->fields.len;
            MirTypeId *ids = n ? arenaAlloc(m->arena, n * sizeof *ids) : NULL;
            for (size_t j = 0; j < n; j++) {
                FieldDef *field = *(FieldDef **)vecAt(&t->sdef->fields, j);
                ids[j] = lowerType(m, instance, field->type);
            }
            d.argCount = n;
            d.argIds = ids;
        } else if (t->kind == TY_GENERIC) args = &t->targs;
        break;
    }
    case TY_ENUM: d.kind = MT_ENUM; d.name = t->name; args = &t->targs; break;
    case TY_PARAM: d.kind = MT_PARAM; d.name = t->param; break;
    case TY_DYN: d.kind = MT_DYNAMIC; d.name = t->name; break;
    case TY_ANY: d.kind = MT_ANY; d.name = "any"; break;
    case TY_REF:
        d.kind = MT_REF;
        d.element = lowerType(m, instance, t->inner);
        d.writable = t->mut;
        d.nullable = t->nullable;
        break;
    case TY_ARRAY:
        d.kind = MT_ARRAY;
        d.element = lowerType(m, instance, t->inner);
        d.length = t->asize;
        args = &t->targs; /* optional compile-time index type, no stored metadata */
        break;
    case TY_FN:
        d.kind = MT_FUNCTION;
        d.element = lowerType(m, instance, t->ret);
        args = &t->params;
        break;
    case TY_UNRESOLVED: case TY_ERROR: return 0;
    }
    if (args && args->len) {
        MirTypeId *ids = arenaAlloc(m->arena, args->len * sizeof *ids);
        for (size_t k = 0; k < args->len; k++) ids[k] = lowerType(m, instance, *(Type **)vecAt(args, k));
        d.argCount = args->len;
        d.argIds = ids;
    }
    size_t before = m->types.len;
    MirTypeId id = mirInternType(m, d);
    unsigned flags = 0;
    ProviderFamily family = PROVIDER_DATA;
    if (d.kind == MT_RECORD && t->sdef) {
        /* Use an identity assigned by method synthesis. A spelling or a
         * compatible user record cannot grant ownership privileges. */
        if (t->kind == TY_GENERIC && t->targs.len == 1) {
            for (size_t j = 0; j < t->sdef->methods.len; ++j) {
                FuncDef *method = *(FuncDef **)vecAt(&t->sdef->methods, j);
                const ProviderMethod *binding = providerMethod(planProvider(method));
                if (binding) { family = binding->role; break; }
            }
        }
        if (t->sdef->copyMethod) flags |= MIR_VALUE_COPY;
        if (t->sdef->cloneMethod) flags |= MIR_VALUE_CLONE;
        if (t->sdef->releaseMethod) flags |= MIR_VALUE_RELEASE;
        if (t->sdef->releaseMethod && (t->sdef->releaseMethod->resourceProtocol & RP_DEFER))
            flags |= MIR_VALUE_DEFER;
        if (t->sdef->emptyMethod) flags |= MIR_VALUE_EMPTY;
        if (t->sdef->takeMethod) flags |= MIR_VALUE_TAKE;
        if (t->sdef->swapMethod) flags |= MIR_VALUE_SWAP;
        if (t->sdef->noCopy) flags |= MIR_VALUE_EXCLUSIVE;
        if (providerHas(family, PF_RELEASE)) flags |= MIR_VALUE_RELEASE;
        if (providerHas(family, PF_CLONE)) flags |= MIR_VALUE_CLONE;
    }
    unsigned declared = flags;
    if (d.kind == MT_ARRAY && d.element)
        flags |= mirValueObligations(m, d.element).effective;
    if (id && id >= before && d.kind == MT_ENUM && instance->layoutDepth < 32) {
        Source nested = *instance;
        nested.layoutDepth++;
        enumLayout(m, &nested, id, t);
    }
    /* Enter the nominal id first. A recursive field finds it above and
     * stops here. Bound expanding generic families independently. */
    if (id && id >= before && d.kind == MT_RECORD && t->sdef && instance->layoutDepth < 32) {
        Source owner = {.tt = instance->tt, .owner = t->kind == TY_GENERIC ? t : NULL,
                        .query = instance->query, .layoutDepth = instance->layoutDepth + 1};
        Vec *fields = &t->sdef->fields;
        bool sync = providerHas(family, PF_STATE);
        size_t count = fields->len + sync;
        MirField *members = count ? arenaAlloc(m->arena, count * sizeof *members) : NULL;
        for (size_t k = 0; k < fields->len; k++) {
            FieldDef *fd = *(FieldDef **)vecAt(fields, k);
            Type *item = owner.query ? ttQueryMember(owner.tt, owner.query, t, fd->type, fd->line) : fd->type;
            members[k] = (MirField){fd->name, anLamSig(t->sdef) ? d.argIds[k] : lowerType(m, &owner, item)};
        }
        if (sync) {
            MirTypeId byte = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "u8"});
            MirTypeId slot = mirInternType(m, (MirType){.kind = MT_REF, .element = byte, .writable = true, .nullable = true});
            members[fields->len] = (MirField){"$state", slot};
        }
        if (mirDefineRecord(m, id, members, count)) {
            MirRecord *record = vecAt(&m->records, id);
            if (t->kind == TY_STRUCT && !strcmp(t->name, "domain")) record->role = PROVIDER_DOMAIN;
            if (t->kind == TY_STRUCT && !strcmp(t->name, "unit")) record->role = PROVIDER_UNIT;
            if (family != PROVIDER_DATA) record->role = family;
            /* A checked inline backing belongs to its containing position.
             * Record declared contracts even when the method is not called here. */
            bool *arrays = NULL;
            for (size_t k = 0; k < t->sdef->methods.len; k++) {
                FuncDef *method = *(FuncDef **)vecAt(&t->sdef->methods, k);
                if (!method->checkedInvalidation || !method->invalidates) continue;
                size_t pos = mirFieldIndex(record, method->invalidates);
                if (pos == SIZE_MAX || mirType(m, members[pos].type)->kind != MT_ARRAY) continue;
                if (!arrays) arrays = arenaAllocZero(m->arena, count * sizeof *arrays);
                arrays[pos] = true;
            }
            record->checkedArrays = arrays;
            MirBoundary *slots = NULL;
            bool *hidden = sync ? arenaAllocZero(m->arena, count * sizeof *hidden) : NULL;
            if (sync) hidden[fields->len] = true;
            for (size_t k = 0; k < fields->len; k++) {
                FieldDef *fd = *(FieldDef **)vecAt(fields, k);
                if (fd->isPrivate) {
                    if (!hidden) hidden = arenaAllocZero(m->arena, count * sizeof *hidden);
                    hidden[k] = true;
                }
                if (!fd->hasEffects) continue;
                if (!slots) slots = arenaAllocZero(m->arena, count * sizeof *slots);
                slots[k] = (MirBoundary){.specified = true, .freshResult = fd->effRetFresh,
                    .noTrap = fd->effNoTrap, .thread = 1, .addresses = fd->effAddrMask,
                    .contents = fd->effContMask};
            }
            record->slots = slots;
            record->privateFields = hidden;
            record->nominalWrapper = !!t->sdef->derived;
            record->ownsStorage = t->sdef->owning;
            record->closureEnv = anLamSig(t->sdef) != NULL;
            if (record->closureEnv) {
                bool *writable = NULL;
                for (size_t k = 0; k < fields->len; k++) {
                    LamMode mode = (*(FieldDef **)vecAt(fields, k))->captureMode;
                    if (!mutableSnapshot(mode)) continue;
                    if (!writable) writable = arenaAllocZero(m->arena, count * sizeof *writable);
                    writable[k] = true;
                }
                record->mutableCaptures = writable;
            }
        }
        for (size_t k = 0; k < fields->len; k++)
            flags |= mirValueObligations(m, members[k].type).effective;
    }
    if (flags && id) {
        MirValueObligations *facts = vecAt(&m->obligations, id);
        facts->declared |= declared;
        facts->effective |= flags;
    }
    return id;
}

/** @brief Lower a concrete type for a metadata query, returning zero for an incomplete application. */
MirTypeId mirQueryType(TypeTable *tt, Ctx *ctx, MirModule *m, Type *t) {
    Source source = {.tt = tt, .query = ctx};
    return t && !t->forming && !ttHasParam(t) ? lowerType(m, &source, t) : 0;
}

/** @brief Reflection and code generation classify the same concrete type. */
CapabilityAnswer mirQueryCapability(TypeTable *tt, Ctx *ctx, void **cache, Type *t, const char *key) {
    MirModule *m = *cache;
    if (!m) {
        m = arenaAllocZero(tt->arena, sizeof *m);
        mirInitModule(m, tt->arena);
        *cache = m;
    }
    MirTypeId id = mirQueryType(tt, ctx, m, t);
    MirValueCapabilities caps = mirClassifyValue(m, id);
    MirProtocolSource what;
    if (!strcmp(key, "copy")) what = caps.copy;
    else if (!strcmp(key, "clone")) what = caps.clone;
    else if (!strcmp(key, "take")) what = caps.take;
    else if (!strcmp(key, "empty")) what = caps.empty;
    else if (!strcmp(key, "swap")) what = caps.swap;
    else if (!strcmp(key, "release")) what = caps.release;
    else if (!strcmp(key, "declaresRelease"))
        return (caps.obligations.declared & (MIR_VALUE_RELEASE | MIR_VALUE_DROP)) ? CAP_YES : CAP_NO;
    else if (!strcmp(key, "needsRelease"))
        return (caps.obligations.effective & MIR_VALUE_RELEASE) ? CAP_YES : CAP_NO;
    else if (!strcmp(key, "trivialCopy")) return caps.copy == MIR_PROTOCOL_TRIVIAL ? CAP_YES : CAP_NO;
    else if (!strcmp(key, "plainCopy"))
        return caps.copy == MIR_PROTOCOL_TRIVIAL && !caps.obligations.effective &&
               mirShape(m, id) == MIR_PLAIN ? CAP_YES : CAP_NO;
    else if (!strcmp(key, "localSwapOnly")) return caps.localSwapOnly ? CAP_YES : CAP_NO;
    else return CAP_UNKNOWN;
    if (!id || what == MIR_PROTOCOL_UNRESOLVED) return CAP_UNRESOLVED;
    return what >= MIR_PROTOCOL_TRIVIAL ? CAP_YES : CAP_NO;
}

/** @brief Construct an explicit transfer at the operand evaluation point. */
static MirInst *explicitTransfer(Builder *b, Expr *e);
/** @brief Invoke a selected resource protocol through the native call ABI. */
static MirInst *hookCall(Builder *b, Type *owner, FuncDef *f, int line, MirInst *first, MirInst *second);
/** @brief Deliver an owned value to a destination. */
static MirInst *ownedExpr(Builder *b, Expr *e, bool returning);
static MirInst *moveValue(Builder *b, Expr *e);

/** @brief Consuming the sole field consumes the complete wrapper. The source
 * must be an owned result, never a borrowed receiver or nested place. */
static bool consumeRepresentation(Expr *e) {
    if (e->kind != EX_FIELD || !e->u.field.representationOf) return false;
    Expr *v = e->u.field.obj;
    if (!v->type || v->type->kind == TY_REF) return false;
    return v->prefix == PREFIX_MOVE || v->prefix == PREFIX_TAKE || v->prefix == PREFIX_CLONE ||
           v->kind == EX_STRUCTLIT || v->kind == EX_CALL || v->kind == EX_ASSOC ||
           v->kind == EX_GENCALL || v->kind == EX_METHOD;
}
/** @brief Release a fresh temporary once a synchronous call has borrowed it. */
static void finishArgument(Builder *b, Expr *source, MirInst *arg, bool converted);
static MirPlace snapshot(Builder *b, MirInst *v, int line);
static void releaseValue(Builder *b, Type *t, MirPlace p, int line, MirRegionId scope, bool enqueue);

static void retireLocal(Builder *b, OwnedLocal slot, int line, bool temporary);

/** @brief Only the expression that acquired a temporary may retire it. */
static void finishReceivers(Builder *b, size_t start, int line) {
    while (b->temporaries.len > start) {
        OwnedLocal *tmp = vecAt(&b->temporaries, b->temporaries.len - 1);
        retireLocal(b, *tmp, line, true);
        b->temporaries.len--;
    }
}

/** @brief A pattern names borrowed payloads. Keep their owner live through the arm. */
static bool matchBorrow(Builder *b, const char *key, bool owner) {
    for (MatchBorrow *p = b->matched; p; p = p->parent) {
        if (owner && p->owner && !strcmp(key, p->owner)) return true;
        for (size_t n = 0; n < p->bindings->len; n++)
            if (!strcmp(key, *(const char **)vecAt(p->bindings, n))) return true;
    }
    return false;
}

static MirInst *carry(Builder *b, MirInst *v, int line);

static MirInst *rawExpr(Builder *b, Expr *e);
static MirInst *functionValue(Builder *b, Expr *e, FuncDef *f, bool empty);
static MirInst *constructOption(Builder *b, Expr *e, const Construction *p);
static MirInst *boxDynamic(Builder *b, MirTypeId family, Type *type, MirInst *value, int line);
static const MirDecl *dispatchDecl(Builder *b, Expr *e, MirTypeId family);
static MirInst *dynamicReceiver(Builder *b, Expr *e, MirTypeId family);
typedef enum { DYN_METHOD, ANY_UNBOX, ANY_SHOW, ANY_EQUAL, ANY_SNAPSHOT, CORO_NEXT, CORO_SEND, CORO_VALUE, CORO_CLOSE, CORO_DRAIN } DynamicOp;
static const MirDecl *coroutineDriver(Builder *b, MirTypeId family, int proto, int line);
static void captureArguments(Builder *b);
static void suspendBody(Builder *b, Stmt *s);
static MirInst *anyOperation(Builder *b, DynamicOp op, MirInst *x, MirInst *y, Type *target, int line);

/** @brief Lower a typed expression, preserving its span and distinguishing immediate
 * consumption from a value carried across blocks. */
static MirInst *exprForUse(Builder *b, Expr *e, bool immediateUse) {
    if (!e) return NULL;
    size_t start = b->temporaries.len;
    SourceSpan saved = b->span;
    if (e->span.end) b->span = e->span;
    MirInst *v = rawExpr(b, e);
    b->span = saved;
    if (!b->current || !v) {
        if (b->current) finishReceivers(b, start, e->line);
        else b->temporaries.len = start;
        return NULL; /* a block with no normal successor, or a void continuation */
    }
    if (e->kind == EX_NEW && planNewAsBuffer(e))
        v->typeId = lowerType(b->moduleIR, b->instance, planAssocOwner(e));
    else if ((e->kind != EX_LAMBDA || !planLamFnPtr(e)) && !(v->opcode == MIR_BINARY && v->typeId)) {
        /* A generic method may have no expression type until specialization.
         * Preserve the concrete signature already selected for its receiver. */
        MirTypeId type = lowerType(b->moduleIR, b->instance, e->type);
        if (type || !mirProviderCall(v)) v->typeId = type;
    }
    if (!v->typeId && v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL) {
        for (size_t j = 0; j < b->fn->params.len; j++) {
            MirParam *p = vecAt(&b->fn->params, j);
            if (!strcmp(p->binding, v->place.key)) v->typeId = p->typeId;
        }
    }
    if (v->opcode == MIR_CALL && !v->typeId) {
        /* An operation on a type parameter can acquire its result type
         * only when the concrete receiver selects a method. */
        const MirCallSite *site = mirCallSite(b->moduleIR, v);
        const MirDecl *d = site ? mirDecl(b->moduleIR, site->declId) : NULL;
        if (d && d->abi == MIR_ABI_NATIVE) v->typeId = d->returnType;
        else if (site && site->signature)
            v->typeId = mirType(b->moduleIR, site->signature)->element;
    }
    if (e->type && e->type->kind == TY_NEVER) {
        b->temporaries.len = start;
        return v;
    }
    v = carry(b, v, e->line);
    /* Materialize only this use as a code pointer. The source expression
     * was evaluated normally, including calls, bounds and ownership checks. */
    if (e->kind != EX_LAMBDA && planLamFnPtr(e)) {
        Type *t = concrete(b->instance, e->type);
        StructDef *sd = t && t->kind == TY_STRUCT ? t->sdef : NULL;
        if (!sd || !anLamSig(sd) || sd->fields.len || sd->methods.len != 1)
            return emit(b, MIR_GAP, e->line, "capturing-function-pointer");
        finishReceivers(b, start, e->line);
        return functionValue(b, e, *(FuncDef **)vecAt(&sd->methods, 0), true);
    }
    if (e->fromMethod) {
        MirInst *result = hookCall(b, concrete(b->instance, e->fromTarget), e->fromMethod, e->line, v, NULL);
        finishArgument(b, e, v, false);
        finishReceivers(b, start, e->line);
        return carry(b, result, e->line);
    }
    if (planAnyBox(e)) {
        MirTypeId any = mirInternType(b->moduleIR, (MirType){.kind = MT_ANY, .name = "any"});
        v = boxDynamic(b, any, concrete(b->instance, e->type), v, e->line);
        finishReceivers(b, start, e->line);
        return v;
    }
    if (planAnyTo(e)) {
        v = anyOperation(b, ANY_UNBOX, v, NULL, concrete(b->instance, (Type *)planAnyTo(e)), e->line);
        finishReceivers(b, start, e->line);
        return v;
    }
    if (e->prefix == PREFIX_CLONE) useOrigin(b, v)->form = MIR_FROM_CLONE;
    if (v->opcode == MIR_LOAD && e->kind == EX_IDENT) {
        MirSourceForm form = MIR_FROM_LOCAL;
        for (size_t j = 0; j < b->fn->params.len; j++) {
            MirParam *p = vecAt(&b->fn->params, j);
            if (v->place.kind == MP_LOCAL && !strcmp(p->binding, v->place.key)) form = MIR_FROM_PARAM;
        }
        useOrigin(b, v)->form = v->place.kind == MP_LOCAL && !matchBorrow(b, v->place.key, false) ?
                                form : MIR_FROM_PLACE;
    } else if (consumeRepresentation(e)) useOrigin(b, v)->form = MIR_FROM_RESULT;
    else if (e->kind == EX_FIELD || e->kind == EX_DEREF || e->kind == EX_INDEX)
        useOrigin(b, v)->form = MIR_FROM_PLACE;
    if (b->temporaries.len > start) {
        /* Forward borrowed storage through a synchronous chain, including
         * aggregate and option results such as make().split(sep).get(0)!.
         * The enclosing expression owns the pending cleanups. A stored
         * view still expires with its temporary owner. */
        const MirType *type = mirType(b->moduleIR, v->typeId);
        if ((e->pipeStage && !immediateUse && type &&
             (mirIsView(type) || type->kind == MT_REF || mirBorrowedAggregate(b->moduleIR, v->typeId))) ||
            e->kind == EX_REF || (useOrigin(b, v)->form == MIR_FROM_PLACE &&
            (mirValueObligations(b->moduleIR, v->typeId).effective & MIR_VALUE_RELEASE)))
            emit(b, MIR_GAP, e->line, "borrowed-temporary");
        else if (immediateUse && !e->isSpawn &&
                 (mirIsView(type) || (type && type->kind == MT_REF) || mirBorrowedAggregate(b->moduleIR, v->typeId))) {
            /* Standard string construction copies the bytes into fresh storage.
             * Its internal pointers do not borrow the operands. Release those
             * receivers before evaluating the next argument or writing output. */
            PlanOutput output = planDeclaredOutput(planCallee(e));
            if (output != OUTPUT_STRING_FROM && output != OUTPUT_STRING_APPEND)
                return carry(b, v, e->line);
        }
        finishReceivers(b, start, e->line);
    }
    return carry(b, v, e->line);
}

/** @brief Lower an expression whose result may need to survive the current block. */
static MirInst *expr(Builder *b, Expr *e) {
    return exprForUse(b, e, false);
}

/** @brief Describe a local place by binding identity without emitting an access. */
static MirPlace local(const char *key) {
    return (MirPlace){.kind = MP_LOCAL, .key = key};
}

/** @brief Give an operand one private local in its defining block, before
 * any Arena transition. The originating expression dominates later uses. */
static MirPlace saveAcross(Builder *b, MirInst *v, MirBlock *def, int line) {
    MirBlock *use = b->current;
    const MirType *type = mirType(b->moduleIR, v->typeId);
    /* Only expression splits cross blocks here. The defining block dominates
     * this use and its branch stays in the same Arena. Append before its
     * terminator, after any field initializers already evaluated there. */
    MirPlace slot = local(arenaPrintf(b->arena, "$carry%zu", b->origins->lines.len));
    b->current = def;
    MirInst *save = emit(b, MIR_STORE, line, NULL);
    save->place = slot;
    save->declaration = true;
    save->typeId = v->typeId;
    save->value = v;
    save->isRef = type && type->kind == MT_REF;
    /* The later expression may have entered a child Arena. Keep the
     * transitions last, including when several operands cross this edge. */
    while (save->id) {
        MirInst *prev = *(MirInst **)vecAt(&def->code, save->id - 1);
        if (!mirScopeChange(prev)) break;
        *(MirInst **)vecAt(&def->code, save->id) = prev;
        prev->id = save->id--;
        *(MirInst **)vecAt(&def->code, save->id) = save;
    }
    b->current = use;
    return slot;
}

/** @brief Preserve an earlier operand across a later operand's short-circuit branch. */
static MirInst *carry(Builder *b, MirInst *v, int line) {
    if (!v) return NULL;
    MirBlock *use = b->current;
    MirBlock *def = *(MirBlock **)vecAt(b->definitions, v->uid - b->firstUid);
    if (def == use) return v;
    const MirType *type = mirType(b->moduleIR, v->typeId);
    if (type && type->kind == MT_VOID) return v;
    /* A step's completion flag is a constant even after a split cleanup. */
    if (v->opcode == MIR_BOOL && b->fn->decl->resumes) {
        MirInst *copy = emit(b, MIR_BOOL, mirLine(b->origins, v->uid), NULL);
        copy->typeId = v->typeId;
        copy->data.boolean = v->data.boolean;
        return copy;
    }
    /* Preserve literal range information for narrow arguments. */
    if (v->opcode == MIR_INT) {
        MirInst *copy = emit(b, MIR_INT, mirLine(b->origins, v->uid), NULL);
        copy->typeId = v->typeId;
        copy->data.integer = v->data.integer;
        return copy;
    }
    MirPlace slot = saveAcross(b, v, def, line);
    MirInst *load = emit(b, MIR_LOAD, line, NULL);
    load->place = slot;
    load->typeId = v->typeId;
    useOrigin(b, load)->form = useOrigin(b, v)->form;
    return load;
}

/** @brief Bring arguments or array elements into the current block without reevaluation. */
static void carryInputs(Builder *b, Vec *inputs, int line) {
    for (size_t j = 0; j < inputs->len; j++) {
        MirInst **arg = vecAt(inputs, j);
        *arg = carry(b, *arg, line);
    }
}

/** @brief Emit a typed place operation and attach its base, projection and access metadata. */
static MirInst *accessPlace(Builder *b, MirCode op, int line, MirPlace p, MirTypeId typeId) {
    p.base = carry(b, p.base, line);
    p.subscript = carry(b, p.subscript, line);
    MirInst *i = emit(b, op, line, NULL);
    i->typeId = typeId;
    i->place = p;
    return i;
}

/** @brief Borrow a private place for initialization or a compiler-selected method. */
static MirInst *placeAddress(Builder *b, MirPlace p, MirTypeId id, int line, bool mut) {
    MirTypeId ref = mirInternType(b->moduleIR, (MirType){.kind = MT_REF, .element = id, .writable = mut});
    MirInst *addr = accessPlace(b, MIR_ADDR, line, p, ref);
    addr->isRef = true;
    return addr;
}

/** @brief Choose the MIR reference type for the addressed place after substituting its concrete
 * type. */
static MirTypeId addressType(Builder *b, Type *type, MirPlace place) {
    /* An implicit address of a projected field inherits its base's permissions. */
    const MirType *base = place.base ? mirType(b->moduleIR, place.base->typeId) : NULL;
    bool writable = !base || (base->kind != MT_REF && !mirIsView(base)) || base->writable;
    if (place.kind == MP_GLOBAL)
        writable = ((MirGlobal *)vecAt(&b->moduleIR->globals, place.globalId))->writable;
    return mirInternType(b->moduleIR, (MirType){
        .kind = MT_REF, .element = lowerType(b->moduleIR, b->instance, type), .writable = writable});
}

static const MirDecl *cleanupDecl(Builder *b, Type *t, MirTypeId id);

/** @brief A build-time call is a typed constant in the product. While building the
 * runner each corresponding slot is written once then read by dependent calls. */
static MirPlace buildPlace(Builder *b, int id) {
    MirModule *m = b->moduleIR;
    for (size_t j = 0; j < m->globals.len; j++)
        if (((MirGlobal *)vecAt(&m->globals, j))->buildSlot == 1 + (size_t)id)
            return (MirPlace){.kind = MP_GLOBAL, .globalId = j};
    const CtSite *site = planCtAt(id);
    if (!m->modules.len) *(const char **)vecPush(&m->modules) = "<build>";
    MirGlobal g = {.name = arenaPrintf(m->arena, "$build%d", id), .owner = SIZE_MAX,
        .buildSlot = (size_t)id + 1, .line = site->line, .writable = m->runnerSlots != 0,
        .declaredConstant = !m->runnerSlots, .anonymousValue = true, .typeId = lowerType(m, b->instance, site->siteType)};
    if (!m->runnerSlots) g.packedBytes = planCtResult(id, &g.byteCount);
    size_t index = m->globals.len;
    *(PlanStaticBinding *)vecPush(b->staticOrigins) = (PlanStaticBinding){0};
    *(MirGlobal *)vecPush(&m->globals) = g;
    return (MirPlace){.kind = MP_GLOBAL, .globalId = index};
}

/** @brief A top-level declaration is shared. A block static belongs to one concrete body. */
static const MirDecl *resolveDecl(Builder *b, FuncDef *f, Type *owner);

/** @brief A static callback uses the same address and adapter as a local value. */
static const MirDecl *staticTarget(void *context, Expr *init) {
    Builder *b = context;
    const MirDecl *d = resolveDecl(b, planCallee(init), NULL);
    if (d) (*(MirDecl **)vecAt(&b->moduleIR->declarations, d->id))->addressed = true;
    return d;
}

/** @brief Turn a checked static binding into the corresponding global place. */
static MirPlace staticPlace(Builder *b, PlanStaticBinding binding) {
    GlobalDef *top = binding.moduleSlot;
    Stmt *localSlot = binding.blockSlot;
    MirModule *m = b->moduleIR;
    MirBodyId owner = top ? SIZE_MAX : b->fn->id;
    for (size_t j = 0; j < b->staticOrigins->len; j++) {
        PlanStaticBinding *key = vecAt(b->staticOrigins, j);
        MirGlobal *g = vecAt(&m->globals, j);
        if (key->moduleSlot == top && key->blockSlot == localSlot && g->owner == owner)
            return (MirPlace){.kind = MP_GLOBAL, .globalId = j};
    }
    Type *type = concrete(b->instance, top ? top->ann : localSlot->type);
    if (!type) return (MirPlace){0};
    MirGlobal g = {.owner = owner, .name = top ? top->name : localSlot->u.var.name,
                   .declaredConstant = top && top->isConst,
                   .writable = top ? top->mut : localSlot->u.var.mut,
                   .line = top ? top->line : localSlot->line,
                   .typeId = lowerType(m, b->instance, type)};
    Expr *init = top ? top->init : localSlot->u.var.init;
    int build = planCtBinding(top);
    if (build >= 0) {
        if (m->runnerSlots) {
            g.writable = true;
            g.declaredConstant = false;
            g.runnerSource = 1 + buildPlace(b, build).globalId;
        } else {
            g.buildSlot = 1 + (size_t)build;
            g.packedBytes = planCtResult(build, &g.byteCount);
        }
    }
    const char *error = NULL;
    if (top && top->moduleBits) {
        size_t n = (size_t)top->ann->asize;
        MirConstant *items = arenaAlloc(m->arena, n * sizeof *items);
        for (size_t i = 0; i < n; i++)
            items[i] = (MirConstant){.kind=MC_BITS, .bits=top->moduleBits[i]};
        g.initial = (MirConstant){.kind=MC_ARRAY, .childCount=n, .children=items};
    } else if (build < 0) error = mirFoldStatic(m, g.typeId, init, &g.initial, staticTarget, b);
    if (error) {
        emit(b, MIR_GAP, g.line, arenaPrintf(m->arena, "static-initializer %s: %s", g.name, error));
        return (MirPlace){0};
    }
    const char *name = top ? top->modName : b->instance->func->modName;
    if (!name) name = "<root>";
    while (g.moduleId < m->modules.len &&
           strcmp(*(const char **)vecAt(&m->modules, g.moduleId), name)) g.moduleId++;
    if (g.moduleId == m->modules.len) *(const char **)vecPush(&m->modules) = name;
    if (mirValueObligations(m, g.typeId).effective & MIR_VALUE_RELEASE)
        g.cleanup = 1 + cleanupDecl(b, type, g.typeId)->id;
    MirGlobalId id = m->globals.len;
    *(PlanStaticBinding *)vecPush(b->staticOrigins) = binding;
    *(MirGlobal *)vecPush(&m->globals) = g;
    return (MirPlace){.kind = MP_GLOBAL, .globalId = id};
}

/** @brief Snapshot a view receiver before evaluating a subscript. A
 * borrowed descriptor and the storage it names have separate lifetimes. */
static MirInst *viewReceiver(Builder *b, Expr *obj, Type *type, bool immediateUse) {
    MirInst *v = exprForUse(b, obj, immediateUse);
    if (type->kind != TY_REF) return v;
    MirPlace at = {.kind = MP_DEREF, .base = v};
    MirInst *load = accessPlace(b, MIR_LOAD, obj->line, at, lowerType(b->moduleIR, b->instance, type->inner));
    load->isRef = true;
    return load;
}

/** @brief Do not turn a projected temporary into the address of an unrelated copy. */
static bool assertionOnPlace(Expr *e) {
    if (e->kind != EX_SIGN) return false;
    do { e = e->u.sign.operand; } while (e->kind == EX_SIGN);
    return e->kind == EX_IDENT || e->kind == EX_FIELD || e->kind == EX_INDEX || e->kind == EX_DEREF;
}

/* Evaluate the base and index once, before the assignment source. A
 * projection of an aggregate variable must address the original storage. */
static MirPlace unwrapPlace(Builder *b, Expr *e);
static MirPlace lowerPlace(Builder *b, Expr *e);

/** @brief Evaluate a projection receiver once. An update uses the same
 * storage for every inherited field, including a subscript or call base. */
static MirInst *projectionBase(Builder *b, Expr *obj, Type *t, bool address) {
    MirInst *base;
    if (t->kind == TY_REF) base = expr(b, obj);
    else if ((obj->kind == EX_CALL || obj->kind == EX_ASSOC || obj->stageValue) && obj != b->evaluating && planCtSite(obj) >= 0) {
        /* Constant data has a place. Copying a whole table for one lookup can
         * exceed the target stack even when its backing data is static. */
        MirPlace root = buildPlace(b, planCtSite(obj));
        base = accessPlace(b, MIR_ADDR, obj->line, root, addressType(b, t, root));
        base->isRef = true;
    }
    else if (obj->kind == EX_DEREF) base = expr(b, obj->u.deref.operand);
    else if (obj->kind == EX_IDENT || obj->kind == EX_FIELD || obj->kind == EX_INDEX || assertionOnPlace(obj)) {
        MirPlace root = lowerPlace(b, obj);
        if (!root.kind) return NULL;
        base = accessPlace(b, MIR_ADDR, obj->line, root, addressType(b, t, root));
        base->isRef = true;
    } else {
        base = expr(b, obj);
        if (!base) return NULL;
        bool release = mirValueObligations(b->moduleIR, base->typeId).effective & MIR_VALUE_RELEASE;
        if (release || address) {
            MirPlace slot = snapshot(b, base, obj->line);
            if (release) *(OwnedLocal *)vecPush(&b->temporaries) =
                (OwnedLocal){slot, t, b->current->scope, NULL, false};
            base = accessPlace(b, MIR_ADDR, obj->line, slot, addressType(b, t, slot));
            base->isRef = true;
        }
    }
    return base;
}

/** @brief Resolve only checked lexical names, including the hidden base
 * of a component projection. A component is never looked up by ordinal
 * outside the product selected by its own lexical binder. */
static StageInput *stageSource(Builder *b, Expr *e, MirPlace *place) {
    if (!b->inputs) return NULL;
    if (!e || (e->tupleProjection && e->kind != EX_FIELD)) return NULL;
    Expr *base = e->tupleProjection ? e->u.field.obj : e;
    if (base->kind != EX_IDENT) return NULL;
    const char *key = binding(base);
    for (StageInput *s = b->inputs; s; s = s->outer) {
        if (strcmp(s->key, key)) continue;
        if (e->tupleProjection && s->parts) {
            size_t k = mirFieldIndex(s->layout, e->u.field.name);
            if (k == SIZE_MAX) return NULL;
            *place = s->parts[k];
        } else if (!e->tupleProjection && s->place.kind) {
            *place = s->place;
            if (place->base) place->base = carry(b, place->base, e->line);
        } else return NULL;
        return s;
    }
    return NULL;
}

/** @brief Give projections of rvalues a local owner only when an address is
 * required. A payload with no reference fields has no source of its own.
 * An address into that value must describe storage, not the references
 * contained in the value. Ordinary field reads can use the value directly. */
static MirPlace projectPlace(Builder *b, Expr *e, bool address) {
    MirPlace bound;
    if (stageSource(b, e, &bound)) return bound;
    if (e->kind == EX_SIGN) return unwrapPlace(b, e);
    if (e->kind == EX_IDENT) {
        bool address = false;
        const char *field = planCaptureField(e, &address);
        PlanStaticBinding resolved = planStaticBinding(e);
        if (!field && (resolved.moduleSlot || resolved.blockSlot)) return staticPlace(b, resolved);
        if (!field) {
            if (e->projectedMember)
                *(MirBindingOrigin *)vecPush(&b->origins->bindings) = (MirBindingOrigin){
                    b->fn->id, binding(e), e->u.ident.srcName};
            CaptureCell *cell = captureCell(b, binding(e));
            if (!cell || !cell->pointer) return local(binding(e));
            MirInst *ptr = accessPlace(b, MIR_LOAD, e->line, local(cell->slot), cell->pointer);
            ptr->isRef = true;
            return (MirPlace){.kind = MP_DEREF, .base = ptr};
        }
        if (!b->fn->params.len) return (MirPlace){0};
        MirParam *self = vecAt(&b->fn->params, 0);
        const MirType *ref = mirType(b->moduleIR, self->typeId);
        const MirRecord *env = ref && ref->kind == MT_REF ? mirRecord(b->moduleIR, ref->element) : NULL;
        size_t pos = env ? mirFieldIndex(env, field) : SIZE_MAX;
        if (pos == SIZE_MAX) return (MirPlace){0};
        MirInst *base = accessPlace(b, MIR_LOAD, e->line, local(self->binding), self->typeId);
        MirPlace p = {MP_FIELD, {.key = field}, base, NULL};
        if (!address) return p;
        MirInst *slot = accessPlace(b, MIR_LOAD, e->line, p, env->fields[pos].type);
        slot->isRef = true;
        return (MirPlace){.kind = MP_DEREF, .base = slot};
    }
    if (e->kind == EX_DEREF) {
        Expr *operand = e->u.deref.operand;
        if (!operand->type || operand->type->kind != TY_REF) return (MirPlace){0};
        return (MirPlace){.kind = MP_DEREF, .base = expr(b, operand)};
    }
    if (e->kind != EX_INDEX && e->kind != EX_FIELD) return (MirPlace){0};
    bool indexed = e->kind == EX_INDEX;
    Expr *obj = indexed ? e->u.index.obj : e->u.field.obj;
    Type *t = concrete(b->instance, obj->type);
    if (!t) return (MirPlace){0};
    Type *container = t->kind == TY_REF ? t->inner : t;
    if (indexed && ttIsViewType(container) && !planCallee(e) &&
        mirViewElement(b->moduleIR, lowerType(b->moduleIR, b->instance,
                       *(Type **)vecAt(&container->targs, 0)))) {
        MirInst *view = viewReceiver(b, obj, t, !address);
        MirInst *index = expr(b, e->u.index.index);
        return (MirPlace){MP_INDEX, {.key = NULL}, carry(b, view, obj->line), index};
    }
    if (indexed && (!container || container->kind != TY_ARRAY || planCallee(e)))
        return (MirPlace){0};
    MirInst *base = projectionBase(b, obj, t, address);
    if (!base) return (MirPlace){0};
    if (!indexed) return (MirPlace){MP_FIELD, {.key = e->u.field.name}, base, NULL};
    Expr *index = e->u.index.index;
    MirInst *sub = NULL;
    Type *domain = ttArrayDomain(container);
    /* A literal variant is a proven offset. Reuse the normal integer path
     * so initialization, alias and bounds proofs all see the same place.
     * Dynamic indices already carry their ordinal as the native tag. */
    if (domain && index->kind == EX_ENUMVAL && !index->u.enumval.args.len && !index->stageValue) {
        const MirEnum *layout = mirEnum(b->moduleIR, lowerType(b->moduleIR, b->instance, domain));
        size_t offset = mirVariantIndex(layout, index->u.enumval.variant);
        if (offset != SIZE_MAX) {
            sub = emit(b, MIR_INT, index->line, NULL);
            sub->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            sub->data.integer = (int64_t)offset;
        }
    }
    if (!sub) sub = expr(b, index);
    return (MirPlace){MP_INDEX, {.key = NULL}, carry(b, base, obj->line), sub};
}

/** @brief Lower a place whose storage identity is observable. */
static MirPlace lowerPlace(Builder *b, Expr *e) {
    return projectPlace(b, e, true);
}

static MirInst *copyPlace(Builder *b, Type *t, MirPlace p, int line, bool clone);
static Type *memberType(Builder *b, Type *t, FieldDef *field);
static MirInst *zeroValue(Builder *b, Type *source, int line);

/** @brief A field copy can carry a reference directly or inside a value. */
static bool borrowedField(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    return t && (t->kind == MT_REF || mirIsView(t) || mirBorrowedAggregate(m, id));
}

/** @brief A projection needs a known containing layout, including through a receiver. */
static bool borrowedMember(MirModule *m, MirPlace p, MirTypeId id) {
    if (!borrowedField(m, id)) return false;
    if (p.kind == MP_INDEX || p.kind == MP_DEREF) return true;
    if (p.kind != MP_FIELD) return false;
    const MirType *t = mirType(m, p.base->typeId);
    return t && mirBorrowedAggregate(m, t->kind == MT_REF ? t->element : p.base->typeId);
}

/** @brief A view literal over one safe reference has a capacity of one.
 * The explicit length is evaluated in source order and range checked. */
static MirInst *singletonView(Builder *b, Expr *e, MirTypeId id) {
    MirInst *base = NULL, *count = NULL;
    for (size_t j = 0; j < e->u.lit.inits.len; j++) {
        FieldInit *field = *(FieldInit **)vecAt(&e->u.lit.inits, j);
        if (!strcmp(field->name, "data")) base = expr(b, field->value);
        else if (!strcmp(field->name, "len")) count = expr(b, field->value);
        else return emit(b, MIR_GAP, e->line, "view-field");
    }
    const MirType *ptr = base ? mirType(b->moduleIR, base->typeId) : NULL;
    if (!ptr || !count || ptr->kind != MT_REF || ptr->nullable || ptr->element != mirType(b->moduleIR, id)->element ||
        mirShape(b->moduleIR, ptr->element) != MIR_PLAIN || mirValueObligations(b->moduleIR, ptr->element).effective)
        return emit(b, MIR_GAP, e->line, "view-literal");
    base = carry(b, base, e->line);
    count = carry(b, count, e->line);
    MirInst *zero = emit(b, MIR_INT, e->line, NULL);
    zero->typeId = count->typeId;
    MirInst *view = emit(b, MIR_VIEW, e->line, NULL);
    view->data.singleton = true;
    view->typeId = id;
    mirAppendInput(b->arena, &view->inputs, base);
    mirAppendInput(b->arena, &view->inputs, zero);
    mirAppendInput(b->arena, &view->inputs, count);
    return view;
}

/** @brief Determine if the argument is still owned by an existing place. */
static bool borrowedSource(Builder *b, MirInst *value);

/** @brief Keep already evaluated values live on propagation or block exits.
 * Normal completion pops this obligation without making a second copy. */
static void pendingOperand(Builder *b, Expr *source, MirInst *v) {
    if (!(mirValueObligations(b->moduleIR, v->typeId).effective & MIR_VALUE_RELEASE) || borrowedSource(b, v)) return;
    Type *t = concrete(b->instance, source->fromTarget ? source->fromTarget : source->type);
    *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){{0}, t, b->current->scope, v, false};
}

static MirInst *fillArray(Builder *b, Type *t, MirTypeId id, MirInst *initial,
                          MirInst *src, bool clone, int line);

/** @brief Records, arrays and variants all own their operands. Until the
 * aggregate commits, an early exit must release each transferred value. */
static MirInst *aggregateOperand(Builder *b, Expr *item) {
    MirInst *v = item->prefix == PREFIX_MOVE ? moveValue(b, item) : ownedExpr(b, item, false);
    pendingOperand(b, item, v);
    return v;
}

/** @brief Build the aggregate from left to right and transfer partial ownership only on completion. */
static MirInst *makeAggregate(Builder *b, Expr *e) {
    MirTypeId id = lowerType(b->moduleIR, b->instance, e->type);
    const MirType *t = mirType(b->moduleIR, id);
    if (e->kind == EX_ARRAYLIT) {
        if (!t || t->kind != MT_ARRAY || mirShape(b->moduleIR, id) == MIR_OPAQUE)
            return emit(b, MIR_GAP, e->line, "aggregate-array");
        Vec items;
        vecInit(&items, b->arena, sizeof(MirInst *));
        size_t mark = b->owned.len;
        for (size_t k = 0; k < e->u.arraylit.elems.len; k++) {
            Expr *item = *(Expr **)vecAt(&e->u.arraylit.elems, k);
            *(MirInst **)vecPush(&items) = aggregateOperand(b, item);
        }
        b->owned.len = mark;
        carryInputs(b, &items, e->line);
        MirInst *array = emit(b, MIR_AGGREGATE, e->line, NULL);
        array->inputs = mirFreezeInputs(items);
        array->typeId = id;
        Type *actual = concrete(b->instance, e->type);
        if (items.len < (size_t)actual->asize) {
            MirTypeId elem = mirType(b->moduleIR, id)->element;
            MirValueCapabilities caps = mirClassifyValue(b->moduleIR, elem);
            if (caps.obligations.effective & MIR_VALUE_EMPTY)
                return fillArray(b, actual, id, array, NULL, false, e->line);
            if (caps.emptyOp == MIR_GAP)
                return emit(b, MIR_GAP, e->line, "array-element-default");
        }
        return array;
    }
    if (mirIsView(t)) return singletonView(b, e, id);
    if (!mirRecord(b->moduleIR, id) ||
        (mirShape(b->moduleIR, id) == MIR_OPAQUE && !mirChainField(b->moduleIR, id)))
        return emit(b, MIR_GAP, e->line, "aggregate-record");
    /* T can be opaque when this literal is checked in a generic body. At
     * lowering the layout is concrete, so require a real default for every
     * omitted field and remember supplied members in one pass. */
    size_t members = mirRecord(b->moduleIR, id)->count;
    size_t explicitCount = e->u.lit.inits.len;
    FieldInit *last = explicitCount ? *(FieldInit **)vecAt(&e->u.lit.inits, explicitCount - 1) : NULL;
    Expr *update = last && last->update ? last->value : NULL;
    if (update) explicitCount--;
    bool *given = NULL;
    if (update || (explicitCount < members &&
        ((mirValueObligations(b->moduleIR, id).effective & (MIR_VALUE_EMPTY | MIR_VALUE_RESOURCE)) ||
         mirNeedsInit(b->moduleIR, id))))
        given = arenaAllocZero(b->arena, members * sizeof *given);
    MirInst *record = emit(b, MIR_AGGREGATE, e->line, NULL);
    record->typeId = id;
    MirBlock *start = b->current;
    MirPlace partial = {0};
    size_t mark = b->owned.len;
    for (size_t k = 0; k < explicitCount; k++) {
        FieldInit *fi = *(FieldInit **)vecAt(&e->u.lit.inits, k);
        MirInst *v = aggregateOperand(b, fi->value);
        /* A fallible initializer can split every field into a new block.
         * Spilling the entire partially built record on every split takes
         * quadratic space. Reuse its first private slot for plain records.
         * Field stores retain their original order, and no address escapes.
         * References and resource protocols keep their existing flow facts. */
        if (!partial.kind && b->current != start && k + 1 < e->u.lit.inits.len &&
            !mirValueObligations(b->moduleIR, id).effective && mirShape(b->moduleIR, id) == MIR_PLAIN)
            partial = saveAcross(b, record, start, e->line);
        if (!partial.kind) record = carry(b, record, e->line);
        MirInst *base = partial.kind ? placeAddress(b, partial, id, e->line, true) : record;
        MirPlace p = {MP_FIELD, {.key = fi->name}, base, NULL};
        const MirRecord *layout = mirRecord(b->moduleIR, id);
        size_t j = mirFieldIndex(layout, fi->name);
        if (j == SIZE_MAX) return emit(b, MIR_GAP, e->line, "aggregate-field");
        if (given) given[j] = true;
        MirInst *store = accessPlace(b, MIR_STORE, e->line, p, layout->fields[j].type);
        store->value = v;
        useOrigin(b, store)->store = MIR_USE_FIELD;
        store->isRef = borrowedField(b->moduleIR, store->typeId);
    }
    /* An early exit from the base still owns the explicit operands. A
     * temporary base stays alive until its last member has been copied. */
    MirInst *source = NULL;
    if (update) {
        Type *tbase = concrete(b->instance, update->type);
        source = projectionBase(b, update, tbase, false);
        if (!source) return emit(b, MIR_GAP, update->line, "record-update-base");
    }
    b->owned.len = mark;
    if (given) {
        Type *owner = concrete(b->instance, e->type);
        if (!owner || !owner->sdef) return emit(b, MIR_GAP, e->line, "aggregate-record");
        for (size_t j = 0; j < owner->sdef->fields.len; j++) {
            if (given[j]) continue;
            MirTypeId member = mirRecord(b->moduleIR, id)->fields[j].type;
            unsigned obligations = mirValueObligations(b->moduleIR, member).effective;
            if (!source && !(obligations & MIR_VALUE_EMPTY)) {
                if (mirNeedsInit(b->moduleIR, member) || ((obligations & MIR_VALUE_RESOURCE) &&
                    mirClassifyValue(b->moduleIR, member).emptyOp == MIR_GAP))
                    return emit(b, MIR_GAP, e->line, "member-empty");
                continue;
            }
            FieldDef *field = *(FieldDef **)vecAt(&owner->sdef->fields, j);
            Type *ft = memberType(b, owner, field);
            MirInst *v;
            if (source) {
                source = carry(b, source, update->line);
                MirPlace from = {MP_FIELD, {.key = field->name}, source, NULL};
                v = copyPlace(b, ft, from, update->line, false);
                if (v->opcode == MIR_LOAD) useOrigin(b, v)->form = MIR_FROM_PLACE;
            } else {
                v = zeroValue(b, ft, e->line);
                if (!v) return emit(b, MIR_GAP, e->line, "member-empty");
            }
            if (!partial.kind) record = carry(b, record, e->line);
            MirInst *base = partial.kind ? placeAddress(b, partial, id, e->line, true) : record;
            MirPlace p = {MP_FIELD, {.key = field->name}, base, NULL};
            MirInst *store = accessPlace(b, MIR_STORE, e->line, p, member);
            store->value = v;
            store->isRef = borrowedField(b->moduleIR, member);
            useOrigin(b, store)->store = MIR_USE_FIELD;
        }
    }
    if (partial.kind) {
        MirInst *out = accessPlace(b, MIR_LOAD, e->line, partial, id);
        useOrigin(b, out)->form = MIR_FROM_RESULT;
        return out;
    }
    return record;
}

/* The temporary source vector maps checked declaration identity to DeclId.
 * No AST pointers survive lowering. */
static MirOutput libraryOutput(FuncDef *f);

/** @brief Register a concrete declaration and its family before lowering any calls to its body. */
static MirDecl *declare(MirModule *m, Source *source, size_t family) {
    FuncDef *f = source->func;
    const char *name = planInstName(f) ? planInstName(f) : f->name;
    if (f->owner) name = arenaPrintf(m->arena, "%s.%s", source->owner ? source->owner->name : f->owner->name, name);
    MirDeclKind kind = f->isExtern ? MIR_DECL_EXTERN :
                       f->isBuiltin ? MIR_DECL_BUILTIN : MIR_DECL_FUNCTION;
    MirAbi abi = f->isExtern || f->isExport || f->cBody ? MIR_ABI_C :
                 f->isBuiltin ? MIR_ABI_UNKNOWN : MIR_ABI_NATIVE;
    MirDecl *d = mirAddDecl(m, name, kind, abi);
    if (kind == MIR_DECL_FUNCTION && f->isInline) d->inlinePolicy = MIR_INLINE_ALWAYS;
    if (f->isModuleEntry) {
        d->commandModule = f->modName ? f->modName : "";
        d->command = f->moduleEntryName && *f->moduleEntryName ? f->moduleEntryName :
                     *d->commandModule ? d->commandModule : "main";
        d->description = f->moduleDesc ? f->moduleDesc : "";
    }
    d->threadUnsafe = f->extThreadMask != 0;
    d->unchecked = f->isUnchecked;
    d->closure = f->owner && anLamChecked(f);
    if (abi == MIR_ABI_C) {
        MirBoundary *boundary = arenaAlloc(m->arena, sizeof *boundary);
        const char **names = f->cBody && f->params.len ? arenaAlloc(m->arena, f->params.len * sizeof *names) : NULL;
        for (size_t j = 0; names && j < f->params.len; j++) {
            Param *arg = *(Param **)vecAt(&f->params, j);
            names[j] = arg->cname ? arg->cname : arg->name;
        }
        /* Freestanding code admits only the standard machine module's
         * compiler intrinsics. A user module or -fallow-c does not opt in. */
        const char *file = f->srcPath;
        if (f->cBody && file)
            for (const char *p = file; *p; ++p)
                if (*p == '/' || *p == '\\') file = p + 1;
        *boundary = (MirBoundary){.library = f->externLib, .body = f->cBody, .exported = f->isExport,
            .sourceFile = f->srcPath, .line = f->cBody ? f->cBodyLine : f->line, .symbol = cBodyBaseName(f), .parameters = names,
            .specified = f->hasEffects, .freshResult = f->extRetFresh, .ownedResult = f->extOwned, .ends = f->extEnds,
            .noTrap = f->extNoTrap,
            .machineLeaf = f->cBody && file && planIsStdlib(f) && !strcmp(file, "machine.extc"),
            .untrackedInput = (f->isExtern || f->cBody) && !planIsStdlib(f),
            .addresses = f->extAddrMask, .contents = f->extContMask, .thread = f->extThreadMask};
        d->boundary = boundary;
    }
    if (planIsCoro(f)) d->yieldType = lowerType(m, source, planYieldType(f));
    d->primitive = planPrimitive(f);
    d->output = libraryOutput(f);
    d->invalidatedField = f->invalidates;
    d->validateAccess = f->checkedInvalidation;
    d->resourceHook = f->resourceProtocol != 0;
    d->conversionHook = (f->resourceProtocol & RP_FROM) != 0;
    d->requiredWrites = f->resourceProtocol & RP_SWAP ? 3 : f->resourceProtocol & RP_TAKE ? 1 : 0;
    d->readHook = (f->resourceProtocol & (RP_COPY | RP_CLONE)) != 0;
    d->releaseHook = (f->resourceProtocol & RP_RELEASE) != 0;
    d->pure = (f->resourceProtocol & RP_PURE) != 0;
    d->noalloc = (f->resourceProtocol & RP_NOALLOC) != 0;
    MirInstance *inst = vecAt(&m->instances, d->id);
    inst->family = family;
    inst->receiver = lowerType(m, source, source->owner);
    Vec *types = source->methodTypes.len ? &source->methodTypes : &f->targs;
    for (size_t j = 0; j < types->len; j++) {
        Type *arg = concrete(source, *(Type **)vecAt(types, j));
        if (arg && arg->kind == TY_VALUE) {
            if (!inst->values) inst->values = arenaAllocZero(m->arena, types->len * sizeof *inst->values);
            inst->values[j] = (MirValueArgument){.present = true, .bytes = arg->staticBytes != NULL, .number = arg->number};
            arg = arg->inner;
        }
        *(MirTypeId *)vecPush(&inst->arguments) = lowerType(m, source, arg);
    }
    d->returnType = f->ret ? lowerType(m, source, f->ret) :
        mirInternType(m, (MirType){.kind = MT_VOID, .name = "void"});
    for (size_t k = 0; k < f->params.len; k++) {
        Param *p = *(Param **)vecAt(&f->params, k);
        *(MirTypeId *)vecPush(&d->parameterTypes) = lowerType(m, source, p->type);
        if (p->receives) {
            if (!d->incomingBindings) d->incomingBindings = arenaAllocZero(m->arena, f->params.len * sizeof *d->incomingBindings);
            d->incomingBindings[k] = p->cname ? p->cname : p->name;
        }
    }
    return d;
}

/** @brief Recover the template shared by specialized functions. An ordinary function is its own
 * family. */
static FuncDef *familyOf(FuncDef *f) {
    return planTemplate(f) ? planTemplate(f) : f;
}

/** @brief Probe by template identity. The table never governs declaration
 * order, including when a generic template first appears through a callee. */
static Family *familySlot(FamilyIndex *index, FuncDef *key) {
    size_t mask = index->capacity - 1;
    uintptr_t h = (uintptr_t)key;
    size_t slot = ((h >> 3) ^ (h >> 13)) & mask;
    while (index->slots[slot].first && index->slots[slot].key != key)
        slot = (slot + 1) & mask;
    return &index->slots[slot];
}

/** @brief Index each newly queued declaration once, including synthetic ones.
 * Sources are arena objects. The vector containing their pointers may move.
 * The first matching ordinal remains the family ID in serialized MIR. */
static Source *familyHead(FamilyIndex *index, Vec *sources, FuncDef *f) {
    if (sources->len > index->capacity / 2) {
        size_t capacity = index->capacity ? index->capacity : 32;
        while (sources->len > capacity / 2) capacity *= 2;
        FamilyIndex grown = {.slots = arenaAllocZero(sources->arena, capacity * sizeof(Family)),
                             .capacity = capacity, .indexed = index->indexed};
        for (size_t i = 0; i < index->capacity; ++i) {
            Family *old = &index->slots[i];
            if (old->first) *familySlot(&grown, old->key) = *old;
        }
        *index = grown;
    }
    while (index->indexed < sources->len) {
        Source *next = *(Source **)vecAt(sources, index->indexed++);
        FuncDef *key = familyOf(next->func);
        Family *family = familySlot(index, key);
        if (family->last) family->last->sibling = next;
        else {
            family->key = key;
            family->first = next;
        }
        family->last = next;
    }
    return index->capacity ? familySlot(index, familyOf(f))->first : NULL;
}

/** @brief Retain the function, concrete receiver and type environment needed for later
 * declaration and body passes. */
static Source *addSource(Vec *sources, Arena *arena, TypeTable *tt, FuncDef *f, Type *owner) {
    Source *s = arenaAlloc(arena, sizeof *s);
    *s = (Source){.tt = tt, .func = f, .owner = owner, .ordinal = sources->len};
    *(Source **)vecPush(sources) = s;
    return s;
}

/** @brief Select the MIR declaration corresponding to a checked function and its concrete
 * owner. */
static const MirDecl *resolveDecl(Builder *b, FuncDef *f, Type *owner) {
    if (!f) return NULL;
    if (owner && f->stagedBody) {
        f = ttStagedMethod(b->instance->tt, f, owner);
        if (!f) return NULL;
    }
    Source *lexical = NULL;
    if (f->owner && anLamChecked(f)) {
        FuncDef *scope = planLamScope(f->owner);
        for (Source *s = b->instance; s; s = s->lexical) {
            if (scope && familyOf(s->func) == familyOf(scope)) {
                if (s->owner || s->methodTypes.len || planTemplate(s->func) || s->lexical) lexical = s;
                break;
            }
        }
    }
    Source *first = familyHead(b->families, b->sources, f);
    size_t family = first ? first->ordinal : b->sources->len;
    for (Source *s = first; s; s = s->sibling) {
        if (!s->methodTypes.len && !s->resume && !s->cleanup && !s->display && !s->dispatch && !s->primitive && s->func == f &&
            s->owner == owner && s->lexical == lexical) return mirDecl(b->moduleIR, s->ordinal);
    }
    Source *s = addSource(b->sources, b->arena, b->instance->tt, f, owner);
    s->lexical = lexical;
    return declare(b->moduleIR, s, family);
}

/** @brief Resolve the receiver and method type arguments of a specialized method call.
 *
 * Resolve a method using the checker's inferred arguments before interning
 * its signature. A shared AST can occur under different outer instances.
 */
static const MirDecl *methodInstance(Builder *b, Expr *call, FuncDef *f, Type *owner) {
    Vec inferred = planMethodTypes(call), args;
    if (inferred.len != f->typeParams.len) return resolveDecl(b,f,owner);
    vecInit(&args,b->arena,sizeof(Type *));
    for (size_t n = 0; n < inferred.len; ++n) {
        Type *arg = concrete(b->instance,*(Type **)vecAt(&inferred,n));
        if (!arg || ttHasParam(arg)) return resolveDecl(b,f,owner);
        *(Type **)vecPush(&args) = arg;
    }
    Source *first = familyHead(b->families, b->sources, f);
    size_t family = first ? first->ordinal : b->sources->len;
    for (Source *s = first; s; s = s->sibling) {
        if (s->func != f || s->owner != owner || s->methodTypes.len != args.len) continue;
        size_t k = 0;
        while (k < args.len && ttEquals(*(Type **)vecAt(&args,k),*(Type **)vecAt(&s->methodTypes,k))) ++k;
        if (k == args.len) return mirDecl(b->moduleIR, s->ordinal);
    }
    Source *s = addSource(b->sources,b->arena,b->instance->tt,f,owner);
    s->methodTypes = args;
    return declare(b->moduleIR,s,family);
}

/** @brief Share primitive signatures with generated bodies, independent of syntax. */
static const MirDecl *primitiveInstance(Builder *b, Primitive op, MirTypeId element,
                                        MirTypeId result, Vec *args) {
    MirModule *m = b->moduleIR;
    size_t family = b->sources->len;
    for (size_t j = 0; j < b->sources->len; j++) {
        Source *s = *(Source **)vecAt(b->sources, j);
        if (s->primitive != op) continue;
        if (family > j) family = j;
        const MirDecl *d = mirDecl(m, j);
        const MirInstance *inst = mirInstance(m, j);
        if (*(const MirTypeId *)inst->arguments.data != element || d->returnType != result ||
            d->parameterTypes.len != args->len) continue;
        bool same = true;
        for (size_t k = 0; k < args->len; k++)
            if (((const MirTypeId *)d->parameterTypes.data)[k] != (*(MirInst **)vecAt(args, k))->typeId)
                same = false;
        if (same) return d;
    }
    Source *s = addSource(b->sources, m->arena, b->instance->tt, b->instance->func, NULL);
    s->primitive = op;
    MirDecl *d = mirAddDecl(m, primitiveName(op), MIR_DECL_BUILTIN, MIR_ABI_UNKNOWN);
    d->primitive = op;
    d->returnType = result;
    for (size_t k = 0; k < args->len; k++)
        *(MirTypeId *)vecPush(&d->parameterTypes) = (*(MirInst **)vecAt(args, k))->typeId;
    MirInstance *inst = vecAt(&m->instances, d->id);
    inst->family = family;
    *(MirTypeId *)vecPush(&inst->arguments) = element;
    return d;
}

/** @brief Instantiate a prelude operation by selected identity and concrete
 * signature. Different integer widths may share one family without any casts. */
static const MirDecl *primitiveDecl(Builder *b, Expr *e, Vec *args) {
    MirModule *m = b->moduleIR;
    Primitive op = planPrimitive(e);
    MirTypeId element = lowerType(m, b->instance, *(Type **)vecAt(&e->u.gencall.targs, 0));
    MirTypeId result = lowerType(m, b->instance, e->type);
    if (op == PRIM_VIEW || op == PRIM_DROP || op == PRIM_PUT || op == PRIM_TAKE) {
        Type *t = concrete(b->instance, *(Type **)vecAt(&e->u.gencall.targs, 0));
        MirTypeId choice = mirSlotPayload(m, element);
        if (choice) cleanupDecl(b, payloadType(b->instance, t, 1, 0), choice);
        else if (mirValueObligations(m, element).effective & MIR_VALUE_RELEASE)
            cleanupDecl(b, t, element);
    }
    return primitiveInstance(b, op, element, result, args);
}

/** @brief Protocol calls use the same direct edges as ordinary Native procedures. */
static MirInst *nativeCall(Builder *b, const MirDecl *d, int line, size_t n, MirInst **inputs) {
    if (!d || d->parameterTypes.len != n)
        return emit(b, MIR_GAP, line, "protocol-signature");
    MirInst *call = emit(b, MIR_CALL, line, d->name);
    call->typeId = d->returnType;
    for (size_t j = 0; j < n; ++j) mirAppendInput(b->arena, &call->inputs, inputs[j]);
    call->callId = b->moduleIR->calls.len;
    *(MirCallSite *)vecPush(&b->moduleIR->calls) = (MirCallSite){
        .uid = call->uid, .caller = b->fn->id, .declId = d->id, .abi = d->abi, .kind = MIR_CALL_DIRECT};
    return call;
}

/** @brief Call a resolved value protocol with its already evaluated operands in declaration order. */
static MirInst *protocolCall(Builder *b, const MirDecl *d, int line, MirInst *first, MirInst *second) {
    MirInst *args[] = {first ? first : second, second};
    return nativeCall(b, d, line, (first != NULL) + (second != NULL), args);
}

/** @brief Queue concrete methods exactly like source-level direct dependencies. */
static MirInst *hookCall(Builder *b, Type *owner, FuncDef *f, int line, MirInst *first, MirInst *second) {
    const MirDecl *d = resolveDecl(b, f, owner->kind == TY_GENERIC ? owner : NULL);
    return protocolCall(b, d, line, first, second);
}

/** @brief One deferred parent and its dependent children share a single saved
 * value. Generate a typed ordinary body so the backend need not derive order. */
static const MirDecl *cleanupDecl(Builder *b, Type *t, MirTypeId id) {
    MirModule *m = b->moduleIR;
    for (size_t k = 0; k < b->sources->len; k++) {
        Source *s = *(Source **)vecAt(b->sources, k);
        if (s->cleanup && mirInstance(m, k)->receiver == id) return mirDecl(m, k);
    }
    Source *origin = b->instance;
    Source *s = addSource(b->sources, b->arena, origin->tt, origin->func, origin->owner);
    s->cleanup = t;
    MirDecl *d = mirAddDecl(m, arenaPrintf(m->arena, "$release.T%zu", id), MIR_DECL_FUNCTION, MIR_ABI_NATIVE);
    d->completeRelease = d->resourceHook = d->releaseHook = true;
    d->returnType = mirInternType(m, (MirType){.kind = MT_VOID, .name = "void"});
    *(MirTypeId *)vecPush(&d->parameterTypes) =
        mirInternType(m, (MirType){.kind = MT_REF, .element = id, .writable = true});
    ((MirInstance *)vecAt(&m->instances, d->id))->receiver = id;
    return d;
}

/** @brief Instantiate a field against its actual owner. */
static Type *memberType(Builder *b, Type *t, FieldDef *field) {
    return t->kind == TY_GENERIC ?
        ttSubstitute(b->instance->tt, field->type, &t->sdef->typeParams, &t->targs) : field->type;
}

/** @brief Dispatch derived protocols using the enum's active tag. */
static MirInst *copyEnum(Builder *b, Type *t, MirPlace p, MirTypeId id, int line, bool clone);
static void releaseEnum(Builder *b, Type *t, MirPlace p, MirTypeId id, int line, MirRegionId scope, bool enqueue);

static void jump(Builder *b, MirBlock *to, int line);
static void end(Builder *b, MirTerm term, int line, MirInst *v, MirBlock *yes, MirBlock *no);
static MirInst *nativeBinary(Builder *b, int line, const char *op, MirInst *left, MirInst *right);

typedef struct {
    MirPlace counter;
    MirBlock *test, *done;
    MirInst *index;
    int line;
} ElementLoop;

/** @brief Bound MIR expansion independently of capacity. */
static bool loopElements(Type *t) {
    return t->asize > 8 || t->inner->kind == TY_ARRAY;
}

/** @brief Use one unsigned counter for forward construction and reverse cleanup. */
static ElementLoop elements(Builder *b, int64_t start, int64_t count, bool reverse, int line,
                            MirInst *bound) {
    MirRegionId scope = b->current->scope;
    MirTypeId word = bound ? bound->typeId : mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "u64"});
    MirInst *zero = emit(b, MIR_INT, line, NULL);
    zero->typeId = word;
    zero->data.integer = start;
    MirPlace counter = local(arenaPrintf(b->arena, "$offset%zu", zero->uid));
    MirInst *init = accessPlace(b, MIR_STORE, line, counter, word);
    init->declaration = true;
    init->value = zero;
    MirBlock *test = block(b, scope), *body = block(b, scope), *done = block(b, scope);
    jump(b, test, line);
    b->current = test;
    MirInst *limit = carry(b, bound, line);
    if (!bound) {
        limit = emit(b, MIR_INT, line, NULL);
        limit->typeId = word;
        limit->data.integer = count;
    }
    MirInst *offset = accessPlace(b, MIR_LOAD, line, counter, word);
    MirInst *more = nativeBinary(b, line, "<", offset, limit);
    more->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    end(b, MIR_BRANCH, line, more, body, done);
    b->current = body;
    MirInst *index = accessPlace(b, MIR_LOAD, line, counter, word);
    if (reverse) {
        MirInst *last = emit(b, MIR_INT, line, NULL);
        last->typeId = word;
        last->data.integer = count - 1;
        index = nativeBinary(b, line, "-", last, index);
        index->typeId = word;
    }
    return (ElementLoop){counter, test, done, index, line};
}

/** @brief Traverse a fixed array with a known bound. */
static ElementLoop beginElements(Builder *b, int64_t start, int64_t count, bool reverse, int line) {
    return elements(b, start, count, reverse, line, NULL);
}

/** @brief Advance once even when the element operation itself has several blocks. */
static void endElements(Builder *b, ElementLoop loop) {
    MirTypeId word = loop.index->typeId;
    MirInst *index = accessPlace(b, MIR_LOAD, loop.line, loop.counter, word);
    MirInst *one = emit(b, MIR_INT, loop.line, NULL);
    one->typeId = word;
    one->data.integer = 1;
    MirInst *next = nativeBinary(b, loop.line, "+", index, one);
    next->typeId = word;
    accessPlace(b, MIR_STORE, loop.line, loop.counter, word)->value = next;
    jump(b, loop.test, loop.line);
    b->current = loop.done;
}

/** @brief Construct each destination once. The temporary is private until the loop finishes. */
static MirInst *fillArray(Builder *b, Type *t, MirTypeId id, MirInst *initial,
                          MirInst *src, bool clone, int line) {
    if (!initial) initial = emit(b, MIR_AGGREGATE, line, NULL);
    initial->typeId = id;
    MirPlace result = snapshot(b, initial, line);
    MirInst *to = placeAddress(b, result, id, line, true);
    ElementLoop loop = beginElements(b, (int64_t)initial->inputs.len, t->asize, false, line);
    MirPlace slot = {MP_INDEX, {.key = NULL}, to, loop.index};
    MirTypeId elem = mirType(b->moduleIR, id)->element;
    MirInst *dst = placeAddress(b, slot, elem, line, true);
    MirPlace from = {MP_INDEX, {.key = NULL}, src, loop.index};
    MirInst *v = src ? copyPlace(b, t->inner, from, line, clone) : zeroValue(b, t->inner, line);
    if (!v) v = emit(b, MIR_GAP, line, "array-element-default");
    MirInst *store = accessPlace(b, MIR_STORE, line, (MirPlace){.kind = MP_DEREF, .base = dst}, elem);
    store->isRef = borrowedField(b->moduleIR, elem);
    store->value = v;
    endElements(b, loop);
    return accessPlace(b, MIR_LOAD, line, result, id);
}

/**
 * @brief Construct only active fields with hooks, in declaration order.
 *
 * The destination is a fresh aggregate, a single allocated object or an
 * indexed cell. Partial objects keep required fields pending until user
 * writes. Each checked cell address feeds one direct field store only.
 */
static MirInst *initializeMembers(Builder *b, MirInst *dest, MirInst *index,
                                  Type *type, MirTypeId element, int line) {
    Type *owner = concrete(b->instance, type);
    if (!index && owner && owner->kind == TY_ARRAY && owner->asize > 0) {
        /* A fixed array can itself await writes to fields of each member. */
        MirTypeId item = mirType(b->moduleIR, element)->element;
        ElementLoop loop = beginElements(b, 0, owner->asize, false, line);
        MirPlace slot = {.kind = MP_INDEX, .base = dest, .subscript = loop.index};
        MirInst *base = placeAddress(b, slot, item, line, true);
        bool ok = initializeMembers(b, base, NULL, owner->inner, item, line) != NULL;
        endElements(b, loop);
        return ok ? carry(b, dest, line) : NULL;
    }
    if (!owner || !owner->sdef || !mirRecord(b->moduleIR, element)) return NULL;
    for (size_t j = 0; j < owner->sdef->fields.len; ++j) {
        MirTypeId member = mirRecord(b->moduleIR, element)->fields[j].type;
        if (!(mirValueObligations(b->moduleIR, member).effective & MIR_VALUE_EMPTY)) continue;
        FieldDef *field = *(FieldDef **)vecAt(&owner->sdef->fields, j);
        Type *child = memberType(b, owner, field);
        if (!index && mirDefaultOperation(b->moduleIR, member) == MIR_GAP) {
            MirPlace target = {.kind = MP_FIELD, .key = field->name, .base = dest};
            MirInst *base = placeAddress(b, target, member, line, true);
            if (!initializeMembers(b, base, NULL, child, member, line)) return NULL;
            dest = carry(b, dest, line);
            continue;
        }
        MirInst *value = zeroValue(b, child, line);
        if (!value) return NULL;
        dest = carry(b, dest, line);
        MirInst *base = dest;
        if (index) {
            MirPlace slot = {.kind = MP_INDEX, .base = dest, .subscript = index};
            base = placeAddress(b, slot, element, line, true);
        }
        MirPlace place = {.kind = MP_FIELD, .key = field->name, .base = base};
        MirInst *store = accessPlace(b, MIR_STORE, line, place, member);
        store->value = value;
        store->isRef = borrowedField(b->moduleIR, member);
        useOrigin(b, store)->store = MIR_USE_FIELD;
    }
    return dest;
}

/**
 * @brief Run the active element constructor in index order before publishing a new slice.
 *
 * Read the validated length from the allocation. The source count may have
 * side effects and must run once, before the first call or allocation it triggers.
 */
static MirInst *initializeSlice(Builder *b, MirInst *allocation, Type *type, MirTypeId element, int line) {
    MirTypeId i64 = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
    MirPlace length = {.kind = MP_FIELD, .key = "len", .base = allocation};
    MirInst *bound = accessPlace(b, MIR_LOAD, line, length, i64);
    ElementLoop loop = elements(b, 0, 0, false, line, bound);
    if (mirDefaultOperation(b->moduleIR, element) == MIR_GAP) {
        if (!initializeMembers(b, allocation, loop.index, type, element, line))
            emit(b, MIR_GAP, line, "array-element-default");
    } else {
        MirInst *value = zeroValue(b, type, line);
        if (!value) value = emit(b, MIR_GAP, line, "array-element-default");
        MirPlace slot = {.kind = MP_INDEX, .base = allocation, .subscript = loop.index};
        MirInst *store = accessPlace(b, MIR_STORE, line, slot, element);
        store->value = value;
        store->isRef = borrowedField(b->moduleIR, element);
        useOrigin(b, store)->store = MIR_USE_FIELD;
    }
    endElements(b, loop);
    return carry(b, allocation, line);
}

/** @brief One typed operation for explicit, derived and implicit snapshot uses. */
static MirInst *providerInst(Builder *b, ProviderId op, int line, MirTypeId result, MirInst *self, MirInst *arg) {
    MirInst *i = emit(b, MIR_CALL, line, providerMethod(op)->name);
    i->data.provider = op;
    i->callId = b->moduleIR->calls.len;
    *(MirCallSite *)vecPush(&b->moduleIR->calls) = (MirCallSite){
        .caller = b->fn->id, .uid = i->uid, .kind = MIR_CALL_INTRINSIC, .declId = SIZE_MAX
    };
    i->typeId = result;
    mirAppendInput(b->arena, &i->inputs, self);
    if (arg) mirAppendInput(b->arena, &i->inputs, arg);
    return i;
}

/** @brief Use explicit authorization for copies, including nested member hooks. */
static MirInst *copyPlace(Builder *b, Type *t, MirPlace p, int line, bool clone) {
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    MirValueCapabilities caps = mirClassifyValue(b->moduleIR, id);
    StructDef *sd = t->kind == TY_STRUCT || t->kind == TY_GENERIC ? t->sdef : NULL;
    if (clone && mirCapabilityElement(b->moduleIR, id, PF_CLONE)) {
        MirInst *addr = placeAddress(b, p, id, line, false);
        return providerInst(b, mirOwnerHook(b->moduleIR, id, PH_CLONE), line, id, addr, NULL);
    }
    FuncDef *hook = !sd ? NULL : clone ? sd->cloneMethod : sd->copyMethod;
    if (hook) {
        MirInst *addr = placeAddress(b, p, id, line, false);
        MirInst *call = hookCall(b, t, hook, line, addr, NULL);
        if (call->opcode == MIR_CALL)
            ((MirCallSite *)vecAt(&b->moduleIR->calls, call->callId))->implicitCopy = !clone;
        return call;
    }
    if (mirEnum(b->moduleIR, id) && (clone ? caps.clone : caps.copy) == MIR_PROTOCOL_DERIVED)
        return copyEnum(b, t, p, id, line, clone);
    if (caps.copy == MIR_PROTOCOL_TRIVIAL && (!clone || caps.clone == MIR_PROTOCOL_TRIVIAL ||
                                              caps.clone == MIR_PROTOCOL_DERIVED)) {
        MirInst *read = accessPlace(b, MIR_LOAD, line, p, id);
        read->isRef = borrowedMember(b->moduleIR, p, id);
        return read;
    }
    if (t->kind == TY_ARRAY && t->asize > 0 &&
        (clone ? caps.clone : caps.copy) == MIR_PROTOCOL_DERIVED) {
        MirInst *src = placeAddress(b, p, id, line, false);
        if (loopElements(t)) return fillArray(b, t, id, NULL, src, clone, line);
        Vec elements;
        vecInit(&elements, b->arena, sizeof(MirInst *));
        for (int64_t n = 0; n < t->asize; n++) {
            MirInst *index = emit(b, MIR_INT, line, NULL);
            index->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            index->data.integer = n;
            MirPlace element = {MP_INDEX, {.key = NULL}, src, index};
            *(MirInst **)vecPush(&elements) = copyPlace(b, t->inner, element, line, clone);
        }
        carryInputs(b, &elements, line);
        MirInst *array = emit(b, MIR_AGGREGATE, line, NULL);
        array->typeId = id;
        array->inputs = mirFreezeInputs(elements);
        return array;
    }
    if ((clone ? caps.clone : caps.copy) != MIR_PROTOCOL_DERIVED || !sd ||
        mirShape(b->moduleIR, id) == MIR_OPAQUE || (caps.obligations.declared & MIR_VALUE_RELEASE))
        return emit(b, MIR_GAP, line, "missing-copy-protocol");
    MirInst *src = placeAddress(b, p, id, line, false);
    MirInst *out = emit(b, MIR_AGGREGATE, line, NULL);
    out->typeId = id;
    for (size_t j = 0; j < sd->fields.len; j++) {
        FieldDef *f = *(FieldDef **)vecAt(&sd->fields, j);
        Type *ft = memberType(b, t, f);
        MirInst *v = copyPlace(b, ft, (MirPlace){MP_FIELD, {.key = f->name}, src, NULL}, line, clone);
        out = carry(b, out, line);
        MirInst *store = accessPlace(b, MIR_STORE, line, (MirPlace){MP_FIELD, {.key = f->name}, out, NULL},
                                     lowerType(b->moduleIR, b->instance, ft));
        store->value = v;
        store->isRef = borrowedField(b->moduleIR, v->typeId);
    }
    return out;
}

static MirBlock *whenActive(Builder *b, const char *name, int line);

/** @brief A mixed product has a whole-value loan in addition to its
 * component owners. Transferring any component invalidates that loan.
 * Transferring the product discharges all of its components on this edge.
 * Activity analysis folds tests with a unique incoming state. */
static void endStagePlace(Builder *b, const char *key, int line, bool once) {
    bool seen = mayEnd(b, key);
    if (!seen) *(const char **)vecPush(&b->ended) = key;
    MirBlock *skip = once && seen ? whenActive(b, key, line) : NULL;
    useOrigin(b, emit(b, MIR_END, line, key))->form = MIR_FROM_MOVE;
    if (skip) {
        jump(b, skip, line);
        b->current = skip;
    }
}

/** @brief Borrowed call arguments bypass implicit construction. */
static MirInst *ownedExpr(Builder *b, Expr *e, bool returning) {
    if (e && e->pipeStage) {
        Expr *saved = b->ownStage;
        b->ownStage = e;
        MirInst *v = expr(b, e);
        b->ownStage = saved;
        return v;
    }
    if (e && (e->pipeUse || e->tupleProjection) && !e->fromMethod) {
        MirPlace part;
        StageInput *s = stageSource(b, e, &part);
        MirTypeId id = lowerType(b->moduleIR, b->instance, e->type);
        if (!s && e->tupleProjection && (mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RESOURCE)) {
            StageInput *whole = stageSource(b, e->u.field.obj, &part);
            if (whole && !whole->external)
                return emit(b, MIR_GAP, e->line, "pipeline-overlap");
        }
        if (s && !s->external && (mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RESOURCE)) {
            SourceSpan saved = b->span;
            b->span = e->span;
            StageInput *home = s->forwarded ? s->forwarded : s;
            if (home->parts && home->place.kind) {
                if (strcmp(home->place.key, part.key)) {
                    endStagePlace(b, home->place.key, e->line, true);
                } else {
                    for (size_t k = 0; k < home->layout->count; ++k)
                        if (mirValueObligations(b->moduleIR, home->layout->fields[k].type).effective & MIR_VALUE_RESOURCE)
                            endStagePlace(b, home->parts[k].key, e->line, false);
                }
            }
            MirInst *v = accessPlace(b, MIR_LOAD, e->line, part, id);
            useOrigin(b, v)->form = MIR_FROM_RESULT;
            endStagePlace(b, part.key, e->line, false);
            b->span = saved;
            return v;
        }
    }
    if (!e || e->fromMethod || consumeRepresentation(e) || (e->kind != EX_IDENT && e->kind != EX_FIELD &&
        e->kind != EX_INDEX && e->kind != EX_DEREF)) return expr(b, e);
    Type *t = concrete(b->instance, e->type);
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    if (!(mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_COPY)) return expr(b, e);
    size_t start = b->temporaries.len;
    MirPlace p = lowerPlace(b, e);
    if (!p.kind) return emit(b, MIR_GAP, e->line, "copy-place");
    if (returning && p.kind == MP_LOCAL && !matchBorrow(b, p.key, false)) {
        bool param = false;
        for (size_t n = 0; n < b->fn->params.len; n++)
            if (!strcmp(((MirParam *)vecAt(&b->fn->params, n))->binding, p.key)) param = true;
        if (!param) {
            MirInst *v = accessPlace(b, MIR_LOAD, e->line, p, id);
            useOrigin(b, v)->form = MIR_FROM_LOCAL;
            return v;
        }
    }
    MirInst *result = copyPlace(b, t, p, e->line, false);
    finishReceivers(b, start, e->line);
    return result;
}

/** @brief A take input is already an explicitly transferred value. Forward
 * it once or let its own scope retire it. No ordinary local gets this rule. */
static MirInst *delivery(Builder *b, Expr *e) {
    if (e->prefix == PREFIX_MOVE) return moveValue(b, e);
    const MirDecl *owner = b->instance->resume ?
        mirDecl(b->moduleIR, b->instance->parent->ordinal) : b->fn->decl;
    if (e->kind == EX_IDENT && !e->pipeUse && !e->fromMethod && owner->incomingBindings) {
        FuncDef *f = b->instance->func;
        for (size_t k = 0; k < f->params.len; k++) {
            if (!mirReceives(b->moduleIR, owner, k)) continue;
            Param *p = *(Param **)vecAt(&f->params, k);
            const char *key = p->cname ? p->cname : p->name;
            if (strcmp(key, binding(e))) continue;
            MirInst *v = expr(b, e);
            useOrigin(b, v)->form = MIR_FROM_INPUT;
            emit(b, MIR_END, e->line, key);
            return v;
        }
    }
    return ownedExpr(b, e, false);
}

/** @brief Keep an independent snapshot across replacement and cleanup calls. */
static MirPlace snapshot(Builder *b, MirInst *v, int line) {
    v = carry(b, v, line);
    MirPlace p = local(arenaPrintf(b->arena, "$owned%zu", b->origins->lines.len));
    MirInst *save = accessPlace(b, MIR_STORE, line, p, v->typeId);
    save->value = v;
    save->declaration = true;
    return p;
}

/** @brief A deferred overwrite queues an independent plain value. At exit
 * live owners are already at their deadline and release in reverse order. */
static void releaseValue(Builder *b, Type *t, MirPlace p, int line, MirRegionId scope, bool enqueue) {
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    unsigned flags = mirValueObligations(b->moduleIR, id).effective;
    if (!(flags & MIR_VALUE_RELEASE) || (enqueue && !(flags & MIR_VALUE_DEFER))) return;
    if (mirCapabilityElement(b->moduleIR, id, PF_RELEASE)) {
        MirInst *addr = placeAddress(b, p, id, line, true);
        MirTypeId unit = mirInternType(b->moduleIR, (MirType){.kind = MT_VOID, .name = "void"});
        providerInst(b, mirOwnerHook(b->moduleIR, id, PH_RELEASE), line, unit, addr, NULL);
        return;
    }
    if (mirEnum(b->moduleIR, id)) {
        releaseEnum(b, t, p, id, line, scope, enqueue);
        return;
    }
    if (t->kind == TY_ARRAY && t->asize > 0) {
        MirInst *base = placeAddress(b, p, id, line, true);
        if (loopElements(t)) {
            ElementLoop loop = beginElements(b, 0, t->asize, !enqueue, line);
            MirPlace item = {MP_INDEX, {.key = NULL}, base, loop.index};
            releaseValue(b, t->inner, item, line, scope, enqueue);
            endElements(b, loop);
            return;
        }
        for (int64_t n = 0; n < t->asize; n++) {
            MirInst *index = emit(b, MIR_INT, line, NULL);
            index->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            index->data.integer = enqueue ? n : t->asize - n - 1;
            releaseValue(b, t->inner, (MirPlace){MP_INDEX, {.key = NULL}, base, index}, line, scope, enqueue);
        }
        return;
    }
    if (mirShape(b->moduleIR, id) == MIR_OPAQUE || !t->sdef) {
        emit(b, MIR_GAP, line, "release-layout");
        return;
    }
    StructDef *sd = t->sdef;
    FuncDef *f = sd->releaseMethod;
    bool later = scope && f && (f->resourceProtocol & RP_DEFER);
    if (later && !enqueue) return;
    MirInst *addr = placeAddress(b, p, id, line, true);
    if (later) {
        const MirRecord *r = mirRecord(b->moduleIR, id);
        bool composite = false;
        for (size_t k = 0; k < r->count; k++)
            if (mirValueObligations(b->moduleIR, r->fields[k].type).effective & MIR_VALUE_RELEASE)
                composite = true;
        MirInst *call = composite ? protocolCall(b, cleanupDecl(b, t, id), line, addr, NULL) :
                                    hookCall(b, t, f, line, addr, NULL);
        if (call->opcode == MIR_CALL)
            ((MirCallSite *)vecAt(&b->moduleIR->calls, call->callId))->deferScope = scope;
        return;
    }
    if (f && !enqueue) hookCall(b, t, f, line, addr, NULL);
    for (size_t n = 0; n < sd->fields.len; n++) {
        size_t k = enqueue ? n : sd->fields.len - 1 - n;
        FieldDef *field = *(FieldDef **)vecAt(&sd->fields, k);
        Type *ft = memberType(b, t, field);
        MirTypeId member = lowerType(b->moduleIR, b->instance, ft);
        if (!(mirValueObligations(b->moduleIR, member).effective & MIR_VALUE_RELEASE)) continue;
        releaseValue(b, ft, (MirPlace){MP_FIELD, {.key = field->name}, addr, NULL}, line, scope, enqueue);
    }
}

/** @brief Loads of internal join slots can own fresh results. Consult the source form. */
static bool borrowedSource(Builder *b, MirInst *value) {
    MirSourceForm form = useOrigin(b, value)->form;
    return form == MIR_FROM_LOCAL || form == MIR_FROM_PARAM || form == MIR_FROM_PLACE;
}

/** @brief Place arguments stay owned by the caller. Results and explicit
 * extractions transfer into a temporary ending at the call boundary. */
static void finishArgument(Builder *b, Expr *source, MirInst *arg, bool converted) {
    if (!(mirValueObligations(b->moduleIR, arg->typeId).effective & MIR_VALUE_RELEASE)) return;
    if (borrowedSource(b, arg)) return;
    if (!converted && arg->opcode == MIR_LOAD && source->prefix == PREFIX_NONE &&
        !source->pipeStage && source->kind != EX_MATCH && source->kind != EX_COALESCE) return;
    Type *t = concrete(b->instance, converted && source->fromTarget ? source->fromTarget : source->type);
    releaseValue(b, t, snapshot(b, arg, source->line), source->line, 0, false);
}

/** @brief Resolve the lexical owner even when an outer slot is written inside a loop. */
static MirRegionId ownerScope(Builder *b, const char *key) {
    for (size_t n = b->owned.len; n; n--) {
        OwnedLocal *slot = vecAt(&b->owned, n - 1);
        if (!slot->pending && !strcmp(slot->place.key, key)) return slot->scope;
    }
    return 0;
}

/** @brief A mutable parameter borrows an initialized record. Replacing a
 * value field leaves the caller's cleanup obligation on exactly the same
 * slot. Only the displaced value is ours to retire, synchronously. Never
 * infer a caller deadline or follow another reference, index or payload. */
static bool borrowedReplacement(Builder *b, Expr *dst, MirTypeId id) {
    if (mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_DEFER) return false;
    while (dst && dst->kind == EX_FIELD) {
        dst = dst->u.field.obj;
        Type *type = concrete(b->instance, dst->type);
        if (!type) return false;
        if (type->kind != TY_REF) continue;
        if (!type->mut || dst->kind != EX_IDENT || matchBorrow(b, binding(dst), true)) return false;
        for (size_t j = 0; j < b->fn->params.len; ++j) {
            MirParam *param = vecAt(&b->fn->params, j);
            if (param->kind == MIR_PARAM_REF && !strcmp(param->binding, binding(dst))) return true;
        }
        return false;
    }
    return false;
}

/** @brief Without a disjointness proof, another mutable path through the
 * same enclosing value may also replace a borrowed variant. Bound work on
 * large type DAGs and retain the restriction when the budget is exhausted. */
static bool coversOwner(MirModule *m, MirTypeId id, MirTypeId owner, unsigned *budget) {
    if (id == owner || !*budget) return true;
    --*budget;
    const MirType *type = mirType(m, id);
    if (type && (type->kind == MT_REF || mirIsView(type)))
        return type->writable && coversOwner(m, type->element, owner, budget);
    if (type && type->kind == MT_ARRAY) return coversOwner(m, type->element, owner, budget);
    const MirEnum *e = mirEnum(m, id);
    for (size_t j = 0; e && j < e->count; ++j)
        for (size_t k = 0; k < e->variants[j].count; ++k)
            if (coversOwner(m, e->variants[j].payloadTypes[k], owner, budget)) return true;
    const MirRecord *r = mirRecord(m, id);
    if (!r) return false;
    for (size_t j = 0; j < r->count; ++j)
        if (coversOwner(m, r->fields[j].type, owner, budget)) return true;
    return false;
}

/** @brief A method specialized on both type argument lists already has
 * a concrete self. Shared bodies still need a separate receiver binding. */
static bool needsCallOwner(FuncDef *f) {
    if (!f || !f->owner || !f->owner->typeParams.len) return false;
    FuncDef *tmpl = planTemplate(f);
    return !(f->stagedBody && tmpl && tmpl->typeParams.len);
}

/** @brief Recover a fully instantiated generic receiver for a method, operator or associated
 * call. */
static Type *callOwner(Builder *b, Expr *e, FuncDef *f) {
    if (!needsCallOwner(f)) return NULL;
    Type *t = e->kind == EX_METHOD ? e->u.method.recv->type :
              e->kind == EX_BIN ? e->u.bin.left->type : planAssocOwner(e);
    t = concrete(b->instance, t);
    if (t && t->kind == TY_REF) t = t->inner;
    if (!t || t->kind != TY_GENERIC || t->sdef != f->owner || ttHasParam(t)) return NULL;
    return ttGeneric(b->instance->tt, t->sdef, &t->targs);
}

/** @brief Resolve an operation checked against a parameter after selecting its receiver. */
static FuncDef *instanceMethod(Builder *b, Expr *e) {
    if (e->kind != EX_METHOD || planDynCall(e) || e->dynTrait || !e->u.method.recv->type ||
        !ttHasParam(e->u.method.recv->type)) return NULL;
    Type *t = concrete(b->instance, e->u.method.recv->type);
    return t && !ttHasParam(t) ? findMethod(ttBase(t), e->u.method.name) : NULL;
}

/** @brief Link the instruction to the declaration, dispatch mode, ABI and selected output
 * operation. */
static void recordCall(Builder *b, MirInst *i, Expr *e, const MirDecl *d, MirOutput output) {
    MirModule *m = b->moduleIR;
    MirCallSite site = {.uid = i->uid, .caller = b->fn->id,
        .declId = d ? d->id : SIZE_MAX, .abi = d ? d->abi : MIR_ABI_UNKNOWN};
    if (e->isSpawn) site.group = mirEnclosingGroup(b->fn, b->current->scope, MIR_GROUP_NURSERY);
    site.boxedFrame = planBoxedCoro(e);
    if (!d && (planDynCall(e) || (e->kind == EX_METHOD && e->dynTrait))) site.kind = MIR_CALL_VIRTUAL;
    else if (i->calleeValue) {
        site.kind = MIR_CALL_INDIRECT;
        site.abi = MIR_ABI_C;
        site.slot = mirSlotContract(m, i->calleeValue);
        const MirType *t = mirType(m, i->calleeValue->typeId);
        if (t && t->kind == MT_FUNCTION) site.signature = i->calleeValue->typeId;
    } else if (d) site.kind = d->kind == MIR_DECL_BUILTIN ? MIR_CALL_INTRINSIC : MIR_CALL_DIRECT;
    FuncDef *worker = planParWorker(e);
    if (worker) {
        const MirDecl *target = resolveDecl(b, worker, NULL);
        site.kind = MIR_CALL_DIRECT;
        site.declId = target ? target->id : SIZE_MAX;
        site.abi = MIR_ABI_NATIVE;
        site.partition = planParFullOut(worker) ? MIR_ROWS : MIR_SPLIT;
    }
    if (output && mirOutputAccepts(m, output, &i->inputs)) {
        site.output = output;
        if (!d) site.kind = MIR_CALL_INTRINSIC;
    }
    i->callId = m->calls.len;
    *(MirCallSite *)vecPush(&m->calls) = site;
}

/** @brief Choose a readable call-site name from the source expression without changing
 * dispatch.
 *
 * Preserve a label for coverage reports even when there is no FuncDef.
 * An identifier here may refer to a callable value or checker special case.
 */
static const char *callLabel(Builder *b, Expr *e) {
    if (e->kind == EX_METHOD) return e->u.method.name;
    if (e->kind == EX_GENCALL) return e->u.gencall.name;
    if (e->kind == EX_ASSOC)
        return arenaPrintf(b->arena, "%s::%s", e->u.assoc.typeName, e->u.assoc.name);
    Expr *callee = e->u.call.callee;
    return callee && callee->kind == EX_IDENT ? callee->u.ident.name : "<expression>";
}

static MirInst *scalarBits(Builder *b, MirInst *v, int line);

/** @brief Adapt a checked argument to its formal parameter, taking an address or loading a
 * receiver when required.
 *
 * An addressable receiver aliases the original place. A value receiver
 * borrowed by self needs one local, including each intermediate of a chain.
 */
static MirInst *lowerArgument(Builder *b, Expr *r, const MirDecl *decl, size_t index) {
    Type *t = concrete(b->instance, r->type);
    if (!decl || index >= decl->parameterTypes.len || !t) return exprForUse(b, r, true);
    MirTypeId id = ((const MirTypeId *)decl->parameterTypes.data)[index];
    const MirType *self = mirType(b->moduleIR, id);
    if (self && self->kind != MT_REF && t->kind == TY_REF && !index) {
        MirPlace p = {.kind = MP_DEREF, .base = exprForUse(b, r, true)};
        return accessPlace(b, MIR_LOAD, r->line, p, id);
    }
    if (!self || self->kind != MT_REF || t->kind == TY_REF) return exprForUse(b, r, true);
    MirType actual = *self;
    MirPlace p;
    if (r->kind == EX_IDENT || r->kind == EX_FIELD ||
        r->kind == EX_DEREF || r->kind == EX_INDEX) {
        p = lowerPlace(b, r);
        if (!p.kind) return emit(b, MIR_GAP, r->line, "receiver-address");
        actual.element = lowerType(b->moduleIR, b->instance, t);
    } else {
        MirInst *value = exprForUse(b, r, true);
        actual.element = value->typeId;
        p = local(arenaPrintf(b->arena, "$tmp%zu", value->uid));
        MirInst *store = accessPlace(b, MIR_STORE, r->line, p, value->typeId);
        store->declaration = true;
        store->value = value;
        if (mirValueObligations(b->moduleIR, value->typeId).effective & MIR_VALUE_RELEASE)
            *(OwnedLocal *)vecPush(&b->temporaries) = (OwnedLocal){p, t, b->current->scope, NULL, false};
    }
    /* Address the storage as declared. Read-only coercions apply at the
     * call boundary and must not change a local slot's identity. */
    MirInst *recv = accessPlace(b, MIR_ADDR, r->line, p, mirInternType(b->moduleIR, actual));
    recv->isRef = true;
    return recv;
}

#include "synchronization.inc"

/** @brief Translate the output contract attached to a library declaration into its MIR
 * operation. */
static MirOutput libraryOutput(FuncDef *f) {
    switch (planDeclaredOutput(f)) {
    case OUTPUT_BYTES: return MIR_IO_BYTES;
    case OUTPUT_FLUSH_COUT: return MIR_IO_FLUSH;
    default: return MIR_IO_NONE;
    }
}

/** @brief Share arithmetic operands and checked-mode semantics across expressions and updates. */
static MirInst *nativeBinary(Builder *b, int line, const char *op, MirInst *left, MirInst *right) {
    left = carry(b, left, line);
    MirInst *i = emit(b, MIR_BINARY, line, op);
    i->data.uncheckedBinary = b->instance->func->isUnchecked;
    mirAppendInput(b->arena, &i->inputs, left);
    mirAppendInput(b->arena, &i->inputs, right);
    return i;
}

/** @brief Recognize native short-circuit operators in both branch and value contexts. */
static bool shortCircuit(Expr *e) {
    return e && e->kind == EX_BIN && !planCallee(e) && !planNeedOp(e) && isLogicOp(e->u.bin.op);
}

/** @brief Build an enum from checked arguments, making implicit integer conversions explicit. */
static MirInst *variantValue(Builder *b, MirTypeId id, const char *name, Vec args, int line) {
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    size_t tag = mirVariantIndex(layout, name);
    if (tag == SIZE_MAX || layout->variants[tag].count != args.len)
        return emit(b, MIR_GAP, line, "enumval");
    carryInputs(b, &args, line);
    for (size_t k = 0; k < args.len; k++) {
        MirInst **arg = vecAt(&args, k);
        MirTypeId want = layout->variants[tag].payloadTypes[k];
        if (mirPayloadAccepts(b->moduleIR, want, (*arg)->typeId)) continue;
        const MirType *from = mirType(b->moduleIR, (*arg)->typeId);
        if (!from || from->kind != MT_BUILTIN || mirType(b->moduleIR, want)->kind != MT_BUILTIN)
            return emit(b, MIR_GAP, line, "enumval");
        MirInst *cast = emit(b, MIR_CAST, line, NULL);
        cast->typeId = want;
        mirAppendInput(b->arena, &cast->inputs, *arg);
        *arg = cast;
    }
    MirInst *value = emit(b, MIR_VARIANT, line, name);
    value->typeId = id;
    value->inputs = mirFreezeInputs(args);
    return value;
}

/** @brief Use the same variant identity for a test and a checked payload read. */
static MirInst *variantRead(Builder *b, MirInst *subject, const MirVariant *v,
                            size_t field, int line) {
    bool test = field == SIZE_MAX;
    MirInst *i = emit(b, test ? MIR_IS_VARIANT : MIR_PAYLOAD, line, v->name);
    i->typeId = test ? mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"})
                     : v->payloadTypes[field];
    i->data.payloadIndex = field;
    mirAppendInput(b->arena, &i->inputs, subject);
    return i;
}

static MirInst *displayArguments(Builder *b, Expr *call, Vec *actuals, PlanOutput output);
static bool streamInterpolation(Builder *b, Expr *call, Vec *args, PlanOutput role, MirInst **result);
static FuncDef *interpolationAppend(Builder *b, FuncDef *f);
static bool batchInterpolation(Builder *b, Expr *s, Expr *call, MirInst **result);
static MirInst *renderBytes(Builder *b, Type *t, FuncDef *f, MirInst *self, int line);
static void displayFailure(Builder *b, Type *t, MirInst *value, int line);

static MirInst *logicalValue(Builder *b, Expr *e);
static MirInst *coalesceValue(Builder *b, Expr *e);
/** @brief Evaluate a postfix projection once and lower its failure edge in place. */
static MirInst *unwrapValue(Builder *b, Expr *e);
/** @brief Lower a lexical or conditional value at its evaluation point. */
static MirInst *branchValue(Builder *b, Expr *e);
static MirInst *lowerMatch(Builder *b, Expr *subject, Vec *arms, Type *result, int line);

static MirInst *derivedEquality(Builder *b, Expr *e, Type *type);

/** @brief Take a checked declaration address. The only erased receiver is a
 * genuinely empty lambda environment, synthesized locally by its adapter. */
static MirInst *functionValue(Builder *b, Expr *e, FuncDef *f, bool empty) {
    MirModule *m = b->moduleIR;
    const MirDecl *d = resolveDecl(b, f, NULL);
    if (!d || (empty && !d->parameterTypes.len)) return emit(b, MIR_GAP, e->line, "function-target");
    if (d->incomingBindings) return emit(b, MIR_GAP, e->line, "take-function-signature");
    MirDecl *target = *(MirDecl **)vecAt(&m->declarations, d->id);
    target->addressed = true;
    target->emptyEnvironment = empty;
    MirInst *v = emit(b, MIR_SCALAR, e->line, "fn-pointer");
    v->data.function = d->id + 1;
    v->typeId = mirInternType(m, (MirType){.kind = MT_FUNCTION, .element = d->returnType,
            .argCount = d->parameterTypes.len - empty,
            .argIds = d->parameterTypes.len > empty ? (const MirTypeId *)d->parameterTypes.data + empty : NULL});
    return v;
}

/** @brief A staged i64 range cursor has a constant width even when its
 * magnitude fits i32. Retain it as one constant for definite initialization
 * and bounds analysis. Do not fold arbitrary source-level conversions. */
static bool generatedIndex(Expr *e) {
    return e->kind == EX_CONV && e->type && ttIs(e->type, "i64") &&
           e->u.conv.operand->kind == EX_INT && !e->u.conv.operand->u.digits &&
           e->u.conv.operand->u.ival >= 0 && !planConvCheck(e);
}

/** @brief Emit the expression's own operations before applying result-use and continuation
 * rules. */
static MirInst *rawExpr(Builder *b, Expr *e) {
    MirInst *i;
    if (generatedIndex(e)) {
        i = emit(b, MIR_INT, e->line, NULL);
        i->data.integer = e->u.conv.operand->u.ival;
        return i;
    }
    if (consumeRepresentation(e)) {
        Expr *obj = e->u.field.obj;
        MirInst *source = obj->prefix == PREFIX_MOVE ? moveValue(b, obj) : expr(b, obj);
        if (!b->current || !source) return NULL;
        const MirRecord *record = mirRecord(b->moduleIR, source->typeId);
        if (!record || record->count != 1 || borrowedSource(b, source))
            return emit(b, MIR_GAP, e->line, "implicit-construction");
        MirPlace p = {MP_FIELD, {.key = record->fields[0].name}, source, NULL};
        return accessPlace(b, MIR_LOAD, e->line, p, record->fields[0].type);
    }
    /* Keep literal construction in the target width, including the negative
     * signed endpoint whose positive magnitude has no signed representation.
     * tryFrom adapts literals to the direct parent. For a floating parent
     * the token still carries an unsigned magnitude, even above INT64_MAX. */
    if (e->type && (e->type->scalarBase || (e->kind == EX_INT && ttIsFloat(e->type)) ||
                    (e->kind == EX_UN && e->prefix == PREFIX_NONE &&
                     !strcmp(e->u.un.op, "-") && (e->u.un.operand->kind == EX_INT ||
                                                    e->u.un.operand->kind == EX_FLOAT)))) {
        Type *base = e->type->scalarBase ? e->type->scalarBase : e->type;
        Expr *v = e->kind == EX_CONV ? e->u.conv.operand : e;
        bool neg = v->kind == EX_UN && v->prefix == PREFIX_NONE && !strcmp(v->u.un.op, "-");
        if (neg) v = v->u.un.operand;
        if (v->kind == EX_BOOL && ttIs(base, "bool")) {
            i = emit(b, MIR_BOOL, e->line, NULL);
            i->data.boolean = v->u.bval;
            return i;
        }
        if (v->kind == EX_INT && ttIsInteger(base)) {
            uint64_t n = (uint64_t)v->u.ival;
            i = emit(b, MIR_INT, e->line, NULL);
            i->data.integer = (int64_t)(neg ? 0 - n : n);
            return i;
        }
        if ((v->kind == EX_FLOAT || v->kind == EX_INT) && ttIsFloat(base)) {
            double n = v->kind == EX_FLOAT ? v->u.fval : (double)(uint64_t)v->u.ival;
            i = emit(b, MIR_FLOAT, e->line, NULL);
            i->data.real = neg ? -n : n;
            return i;
        }
    }
    if ((e->kind == EX_CALL || e->kind == EX_ASSOC || e->kind == EX_SIGN || e->stageValue) && e != b->evaluating) {
        int build = planCtSite(e);
        if (build >= 0) {
            MirPlace p = buildPlace(b, build);
            MirGlobal *g = vecAt(&b->moduleIR->globals, p.globalId);
            return accessPlace(b, MIR_LOAD, e->line, p, g->typeId);
        }
    }
    /*@@all-kinds*/ /* Keep every new expression visible in migration reports,
                      * including forms that currently lower to MIR_GAP. */
    switch (e->kind) {
    case EX_NULL: return emit(b, MIR_NULL, e->line, NULL);
    case EX_INT:
        i = emit(b, MIR_INT, e->line, NULL);
        i->data.integer = e->u.ival;
        return i;
    case EX_FLOAT:
        i = emit(b, MIR_FLOAT, e->line, NULL);
        i->data.real = e->u.fval;
        return i;
    case EX_BOOL:
        i = emit(b, MIR_BOOL, e->line, NULL);
        i->data.boolean = e->u.bval;
        return i;
    case EX_STR:
        i = emit(b, MIR_STRING, e->line, NULL);
        i->data.string = e->u.str.text;
        return i;
    case EX_UN: case EX_CONV: {
        if (e->kind == EX_UN && e->prefix != PREFIX_NONE) return explicitTransfer(b, e);
        bool cast = e->kind == EX_CONV;
        Expr *operand = cast ? e->u.conv.operand : e->u.un.operand;
        bool pointer = cast && e->type && (e->type->kind == TY_FN ||
            (operand->type && operand->type->kind == TY_REF && (ttIs(e->type, "u64") || ttIs(e->type, "i64"))));
        if (!pointer && (!e->type || concrete(b->instance, e->type)->kind != TY_BUILTIN || !operand->type ||
            concrete(b->instance, operand->type)->kind != TY_BUILTIN || planCallee(e) || planNeedOp(e)))
            return emit(b, MIR_GAP, e->line, "unary-or-cast");
        MirInst *v = expr(b, operand);
        if (!cast && !strcmp(e->u.un.op, "+")) return v;
        i = emit(b, cast ? MIR_CAST : MIR_UNARY, e->line, cast ? NULL : e->u.un.op);
        mirAppendInput(b->arena, &i->inputs, v);
        if (cast) {
            i->data.checkedCast = !b->instance->func->isUnchecked && planConvCheck(e);
            Type *to = concrete(b->instance, e->type), *from = concrete(b->instance, operand->type);
            if (to && from && (to->scalarBase || from->scalarBase))
                i->data.nominalBoundary = to == from ||
                    (to->scalarParent == from && !requiresValue(b, to, e, DERIVE_PACK)) ||
                    (from->scalarParent == to && !requiresValue(b, from, e, DERIVE_UNPACK));
        }
        return i;
    }
    case EX_STRUCTLIT: case EX_ARRAYLIT: return makeAggregate(b, e);
    case EX_REF: case EX_IDENT: case EX_DEREF: case EX_FIELD: case EX_INDEX: {
        if (e->kind == EX_IDENT && planCallee(e) && e->type && e->type->kind == TY_FN)
            return functionValue(b, e, planCallee(e), false);
        if (e->kind == EX_IDENT && planLenParam(e) >= 0) {
            size_t pos = (size_t)planLenParam(e);
            Vec *args = &b->instance->func->targs;
            Type *arg = pos < args->len ? *(Type **)vecAt(args, pos) : NULL;
            if (!arg || (arg->kind != TY_VALUE && arg->kind != TY_ARRAY))
                return emit(b, MIR_GAP, e->line, "unbound-static-value");
            if (arg->kind == TY_VALUE && ttIs(arg->inner, "bool")) {
                i = emit(b, MIR_BOOL, e->line, NULL);
                i->data.boolean = arg->number != 0;
                return i;
            }
            i = emit(b, MIR_INT, e->line, NULL);
            i->data.integer = arg->kind == TY_VALUE ? arg->number : arg->asize;
            return i;
        }
        bool address = e->kind == EX_REF;
        MirPlace p;
        /* Reading a reference member of a value uses the record snapshot.
         * A write or an explicit borrow must still address the actual slot. */
        MirTypeId owner = e->kind == EX_FIELD ? lowerType(b->moduleIR, b->instance, e->u.field.obj->type) : 0;
        if (stageSource(b, e, &p)) { /* stable input already selected */ }
        else if (mirIsView(mirType(b->moduleIR, owner)) ||
            (mirShape(b->moduleIR, owner) == MIR_REFS && e->u.field.obj->kind != EX_DEREF &&
             borrowedField(b->moduleIR, lowerType(b->moduleIR, b->instance, e->type)))) {
            p = (MirPlace){MP_FIELD, {.key = e->u.field.name}, exprForUse(b, e->u.field.obj, true), NULL};
        } else p = projectPlace(b, address ? e->u.ref.operand : e, address);
        if (!p.kind) return emit(b, MIR_GAP, e->line, "unsupported-place");
        Type *valueType = concrete(b->instance, e->type);
        i = accessPlace(b, address ? MIR_ADDR : MIR_LOAD, e->line, p, lowerType(b->moduleIR, b->instance, valueType));
        i->isRef = address || (p.kind != MP_LOCAL && valueType && valueType->kind == TY_REF) ||
                   borrowedMember(b->moduleIR, p, i->typeId);
        if (!address && p.kind != MP_LOCAL && p.kind != MP_GLOBAL && (!valueType ||
            (valueType->kind != TY_BUILTIN && valueType->kind != TY_REF && valueType->kind != TY_FN &&
             !i->isRef && mirShape(b->moduleIR, i->typeId) != MIR_PLAIN &&
             !(p.kind == MP_INDEX && mirViewElement(b->moduleIR, i->typeId)))))
            return emit(b, MIR_GAP, e->line, "aggregate-load");
        return i;
    }
    case EX_NEW: {
        MirInst *count = NULL;
        if (e->u.new_.count) {
            count = expr(b, e->u.new_.count);
            if (planNewAsBuffer(e)) {
                FuncDef *f = planCallee(e);
                const MirDecl *d = resolveDecl(b, f, callOwner(b, e, f));
                if (!d || d->parameterTypes.len != 1) return emit(b, MIR_GAP, e->line, "storage-constructor");
                MirInst *call = emit(b, MIR_CALL, e->line, d->name);
                call->typeId = d->returnType;
                mirAppendInput(b->arena, &call->inputs, count);
                recordCall(b, call, e, d, MIR_IO_NONE);
                return call;
            }
            MirTypeId result = lowerType(b->moduleIR, b->instance, e->type);
            if (!mirArrayAllocation(b->moduleIR, result, count->typeId))
                return emit(b, MIR_GAP, e->line, "array-initialization");
        }
        MirInst *init = NULL;
        Type *result = concrete(b->instance, e->type);
        MirTypeId ref = lowerType(b->moduleIR, b->instance, result);
        bool nonempty = !count || count->opcode != MIR_INT || count->data.integer;
        if (nonempty && requiresValue(b, e->u.new_.type, e, DERIVE_ZERO))
            return emit(b, MIR_GAP, e->line, "allocation-requires-authorized-default");
        const MirType *layout = mirType(b->moduleIR, ref);
        MirTypeId element = layout ? layout->element : 0;
        unsigned flags = mirValueObligations(b->moduleIR, element).effective;
        bool partial = !count && (flags & MIR_VALUE_EMPTY) && mirDefaultOperation(b->moduleIR, element) == MIR_GAP;
        if (!count && !partial && result && result->kind == TY_REF && (flags & (MIR_VALUE_RELEASE | MIR_VALUE_EMPTY))) {
            if (flags & MIR_VALUE_RELEASE) cleanupDecl(b, result->inner, element);
            init = zeroValue(b, result->inner, e->line);
            if (!init) return emit(b, MIR_GAP, e->line, "allocation-requires-empty");
        }
        i = emit(b, MIR_ALLOC, e->line, e->u.new_.type ? e->u.new_.type->name : e->u.new_.typeName);
        i->typeId = ref;
        if (init) {
            MirPlace dst = {.kind = MP_DEREF, .base = i};
            MirInst *store = accessPlace(b, MIR_STORE, e->line, dst, init->typeId);
            store->value = init;
            store->isRef = borrowedField(b->moduleIR, init->typeId);
        }
        if (count) {
            mirAppendInput(b->arena, &i->inputs, count);
        }
        /* Reuse attaches to this exact storage site. A constructor loop
         * may return a carried slice descriptor instead of MIR_ALLOC. */
        if (anReuse(e)) {
            if (flags & (MIR_VALUE_DROP | MIR_VALUE_RELEASE))
                emit(b, MIR_GAP, e->line, "overwrite-resource");
            else i->data.reuse = true;
        }
        if (count && nonempty && (flags & MIR_VALUE_EMPTY))
            return initializeSlice(b, i, e->u.new_.type, element, e->line);
        if (partial) {
            if (!(flags & (MIR_VALUE_DROP | MIR_VALUE_RELEASE)))
                i = initializeMembers(b, i, NULL, e->u.new_.type, element, e->line);
            else i = NULL;
            if (!i) return emit(b, MIR_GAP, e->line, "allocation-requires-empty");
        }
        return i;
    }
    case EX_BIN: {
        if (shortCircuit(e)) return logicalValue(b, e);
        if (e->formatPart == FSTR_APPEND) {
            MirInst *v = NULL;
            if (batchInterpolation(b, e, NULL, &v)) return v;
        }
        Type *receiver = concrete(b->instance, e->u.bin.left->type);
        if (receiver && isEqualityOp(e->u.bin.op) &&
            ((receiver->kind == TY_ANY && !planAnyTo(e->u.bin.left)) ||
             receiver->kind == TY_ARRAY ||
             (receiver->kind == TY_ENUM && !cmpIsNative(receiver))))
            return derivedEquality(b, e, receiver);
        FuncDef *f = planCallee(e);
        bool native = !planNeedOp(e);
        FuncDef *projection = NULL;
        bool scalarDisplay = false;
        if (!native && f && (e->formatPart == FSTR_APPEND || e->formatPart == FSTR_STREAM)) {
            Type *rt = concrete(b->instance, e->u.bin.right->type);
            FuncDef *op = findOp(b->instance->tt, ttBase(receiver), e->u.bin.op, rt, NULL);
            if (!op) projection = ttDisplayMethod(rt);
            if (!op && !projection && rt->scalarBase && !requiresValue(b, rt, e->u.bin.right, DERIVE_DISPLAY)) {
                op = findOp(b->instance->tt, ttBase(receiver), e->u.bin.op, rt->scalarBase, NULL);
                scalarDisplay = op != NULL;
            }
            if (op) f = op;
        }
        if (!f && !native) {
            /* A shared operator can be native for one instance and a
             * method for another. Resolve without changing the template. */
            Type *lhs = concrete(b->instance, e->u.bin.left->type);
            Type *rhs = concrete(b->instance, e->u.bin.right->type);
            const char *op = e->u.bin.op;
            if (lhs && rhs && !ttHasParam(lhs) && !ttHasParam(rhs)) {
                f = findOp(b->instance->tt, ttBase(lhs), op, ttBase(rhs),
                           !strcmp(op, "!=") ? "==" : NULL);
                native = !f && ((lhs->kind == TY_BUILTIN && rhs->kind == TY_BUILTIN) ||
                                (isEqualityOp(op) && cmpIsNative(lhs) && ttEquals(lhs, rhs))) &&
                         typeSupportsOp(b->instance->tt, lhs, op, rhs);
            }
        }
        if (f) {
            if (e->formatPart == FSTR_APPEND) f = interpolationAppend(b, f);
            const MirDecl *decl = resolveDecl(b, f, callOwner(b, e, f));
            MirInst *left = lowerArgument(b, e->u.bin.left, decl, 0);
            size_t mark = b->owned.len;
            pendingOperand(b, e->u.bin.left, left);
            MirInst *right;
            if (projection) {
                Expr *source = e->u.bin.right;
                Type *rt = concrete(b->instance, source->type);
                const MirDecl *hook = resolveDecl(b, projection, rt->kind == TY_GENERIC ? rt : NULL);
                MirInst *self = lowerArgument(b, source, hook, 0);
                if (!b->current || !self) return NULL;
                right = renderBytes(b, rt, projection, self, e->line);
            } else {
                right = lowerArgument(b, e->u.bin.right, decl, 1);
                if (scalarDisplay && right && b->current) right = scalarBits(b, right, e->line);
            }
            b->owned.len = mark;
            left = carry(b, left, e->line);
            MirOutput sink = libraryOutput(f);
            i = emit(b, MIR_CALL, e->line, decl->name);
            mirAppendInput(b->arena, &i->inputs, left);
            mirAppendInput(b->arena, &i->inputs, right);
            recordCall(b, i, e, decl, sink);
            finishArgument(b, e->u.bin.right, right, true);
            finishArgument(b, e->u.bin.left, left, true);
            /* A declared != already returns the requested comparison.
             * Negation belongs solely to the equality fallback. */
            if (!strcmp(e->u.bin.op, "!=") && !strcmp(f->name, "==")) {
                i->typeId = decl->returnType;
                i = carry(b, i, e->line);
                MirInst *negate = emit(b, MIR_UNARY, e->line, "!");
                mirAppendInput(b->arena, &negate->inputs, i);
                return negate;
            }
            return i;
        }
        if (native && e->type && concrete(b->instance, e->type)->kind == TY_BUILTIN &&
            strcmp(e->u.bin.op, "&&") && strcmp(e->u.bin.op, "||")) {
            MirInst *left = expr(b, e->u.bin.left);
            MirInst *right = expr(b, e->u.bin.right);
            return nativeBinary(b, e->line, e->u.bin.op, left, right);
        }
        if (native && e->type && ttIsError(e->type)) {
            /* A deferred method can occur inside a longer arithmetic tree.
             * Recover only operations proved by both concrete operands. */
            MirInst *left = expr(b, e->u.bin.left);
            MirInst *right = expr(b, e->u.bin.right);
            MirModule *m = b->moduleIR;
            if (left && right && mirIntegerOperand(mirType(m, left->typeId)) &&
                mirIntegerOperand(mirType(m, right->typeId)) && !isLogicOp(e->u.bin.op)) {
                MirTypeId common = mirAssignable(m, left->typeId, right) ? left->typeId :
                                   mirAssignable(m, right->typeId, left) ? right->typeId : 0;
                if (common) {
                    i = nativeBinary(b, e->line, e->u.bin.op, left, right);
                    i->typeId = isCmpOp(e->u.bin.op) ?
                        mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"}) : common;
                    return i;
                }
            }
        }
        return emit(b, MIR_GAP, e->line, arenaPrintf(b->arena, "operator:%s", e->u.bin.op));
    }
    case EX_LAMBDA: {
        if (planLamFnPtr(e)) {
            StructDef *sd = e->u.lambda.sdef;
            if (!sd || sd->methods.len != 1 || sd->fields.len)
                return emit(b, MIR_GAP, e->line, "capturing-function-pointer");
            return functionValue(b, e, *(FuncDef **)vecAt(&sd->methods, 0), true);
        }
        MirTypeId id = lowerType(b->moduleIR, b->instance, e->type);
        const MirRecord *layout = mirRecord(b->moduleIR, id);
        if (!layout || layout->count != e->u.lambda.inits.len)
            return emit(b, MIR_GAP, e->line, "closure-layout");
        StructDef *sd = e->u.lambda.sdef;
        const MirDecl *entry = sd && sd->methods.len == 1 ?
            resolveDecl(b, *(FuncDef **)vecAt(&sd->methods, 0), NULL) : NULL;
        if (!entry) return emit(b, MIR_GAP, e->line, "closure-entry");
        MirInst *env = emit(b, MIR_ENV, e->line, "closure");
        env->data.function = entry->id + 1;
        env->typeId = id;
        size_t mark = b->owned.len;
        for (size_t j = 0; j < e->u.lambda.inits.len; j++) {
            FieldInit *field = *(FieldInit **)vecAt(&e->u.lambda.inits, j);
            MirInst *source = ownedExpr(b, field->value, false);
            pendingOperand(b, field->value, source);
            env = carry(b, env, e->line);
            MirPlace p = {MP_FIELD, {.key = field->name}, env, NULL};
            const MirRecord *r = mirRecord(b->moduleIR, id);
            MirInst *store = accessPlace(b, MIR_STORE, e->line, p, r->fields[j].type);
            store->value = source;
            useOrigin(b, store)->store = MIR_USE_CAPTURE;
            store->isRef = borrowedField(b->moduleIR, store->typeId);
        }
        b->owned.len = mark;
        return env;
    }
    /* Variant values are EX_ENUMVAL after checking. An associated declaration
     * may carry a primitive identity instead of a native body. */
    case EX_ASSOC:
    case EX_METHOD: case EX_GENCALL: case EX_CALL: {
        if (e->kind == EX_ASSOC && planConstruction(e))
            return constructOption(b, e, planConstruction(e));
        Vec args;
        vecInit(&args, b->arena, sizeof(MirInst *));
        Vec *actuals = e->kind == EX_METHOD ? &e->u.method.args :
                       e->kind == EX_GENCALL ? &e->u.gencall.args :
                       e->kind == EX_ASSOC ? &e->u.assoc.args : &e->u.call.args;
        size_t mark = b->owned.len;
        PlanOutput output = planOutput(e);
        FuncDef *f = planCallee(e);
        if (output || (e->kind == EX_METHOD && f && actuals->len == 1)) {
            MirInst *result = NULL;
            if (streamInterpolation(b, e, actuals, output ? output : planDeclaredOutput(f), &result))
                return result;
        }
        if (output) return displayArguments(b, e, actuals, output);
        if (!f) f = planBuiltinDecl(e);
        if (!f) f = instanceMethod(b, e);
        PlanPadKind pad = e->kind == EX_METHOD && !strcmp(e->u.method.name,"__extc_pad") ?
                          planPadKind(e) : PLAN_PAD_NONE;
        if (f && (f->resourceProtocol & RP_RELEASE))
            return emit(b, MIR_GAP, e->line, "manual-release");
        Type *owner = callOwner(b, e, f);
        MirTypeId family = e->kind == EX_METHOD && e->dynTrait ?
            mirInternType(b->moduleIR, (MirType){.kind = MT_DYNAMIC, .name = e->dynTrait}) : 0;
        if (planDynCall(e))
            family = mirInternType(b->moduleIR, (MirType){.kind = MT_ANY, .name = "any"});
        const ProviderMethod *provider = f ? providerMethod(planProvider(f)) : NULL;
        if (provider && (provider->hook == PH_COMPLETE || provider->hook == PH_POLL) && e->kind == EX_METHOD) {
            MirInst *task = expr(b, e->u.method.recv);
            if (!b->current) return NULL;
            if (!task) return emit(b, MIR_GAP, e->line, "task-receiver");
            MirTypeId result = provider->result == PT_BOOL
                ? mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"})
                : mirCapabilityElement(b->moduleIR, task->typeId, PF_COMPLETION);
            return providerInst(b, planProvider(f), e->line, result, task, NULL);
        }
        int proto = f ? planCoroProto(f) : 0;
        if (proto && e->kind == EX_METHOD)
            family = lowerType(b->moduleIR, b->instance, ttBase(concrete(b->instance, e->u.method.recv->type)));
        const MirDecl *decl = proto ? coroutineDriver(b, family, proto, e->line) :
                              family ? dispatchDecl(b, e, family) :
                              e->kind == EX_METHOD && f && f->typeParams.len ? methodInstance(b,e,f,owner) :
                              resolveDecl(b, f, owner);
        if (e->kind == EX_METHOD && e->formatPart == FSTR_RENDER && f && decl) {
            Expr *source = e->u.method.recv;
            MirInst *self = lowerArgument(b, source, decl, 0);
            if (!b->current || !self) return NULL;
            return renderBytes(b, ttBase(concrete(b->instance, source->type)), f, self, e->line);
        }
        if (provider)
            return syncCall(b, e, decl, actuals, f);
        if (e->isSpawn && decl && (mirValueObligations(b->moduleIR, decl->returnType).effective & MIR_VALUE_RELEASE)) {
            Type *task = concrete(b->instance, e->type);
            if (!task || task->targs.len != 1) return emit(b, MIR_GAP, e->line, "task-result");
            cleanupDecl(b, *(Type **)vecAt(&task->targs, 0), decl->returnType);
        }
        MirInst *calleeValue = e->kind == EX_CALL && planCallViaFn(e) ? expr(b, e->u.call.callee) : NULL;
        MirInst *recv = NULL;
        Type *receiver = e->kind == EX_METHOD ? concrete(b->instance, e->u.method.recv->type) : NULL;
        if (!decl && receiver && receiver->kind == TY_FN && !strcmp(e->u.method.name, "call"))
            calleeValue = expr(b, e->u.method.recv);
        else if (e->kind == EX_METHOD) {
            recv = family ? dynamicReceiver(b, e, family) : lowerArgument(b, e->u.method.recv, decl, 0);
            *(MirInst **)vecPush(&args) = recv;
            pendingOperand(b, e->u.method.recv, recv);
        }
        FuncDef *worker = planParWorker(e);
        MirInst *lower = NULL;
        if (worker) {
            if (planParOwner(worker)) lower = expr(b, *(Expr **)vecAt(actuals, 0));
            else {
                lower = emit(b, MIR_INT, e->line, NULL);
                lower->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            }
        }
        /* Evaluate in lexical order. A label only selects an input slot
         * for the resulting SSA value, never an extra run-time operation. */
        if (e->argOrder)
            for (size_t j = 0; j < actuals->len; j++) *(MirInst **)vecPush(&args) = NULL;
        for (size_t step = worker ? 1 : 0; step < actuals->len; step++) {
            size_t j = e->argOrder ? e->argOrder[step] : step;
            Expr *source = *(Expr **)vecAt(actuals, j);
            /* Keep the byte extent alive as an input, including across
             * branches in the following element-count expression. */
            if (!j && e->kind == EX_GENCALL && planPrimitive(e) == PRIM_VIEW &&
                source->kind == EX_FIELD && ttIsViewType(source->u.field.obj->type) &&
                source->u.field.obj->type->mut)
                source = source->u.field.obj;
            bool receive = mirReceives(b->moduleIR, decl, j + (recv != NULL)) ||
                (e->kind == EX_GENCALL && planPrimitive(e) == PRIM_PUT && j == 2);
            MirInst *arg = receive ? delivery(b, source) :
                exprForUse(b, source, !e->isSpawn && !worker);
            if (e->isSpawn && receive && arg &&
                (mirValueObligations(b->moduleIR, arg->typeId).effective & MIR_VALUE_RELEASE))
                cleanupDecl(b, concrete(b->instance, source->type), arg->typeId);
            pendingOperand(b, source, arg);
            if (e->argOrder) *(MirInst **)vecAt(&args, j + (recv != NULL)) = arg;
            else *(MirInst **)vecPush(&args) = arg;
        }
        b->owned.len = mark;
        calleeValue = carry(b, calleeValue, e->line);
        carryInputs(b, &args, e->line);
        if (pad && decl && args.len == 7) {
            /* Parser order is value, width, fill, align, precision, type.
             * The checked method takes precision before fill for floats. */
            MirInst **v = (MirInst **)args.data;
            Expr *align = *(Expr **)vecAt(actuals,3);
            if (align->kind == EX_INT && align->u.ival < 0 && v[4]->opcode == MIR_INT)
                v[4]->data.integer = pad == PLAN_PAD_TEXT ? 0 : 1;
            args.len = 5;
            if (pad == PLAN_PAD_FLOAT) {
                MirInst *precision = v[5];
                v[5] = v[4];
                v[4] = v[3];
                v[3] = precision;
                args.len++;
            }
            if (args.len != decl->parameterTypes.len) return emit(b,MIR_GAP,e->line,"pad-signature");
            for (size_t n = 1; n < args.len; ++n) {
                MirTypeId want = ((const MirTypeId *)decl->parameterTypes.data)[n];
                if (want == v[n]->typeId || mirIsView(mirType(b->moduleIR,want))) continue;
                MirInst *cast = emit(b,MIR_CAST,e->line,NULL);
                cast->typeId = want;
                mirAppendInput(b->arena, &cast->inputs, v[n]);
                v[n] = cast;
            }
        }
        if (worker && args.len >= 2) {
            /* Reorder values only after evaluating the source operands. */
            size_t n = args.len;
            vecPush(&args);
            MirInst **v = (MirInst **)args.data;
            MirInst *threads = v[n-1], *upper = v[n-2];
            memmove(v+3, v, (n-2)*sizeof *v);
            v[0] = threads;
            v[1] = carry(b, lower, e->line);
            v[2] = upper;
        }
        /* A payload read from an indexed resource slot is borrowed. Until
         * disjointness is known, do not lend its storage to a mutating call. */
        for (MatchBorrow *borrow = b->matched; borrow; borrow = borrow->parent) {
            if (!borrow->slotType && !borrow->borrowedRecord) continue;
            for (size_t n = 0; n < args.len; n++) {
                MirTypeId id = (*(MirInst **)vecAt(&args, n))->typeId;
                const MirType *t = mirType(b->moduleIR, id);
                unsigned budget = 128;
                if (borrow->borrowedRecord && t &&
                    (t->kind == MT_REF || mirIsView(t) || mirBorrowedAggregate(b->moduleIR, id)) &&
                    coversOwner(b->moduleIR, id, borrow->borrowedRecord, &budget))
                    return emit(b, MIR_GAP, e->line, "active-payload-borrow");
                if (borrow->slotType && t && ((mirIsView(t) && t->element == borrow->slotType) ||
                          mirBorrowedAggregate(b->moduleIR, id) ||
                          (t->kind == MT_REF && mirBorrowedAggregate(b->moduleIR, t->element))))
                    return emit(b, MIR_GAP, e->line, "active-slot-borrow");
            }
        }
        if (!decl && e->kind == EX_GENCALL && planPrimitive(e) == PRIM_WEAK_UPGRADE) {
            /* A successful upgrade creates a strong lifetime obligation on
             * the result Arena, so ordinary placement must see the site. */
            i = emit(b, MIR_ALLOC, e->line, "weakUpgrade");
            i->data.upgrade = true;
            i->inputs = mirFreezeInputs(args);
            return i;
        }
        if (!decl && e->kind == EX_GENCALL && planPrimitive(e) == PRIM_ALLOC) {
            /* An explicit count on a reference allocation is in elements.
             * A public slice additionally carries its upper bound. */
            if (requiresValue(b, *(Type **)vecAt(&e->u.gencall.targs, 0), e, DERIVE_STORAGE))
                return emit(b, MIR_GAP, e->line, "allocation-requires-authorized-default");
            i = emit(b, MIR_ALLOC, e->line, "counted");
            i->inputs = mirFreezeInputs(args);
            return i;
        }
        if (!decl && e->kind == EX_GENCALL && planPrimitive(e))
            decl = primitiveDecl(b, e, &args);
        /* Word operations retain only their fully evaluated operands. */
        if (decl && !calleeValue && !e->isSpawn &&
            ((decl->primitive == PRIM_MUL_FULL64 && args.len == 2) ||
             (decl->primitive == PRIM_FLOAT_BITS && args.len == 1))) {
            MirInst *value = emit(b, args.len == 2 ? MIR_BINARY : MIR_UNARY, e->line,
                                  primitiveName(decl->primitive));
            value->inputs = mirFreezeInputs(args);
            return value;
        }
        if (decl && decl->primitive == PRIM_SINGLE && !args.len && !calleeValue)
            return zeroValue(b, e->type, e->line);
        MirOutput sink = libraryOutput(f);
        i = emit(b, MIR_CALL, e->line, decl ? decl->name : callLabel(b, e));
        i->inputs = mirFreezeInputs(args);
        i->calleeValue = calleeValue;
        recordCall(b, i, e, decl, sink);
        if (e->type && e->type->kind == TY_NEVER) return i;
        if (!planParWorker(e)) {
            /* Only the formatted value can own temporary storage. The
             * remaining pad inputs are parser literals reordered above. */
            for (size_t n = pad && actuals->len ? 1 : actuals->len; n; n--) {
                size_t j = e->argOrder ? e->argOrder[n - 1] : n - 1;
                Expr *source = *(Expr **)vecAt(actuals, j);
                MirInst *arg = *(MirInst **)vecAt(&args, j + (recv != NULL));
                if (!mirReceives(b->moduleIR, decl, j + (recv != NULL)))
                    finishArgument(b, source, arg, true);
            }
            if (recv && concrete(b->instance, e->u.method.recv->type)->kind != TY_REF)
                finishArgument(b, e->u.method.recv, recv, true);
        }
        return i;
    }
    case EX_SLICE: {
        Expr *obj = e->u.slice.obj;
        Type *src = concrete(b->instance, obj->type);
        MirTypeId result = lowerType(b->moduleIR, b->instance, e->type);
        const MirType *view = mirType(b->moduleIR, result);
        if (!src || !mirIsView(view) || !mirViewElement(b->moduleIR, view->element))
            return emit(b, MIR_GAP, e->line, "slice");
        MirInst *base;
        if (src->kind == TY_ARRAY) {
            MirPlace place = lowerPlace(b, obj);
            if (!place.kind) return emit(b, MIR_GAP, e->line, "slice-place");
            base = accessPlace(b, MIR_ADDR, obj->line, place, addressType(b, src, place));
            base->isRef = true;
        } else if (src->kind == TY_REF && !src->nullable && ttIsViewType(src->inner)) {
            base = viewReceiver(b, obj, src, true);
        } else if (ttIsViewType(src) ||
                   (src->kind == TY_REF && !src->nullable && src->inner->kind == TY_ARRAY)) {
            base = exprForUse(b, obj, true);
        } else return emit(b, MIR_GAP, e->line, "slice");
        MirInst *lo = expr(b, e->u.slice.lo);
        if (!lo) {
            lo = emit(b, MIR_INT, e->line, NULL);
            lo->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
        }
        MirInst *hi = expr(b, e->u.slice.hi);
        base = carry(b, base, e->line);
        lo = carry(b, lo, e->line);
        i = emit(b, MIR_VIEW, e->line, NULL);
        mirAppendInput(b->arena, &i->inputs, base);
        mirAppendInput(b->arena, &i->inputs, lo);
        if (hi) mirAppendInput(b->arena, &i->inputs, hi);
        return i;
    }
    case EX_TRY: case EX_SIGN: return unwrapValue(b, e);
    case EX_ENUMVAL: {
        MirTypeId id = lowerType(b->moduleIR, b->instance, e->type);
        if (!mirEnum(b->moduleIR, id)) return emit(b, MIR_GAP, e->line, "enumval");
        Vec args;
        vecInit(&args, b->arena, sizeof(MirInst *));
        size_t mark = b->owned.len;
        for (size_t j = 0; j < e->u.enumval.args.len; j++) {
            Expr *arg = *(Expr **)vecAt(&e->u.enumval.args, j);
            *(MirInst **)vecPush(&args) = aggregateOperand(b, arg);
        }
        b->owned.len = mark;
        return variantValue(b, id, e->u.enumval.variant, args, e->line);
    }
    case EX_BLOCK: case EX_IF: return branchValue(b, e);
    case EX_COALESCE: return coalesceValue(b, e);
    case EX_MATCH: return lowerMatch(b, e->u.match_.scrutinee, &e->u.match_.arms, e->type, e->line);
    case EX_DYN: {
        MirTypeId family = lowerType(b->moduleIR, b->instance, e->type);
        MirInst *v = expr(b, e->u.dynv.payload);
        Type *payload = concrete(b->instance, e->u.dynv.payloadType);
        return boxDynamic(b, family, payload, v, e->line);
    }
    case EX_EXT: {
        MirRegionId group = mirEnclosingGroup(b->fn, b->current->scope, MIR_GROUP_DOMAIN);
        MirInst *handle = expr(b, e->u.ext_.call);
        if (!b->current) return NULL;
        if (!group || !handle) return emit(b, MIR_GAP, e->line, "domain-task");
        const MirDecl *driver = coroutineDriver(b, handle->typeId, 8, e->line);
        MirInst *enrol = protocolCall(b, driver, e->line, handle, NULL);
        if (enrol->opcode == MIR_CALL)
            ((MirCallSite *)vecAt(&b->moduleIR->calls, enrol->callId))->group = group;
        return enrol;
    }
    case EX_SPLICE: /* a generator may never reach the value IR */
    default: return emit(b, MIR_GAP, e->line, "expression");
    }
}

/** @brief A fatal edge has no successor and crosses no cleanup boundary. */
static void terminate(Builder *b, MirTerm term, int line, MirInst *message) {
    b->current->term = term;
    b->current->line = line;
    b->current->value = message;
    b->current = NULL;
}

/** @brief Guard the *read* of the old slot as well as its cleanup. */
static MirBlock *whenActive(Builder *b, const char *name, int line) {
    MirBlock *p = b->current;
    MirInst *test = emit(b, MIR_ACTIVE, line, name);
    test->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    p->term = MIR_BRANCH;
    p->value = test;
    p->line = line;
    p->no = block(b, p->scope);
    b->current = p->yes = block(b, p->scope);
    return p->no;
}

/** @brief Keep the same end and activity test when an owner outlives
 * its stage to lend a view to a synchronous consumer. */
static void retireLocal(Builder *b, OwnedLocal slot, int line, bool temporary) {
    MirPlace p = slot.pending ? snapshot(b, slot.pending, line) : slot.place;
    bool end = !slot.pending && (!temporary || slot.stage);
    MirBlock *skip = end && mayEnd(b, p.key) ? whenActive(b, p.key, line) : NULL;
    /* A mixed product's whole-value loan has no second release hook. */
    if (slot.type) releaseValue(b, slot.type, p, line, 0, false);
    if (end) emit(b, MIR_END, line, p.key);
    if (skip) {
        jump(b, skip, line);
        b->current = skip;
    }
}

/** @brief Seal the current block with a terminator and its value and successor edges. */
static void end(Builder *b, MirTerm term, int line, MirInst *v, MirBlock *yes, MirBlock *no) {
    MirBlock *p = b->current;
    /* Yield returns control while its locals are still observable. */
    bool finalReturn = term == MIR_RETURN && !yes && !no;
    if (finalReturn && b->fn->decl->resumes && !v) {
        v = emit(b, MIR_BOOL, line, NULL);
        v->typeId = b->fn->decl->returnType;
    }
    /* Materialize the default status before unwinding, like an explicit return 0. */
    if (finalReturn && !v && !b->instance->func->owner &&
        !strcmp(b->instance->func->name, "main")) {
        const MirType *ret = mirType(b->moduleIR, b->fn->decl->returnType);
        if (ret && ret->kind == MT_BUILTIN && !strcmp(ret->name, "i32")) {
            v = emit(b, MIR_INT, line, NULL);
            v->typeId = b->fn->decl->returnType;
        }
    }
    /* All divergent edges branch within the current scope. Scope changes
     * are explicit at the end of the predecessor, after computing a return. */
    size_t dest = yes ? yes->scope : 0;
    if (dest > p->scope) {
        MirInst *entry = emit(b, MIR_SCOPE_EVENT, line, NULL);
        entry->data.phase = MS_ENTER;
        entry->data.arenaId = dest;
    } else {
        /* A terminal single-payload constructor can forward a whole local.
         * There is no later argument which could still observe its owner. */
        MirInst *out = finalReturn ? v : NULL;
        if (out && out->opcode == MIR_VARIANT && out->inputs.len == 1)
            out = out->inputs.data[0];
        const char *returned = out && out->opcode == MIR_LOAD && out->place.kind == MP_LOCAL &&
            useOrigin(b, out)->form == MIR_FROM_LOCAL ? out->place.key : NULL;
        if (returned && out != v) useOrigin(b, out)->form = MIR_FROM_RETURN;
        for (size_t s = p->scope; s > dest; s = *(size_t *)vecAt(&b->fn->parents, s)) {
            /* A suspended procedure can hold the address of an ordinary
             * local resource until its own cleanup runs. Stop those calls
             * before releasing locals, including on nonlocal exits. */
            if (mirGroup(b->fn, s)) {
                MirInst *wait = emit(b, MIR_SCOPE_EVENT, line, NULL);
                wait->data.phase = MS_DRAIN;
                wait->data.arenaId = s;
                wait->data.cancel = mirGroup(b->fn, s) == MIR_GROUP_NURSERY ?
                    (finalReturn || b->leavingLoop) : b->cancelling;
            } else if (b->owned.len || b->temporaries.len) {
                for (size_t t = 1; t < b->moduleIR->types.len; t++) {
                    if (mirType(b->moduleIR, t)->kind != MT_COROUTINE) continue;
                    MirInst *drain = emit(b, MIR_SCOPE_EVENT, line, NULL);
                    drain->data.phase = MS_DRAIN;
                    drain->data.arenaId = s;
                    break;
                }
            }
            for (size_t n = b->owned.len; n; n--) {
                OwnedLocal *slot = vecAt(&b->owned, n - 1);
                if (slot->scope != s) continue;
                if (!slot->pending && returned && !strcmp(slot->place.key, returned)) {
                    emit(b, MIR_END, line, returned);
                    continue;
                }
                retireLocal(b, *slot, line, false);
            }
            for (size_t n = b->temporaries.len; n; n--) {
                OwnedLocal *tmp = vecAt(&b->temporaries, n - 1);
                if (tmp->scope == s) retireLocal(b, *tmp, line, true);
            }
            /* Tag dispatch may have split the cleanup into several blocks. */
            p = b->current;
            v = carry(b, v, line);
            /* An Arena transition must terminate its block. An outer cleanup
             * needs a fresh block, with the return operand evaluated only once. */
            size_t parent = *(size_t *)vecAt(&b->fn->parents, s);
            if (parent > dest && (b->owned.len || b->temporaries.len || b->fn->groups.len)) {
                MirBlock *next = block(b, parent);
                b->current = next;
                v = carry(b, v, line);
                b->current = p;
                p->term = MIR_JUMP;
                p->line = line;
                p->yes = next;
            }
            emit(b, MIR_SCOPE_EVENT, line, NULL)->data.arenaId = s;
            if (p->term == MIR_JUMP) b->current = p = p->yes;
        }
    }
    p->term = term;
    p->line = line;
    p->value = v;
    p->yes = yes;
    p->no = no;
    b->current = NULL;
}

/** @brief Transfer control to a known block without producing a value. */
static void jump(Builder *b, MirBlock *to, int line) {
    if (b->current) end(b, MIR_JUMP, line, NULL, to, NULL);
}

/** @brief Route true and false continuations while preserving short-circuit evaluation order.
 *
 * Branch lowering preserves short-circuit order without carrying a
 * temporary from one basic block into another.
 */
static void condition(Builder *b, Expr *e, MirBlock *yes, MirBlock *no, int line) {
    if (shortCircuit(e)) {
        bool both = !strcmp(e->u.bin.op, "&&");
        MirBlock *rhs = block(b, b->current->scope);
        condition(b, e->u.bin.left, both ? rhs : yes, both ? no : rhs, line);
        b->current = rhs;
        condition(b, e->u.bin.right, yes, no, line);
        return;
    }
    MirInst *v = expr(b, e);
    end(b, MIR_BRANCH, line, v, yes, no);
}

/* A continuation takes one parameter on every incoming normal path.
 * The store occurs before leaving the arm, possibly before a cleanup graph. */
typedef struct {
    MirBlock *continuation;
    MirPlace slot;
    MirTypeId typeId;
} Join;

/** @brief Allocate an uninitialized continuation parameter in the parent Arena. */
static Join beginJoin(Builder *b, MirTypeId type) {
    Join join = {.continuation = block(b, b->current->scope), .typeId = type};
    if (type) join.slot = local(arenaPrintf(b->arena, "$join%zu", join.continuation->id));
    return join;
}

/** @brief Exits already have a terminator and contribute neither an edge nor a value. */
static void joinArm(Builder *b, Join join, MirInst *value, int line) {
    if (!b->current) return;
    if (value && mirType(b->moduleIR, value->typeId) && mirType(b->moduleIR, value->typeId)->kind == MT_NEVER) {
        terminate(b, MIR_DIVERGE, line, NULL);
        return;
    }
    if (join.typeId) {
        MirInst *store = accessPlace(b, MIR_STORE, line, join.slot, join.typeId);
        store->value = value;
        store->declaration = true;
        store->data.join = join.continuation->id;
        store->isRef = mirType(b->moduleIR, join.typeId)->kind == MT_REF;
        useOrigin(b, store)->store = MIR_USE_ARM;
    }
    jump(b, join.continuation, line);
}

/** @brief Resume after all normal edges have supplied their result. */
static MirInst *resumeJoin(Builder *b, Join join, int line) {
    b->current = join.continuation;
    if (!join.typeId) return NULL;
    MirInst *receive = accessPlace(b, MIR_LOAD, line, join.slot, join.typeId);
    receive->data.join = join.continuation->id;
    return receive;
}

#include "value_domain.inc"

/** @brief Branch in the current Arena, projecting payloads only on the hit edge. */
static MirBlock *variantArm(Builder *b, MirPlace slot, MirTypeId id, const MirVariant *v, int line) {
    MirInst *subject = accessPlace(b, MIR_LOAD, line, slot, id);
    MirInst *test = variantRead(b, subject, v, SIZE_MAX, line);
    MirBlock *hit = block(b, b->current->scope);
    MirBlock *next = block(b, b->current->scope);
    end(b, MIR_BRANCH, line, test, hit, next);
    b->current = hit;
    return next;
}

/** @brief Trap with literal bytes at the projection site. Fatal exits do not unwind. */
static void projectionTrap(Builder *b, int line, const char *text) {
    MirTypeId byte = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "u8"});
    MirInst *msg = emit(b, MIR_STRING, line, NULL);
    msg->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BYTES, .name = "slice", .element = byte});
    msg->data.string = text;
    terminate(b, MIR_TRAP, line, msg);
}

/** @brief Keep the branch and its projection in the same logical Arena. */
static MirBlock *onMissing(Builder *b, MirInst *value, const MirVariant *success, int line) {
    MirInst *test;
    if (success) test = variantRead(b, value, success, SIZE_MAX, line);
    else {
        MirInst *nil = emit(b, MIR_NULL, line, NULL);
        nil->typeId = value->typeId;
        test = nativeBinary(b, line, "!=", value, nil);
        test->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    }
    MirBlock *hit = block(b, b->current->scope);
    MirBlock *miss = block(b, b->current->scope);
    end(b, MIR_BRANCH, line, test, hit, miss);
    b->current = miss;
    return hit;
}

/** @brief A fresh alternative transfers its payload. A borrowed one needs a copy protocol. */
static MirInst *deliverPayload(Builder *b, Type *t, MirInst *value, const MirVariant *v,
                               int line, bool borrowed) {
    MirInst *field = variantRead(b, value, v, 0, line);
    if (borrowed && (mirValueObligations(b->moduleIR, field->typeId).effective & MIR_VALUE_RESOURCE)) {
        size_t tag = mirVariantIndex(mirEnum(b->moduleIR, value->typeId), v->name);
        return copyPlace(b, payloadType(b->instance, t, tag, 0), snapshot(b, field, line), line, false);
    }
    return field;
}

/** @brief A result or option may change its success type while forwarding the same failure. */
static MirInst *rewrap(Builder *b, MirTypeId id, const char *name, MirInst *item, int line) {
    Vec args;
    vecInit(&args, b->arena, sizeof(MirInst *));
    if (item) *(MirInst **)vecPush(&args) = item;
    return variantValue(b, id, name, args, line);
}

/** @brief Only whole-value destinations may consume an owner. No user operation
 * may intervene between loading its value and ending its obligation. */
static MirInst *moveValue(Builder *b, Expr *e) {
    Expr *src = e->u.un.operand;
    MirInst *v = expr(b, src);
    if (src->kind != EX_IDENT) {
        if (!borrowedSource(b, v)) return v;
        return emit(b, MIR_GAP, e->line, "move-source");
    }
    if (v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL ||
        useOrigin(b, v)->form != MIR_FROM_LOCAL || matchBorrow(b, v->place.key, true))
        return emit(b, MIR_GAP, e->line, "move-source");
    if (captureCell(b, v->place.key) || b->fn->decl->yieldType ||
        mirType(b->moduleIR, v->typeId)->kind == MT_COROUTINE)
        return emit(b, MIR_GAP, e->line, "move-source");
    useOrigin(b, v)->form = MIR_FROM_MOVE;
    SourceSpan saved = b->span;
    if (e->span.end) b->span = e->span;
    MirUseOrigin *end = useOrigin(b, emit(b, MIR_END, e->line, v->place.key));
    b->span = saved;
    end->form = MIR_FROM_MOVE;
    end->checkBorrow = planMoveBorrowCheck(e);
    return v;
}

/** @brief Lower checked assertion, explicit one-layer guarantee and early propagation.
 * The exceptional edge does not run subsequent operands or the success projection. */
static MirInst *unwrapValue(Builder *b, Expr *e) {
    bool propagate = e->kind == EX_TRY;
    Expr *operand = propagate ? e->u.try_.operand : e->u.sign.operand;
    Type *t = concrete(b->instance, operand->type);
    int line = e->line;
    MirInst *value = operand->prefix == PREFIX_MOVE ? moveValue(b, operand) : exprForUse(b, operand, true);
    MirTypeId id = value->typeId;
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    bool option = isProtoType(t, "option", 1), result = isProtoType(t, "result", 2);
    bool pointer = t && t->kind == TY_REF && t->nullable;
    size_t tag = mirVariantIndex(layout, option ? "some" : "success");
    if (!pointer && ((!option && !result) || tag == SIZE_MAX || layout->variants[tag].count != 1))
        return emit(b, MIR_GAP, line, "unwrap-layout");
    const MirVariant *success = pointer ? NULL : &layout->variants[tag];
    bool borrowed = borrowedSource(b, value);
    if (propagate || e->u.sign.literal || (!b->fn->decl->unchecked && !e->u.sign.vouched)) {
        MirBlock *hit = onMissing(b, value, success, line);
        if (!propagate) {
            projectionTrap(b, line, e->u.sign.literal ? "invalid literal for the requested type" :
                                     pointer ? "the nullable reference was asserted non-null but is null" :
                                             "the variant was asserted to hold a value but is none or failure");
        } else if (!b->instance->func->owner && !strcmp(b->instance->func->name, "main")) {
            size_t miss = result ? mirVariantIndex(layout, "failure") : SIZE_MAX;
            if (miss != SIZE_MAX && layout->variants[miss].count == 1) {
                MirInst *err = variantRead(b, carry(b, value, line), &layout->variants[miss], 0, line);
                displayFailure(b, payloadType(b->instance, t, miss, 0), err, line);
            } else {
                projectionTrap(b, line, pointer ? "a step in `main` returned `null`" :
                                       option ? "a step in `main` returned `none`" : "a step in `main` failed");
            }
        } else {
            MirTypeId ret = b->fn->decl->returnType;
            MirInst *failure;
            if (pointer) {
                failure = emit(b, MIR_NULL, line, NULL);
                failure->typeId = ret;
            } else {
                MirInst *err = NULL;
                if (result) {
                    size_t miss = mirVariantIndex(layout, "failure");
                    if (miss == SIZE_MAX || layout->variants[miss].count != 1)
                        err = emit(b, MIR_GAP, line, "error-layout");
                    else err = deliverPayload(b, t, carry(b, value, line), &layout->variants[miss], line, borrowed);
                }
                failure = rewrap(b, ret, option ? "none" : "failure", err, line);
            }
            end(b, MIR_RETURN, line, failure, NULL, NULL);
        }
        b->current = hit;
    }
    if (pointer) {
        /* A refine is a load. Never change the type of the call producing the nullable value. */
        MirPlace slot = snapshot(b, value, line);
        MirInst *ref = accessPlace(b, MIR_LOAD, line, slot, lowerType(b->moduleIR, b->instance, e->type));
        ref->isRef = true;
        return ref;
    }
    return deliverPayload(b, t, carry(b, value, line), success, line, borrowed);
}

/** @brief An assertion on the left projects the original location, with a single tag check. */
static MirPlace unwrapPlace(Builder *b, Expr *e) {
    Expr *operand = e->u.sign.operand;
    Type *t = concrete(b->instance, operand->type);
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    size_t tag = mirVariantIndex(layout, isProtoType(t, "option", 1) ? "some" : "success");
    if (tag == SIZE_MAX || layout->variants[tag].count != 1) return (MirPlace){0};
    const MirVariant *v = &layout->variants[tag];
    MirPlace root = lowerPlace(b, operand);
    if (!root.kind) return (MirPlace){0};
    MirInst *addr = accessPlace(b, MIR_ADDR, e->line, root, addressType(b, t, root));
    addr->isRef = true;
    if (!b->fn->decl->unchecked && !e->u.sign.vouched) {
        MirInst *read = accessPlace(b, MIR_LOAD, e->line, (MirPlace){.kind = MP_DEREF, .base = addr}, id);
        MirBlock *hit = onMissing(b, read, v, e->line);
        projectionTrap(b, e->line, "the variant was asserted to hold a value but is none or failure");
        b->current = hit;
    }
    const char *key = v->refKeys ? v->refKeys[0] : v->name;
    return (MirPlace){MP_FIELD, {.key = key}, carry(b, addr, e->line), NULL};
}

/** @brief Continue on equality, branching to the first shared mismatch exit. */
static void equalGuard(Builder *b, MirInst *test, MirBlock *mismatch, int line) {
    MirBlock *next = block(b, b->current->scope);
    end(b, MIR_BRANCH, line, test, next, mismatch);
    b->current = next;
}

/** @brief Resolve the same passing mode as a normal method argument. */
static MirInst *equalArgument(Builder *b, MirPlace p, MirTypeId field, MirTypeId formal, int line) {
    const MirType *type = mirType(b->moduleIR, formal);
    if (type->kind == MT_REF && type->element == field)
        return placeAddress(b, p, field, line, type->writable);
    MirInst *value = accessPlace(b, MIR_LOAD, line, p, field);
    value->isRef = borrowedMember(b->moduleIR, p, field);
    return value;
}

/** @brief Structural comparison is ordinary control flow. Only the active
 * payload is readable and a failed element suppresses every later call. */
static void comparePlaces(Builder *b, Type *t, MirPlace left, MirPlace right, MirBlock *no, int line) {
    t = concrete(b->instance, t);
    MirModule *m = b->moduleIR;
    MirTypeId id = lowerType(m, b->instance, t);
    if (t->kind == TY_ANY) {
        MirInst *x = accessPlace(b, MIR_LOAD, line, left, id);
        MirInst *y = accessPlace(b, MIR_LOAD, line, right, id);
        equalGuard(b, anyOperation(b, ANY_EQUAL, x, y, NULL, line), no, line);
        return;
    }
    if (t->kind == TY_ARRAY) {
        MirInst *x = placeAddress(b, left, id, line, false);
        MirInst *y = placeAddress(b, right, id, line, false);
        ElementLoop loop = beginElements(b, 0, t->asize, false, line);
        MirPlace a = {MP_INDEX, {.key = NULL}, x, loop.index};
        MirPlace c = {MP_INDEX, {.key = NULL}, y, loop.index};
        comparePlaces(b, t->inner, a, c, no, line);
        endElements(b, loop);
        return;
    }
    if (t->kind == TY_ENUM && !cmpIsNative(t)) {
        const MirEnum *layout = mirEnum(m, id);
        if (!layout) {
            emit(b, MIR_GAP, line, "equality-layout");
            return;
        }
        left = snapshot(b, accessPlace(b, MIR_LOAD, line, left, id), line);
        right = snapshot(b, accessPlace(b, MIR_LOAD, line, right, id), line);
        MirBlock *done = block(b, b->current->scope);
        MirBlock *next = b->current;
        for (size_t j = 0; j < layout->count; j++) {
            b->current = next;
            const MirVariant *v = &layout->variants[j];
            if (j + 1 < layout->count) next = variantArm(b, left, id, v, line);
            MirInst *other = accessPlace(b, MIR_LOAD, line, right, id);
            equalGuard(b, variantRead(b, other, v, SIZE_MAX, line), no, line);
            for (size_t k = 0; k < v->count; k++) {
                MirInst *x = accessPlace(b, MIR_LOAD, line, left, id);
                MirInst *y = accessPlace(b, MIR_LOAD, line, right, id);
                MirPlace a = snapshot(b, variantRead(b, x, v, k, line), line);
                MirPlace c = snapshot(b, variantRead(b, y, v, k, line), line);
                comparePlaces(b, payloadType(b->instance, t, j, k), a, c, no, line);
            }
            jump(b, done, line);
        }
        b->current = done;
        return;
    }
    MirInst *test;
    if (cmpIsNative(t)) {
        MirInst *x = accessPlace(b, MIR_LOAD, line, left, id);
        MirInst *y = accessPlace(b, MIR_LOAD, line, right, id);
        test = nativeBinary(b, line, "==", x, y);
        test->typeId = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    } else {
        FuncDef *op = findOp(b->instance->tt, ttBase(t), "==", t, NULL);
        const MirDecl *d = op ? resolveDecl(b, op, t->kind == TY_GENERIC ? t : NULL) : NULL;
        if (!d || d->parameterTypes.len != 2) {
            emit(b, MIR_GAP, line, "equality-method");
            return;
        }
        const MirTypeId *types = (const MirTypeId *)d->parameterTypes.data;
        MirInst *x = equalArgument(b, left, id, types[0], line);
        MirInst *y = equalArgument(b, right, id, types[1], line);
        test = protocolCall(b, d, line, x, y);
    }
    equalGuard(b, test, no, line);
}

/** @brief Evaluate the operands exactly once, then join the two boolean outcomes. */
static MirInst *derivedEquality(Builder *b, Expr *e, Type *type) {
    int line = e->line;
    size_t mark = b->owned.len;
    MirInst *x = expr(b, e->u.bin.left);
    pendingOperand(b, e->u.bin.left, x);
    MirInst *y = expr(b, e->u.bin.right);
    b->owned.len = mark;
    x = carry(b, x, line);
    MirPlace left = snapshot(b, x, line);
    MirPlace right = snapshot(b, y, line);
    MirBlock *no = block(b, b->current->scope);
    Join join = beginJoin(b, lowerType(b->moduleIR, b->instance, e->type));
    comparePlaces(b, type, left, right, no, line);
    for (int match = 1; match >= 0; match--) {
        if (!match) b->current = no;
        MirInst *v = emit(b, MIR_BOOL, line, NULL);
        v->typeId = join.typeId;
        v->data.boolean = match != (e->u.bin.op[0] == '!');
        joinArm(b, join, v, line);
    }
    MirInst *answer = resumeJoin(b, join, line);
    finishArgument(b, e->u.bin.right, y, true);
    finishArgument(b, e->u.bin.left, x, true);
    return carry(b, answer, line);
}

/** @brief Copy each selected payload exactly once and rebuild its original variant. */
static MirInst *copyEnum(Builder *b, Type *t, MirPlace p, MirTypeId id, int line, bool clone) {
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    MirPlace slot = snapshot(b, accessPlace(b, MIR_LOAD, line, p, id), line);
    Join join = beginJoin(b, id);
    MirBlock *next = b->current;
    for (size_t j = 0; j < layout->count; j++) {
        b->current = next;
        const MirVariant *v = &layout->variants[j];
        if (j + 1 < layout->count) next = variantArm(b, slot, id, v, line);
        MirInst *subject = accessPlace(b, MIR_LOAD, line, slot, id);
        Vec args;
        vecInit(&args, b->arena, sizeof(MirInst *));
        for (size_t k = 0; k < v->count; k++) {
            MirInst *item = variantRead(b, carry(b, subject, line), v, k, line);
            if (mirValueObligations(b->moduleIR, item->typeId).effective & MIR_VALUE_RESOURCE)
                item = copyPlace(b, payloadType(b->instance, t, j, k), snapshot(b, item, line), line, clone);
            *(MirInst **)vecPush(&args) = item;
        }
        joinArm(b, join, variantValue(b, id, v->name, args, line), line);
    }
    return resumeJoin(b, join, line);
}

/** @brief Drain the active variant in reverse order. Queue deferred members in
 * forward order so that the Arena's LIFO drain preserves the same order. */
static void releaseEnum(Builder *b, Type *t, MirPlace slot, MirTypeId id, int line, MirRegionId scope, bool enqueue) {
    if (slot.kind != MP_LOCAL)
        slot = snapshot(b, accessPlace(b, MIR_LOAD, line, slot, id), line);
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    MirBlock *done = block(b, b->current->scope);
    for (size_t j = 0; j < layout->count; j++) {
        const MirVariant *v = &layout->variants[j];
        bool managed = false;
        for (size_t k = 0; k < v->count; k++)
            if (mirValueObligations(b->moduleIR, v->payloadTypes[k]).effective & MIR_VALUE_RELEASE)
                managed = true;
        if (!managed) continue;
        MirBlock *next = variantArm(b, slot, id, v, line);
        MirInst *subject = accessPlace(b, MIR_LOAD, line, slot, id);
        MirPlace *items = arenaAllocZero(b->arena, v->count * sizeof *items);
        for (size_t k = 0; k < v->count; k++) {
            unsigned flags = mirValueObligations(b->moduleIR, v->payloadTypes[k]).effective;
            if (flags & (enqueue ? MIR_VALUE_DEFER : MIR_VALUE_RELEASE))
                items[k] = snapshot(b, variantRead(b, subject, v, k, line), line);
        }
        for (size_t n = 0; n < v->count; n++) {
            size_t k = enqueue ? n : v->count - 1 - n;
            if (items[k].kind)
                releaseValue(b, payloadType(b->instance, t, j, k), items[k], line, scope, enqueue);
        }
        jump(b, done, line);
        b->current = next;
    }
    jump(b, done, line);
    b->current = done;
}

/** @brief Materialize one boolean for the whole short-circuit tree. */
static MirInst *logicalValue(Builder *b, Expr *e) {
    MirBlock *yes = block(b, b->current->scope);
    MirBlock *no = block(b, b->current->scope);
    Join join = beginJoin(b, lowerType(b->moduleIR, b->instance, e->type));
    condition(b, e, yes, no, e->line);
    b->current = no;
    MirInst *zero = emit(b, MIR_BOOL, e->line, NULL);
    zero->typeId = join.typeId;
    joinArm(b, join, zero, e->line);
    b->current = yes;
    MirInst *one = emit(b, MIR_BOOL, e->line, NULL);
    one->typeId = join.typeId;
    one->data.boolean = true;
    joinArm(b, join, one, e->line);
    return resumeJoin(b, join, e->line);
}

/** @brief A fresh success hands its only payload to the result. A borrowed
 * success needs independent construction. Only the missing edge evaluates the fallback. */
static MirInst *variantFallback(Builder *b, Expr *e, Type *t, MirInst *value, const MirVariant *success) {
    int line = e->line;
    MirTypeId id = value->typeId, result = success->payloadTypes[0];
    MirPlace slot = snapshot(b, value, line);
    Join join = beginJoin(b, result);
    MirBlock *missing = variantArm(b, slot, id, success, line);
    MirInst *owner = accessPlace(b, MIR_LOAD, line, slot, id);
    MirInst *item = deliverPayload(b, t, owner, success, line, borrowedSource(b, value));
    joinArm(b, join, item, line);
    b->current = missing;
    if (!borrowedSource(b, value)) releaseValue(b, t, slot, line, 0, false);
    Expr *fallback = e->u.coalesce.fallback;
    joinArm(b, join, fallback->prefix == PREFIX_MOVE ? moveValue(b, fallback) : ownedExpr(b, fallback, false), line);
    return resumeJoin(b, join, line);
}

/** @brief A present payload or non-null reference bypasses the fallback completely. */
static MirInst *coalesceValue(Builder *b, Expr *e) {
    Expr *subject = e->u.coalesce.main;
    Type *t = concrete(b->instance, subject->type);
    const MirVariant *success = NULL;
    if (t && t->kind == TY_ENUM) {
        MirTypeId id = lowerType(b->moduleIR, b->instance, t);
        const MirEnum *layout = mirEnum(b->moduleIR, id);
        const char *key = isProtoType(t, "option", 1) ? "some" :
                          isProtoType(t, "result", 2) ? "success" : NULL;
        size_t tag = mirVariantIndex(layout, key);
        if (tag == SIZE_MAX || layout->variants[tag].count != 1)
            return emit(b, MIR_GAP, e->line, "coalesce");
        success = &layout->variants[tag];
    } else if (!t || t->kind != TY_REF || !t->nullable)
        return emit(b, MIR_GAP, e->line, "coalesce");

    MirInst *value = subject->prefix == PREFIX_MOVE ? moveValue(b, subject) : expr(b, subject);
    if (success) return variantFallback(b, e, t, value, success);
    Join join = beginJoin(b, lowerType(b->moduleIR, b->instance, e->type));
    MirBlock *hit = onMissing(b, value, NULL, e->line);
    joinArm(b, join, expr(b, e->u.coalesce.fallback), e->line);
    b->current = hit;
    MirInst *arg = carry(b, value, e->line);
    arg->typeId = join.typeId;
    joinArm(b, join, arg, e->line);
    return resumeJoin(b, join, e->line);
}

/**
 * @brief Emit an empty representation, constructing only the first variant's payload.
 *
 * A source type gives access to user constructors. Synthetic coroutine
 * placeholders have no source type, so only proven raw defaults apply.
 */
static MirInst *materializeEmpty(Builder *b, Type *t, MirTypeId id, MirCode op, int line) {
    if (!t && (op == MIR_CALL || op == MIR_AGGREGATE)) {
        if (!mirZeroRecord(b->moduleIR, id) && !mirZeroArray(b->moduleIR, id)) return NULL;
        op = MIR_AGGREGATE;
    }
    if (op == MIR_GAP || op == MIR_CALL) return NULL;
    if (op == MIR_VARIANT) {
        const MirVariant *first = &mirEnum(b->moduleIR, id)->variants[0];
        Vec args;
        vecInit(&args, b->arena, sizeof(MirInst *));
        for (size_t j = 0; j < first->count; j++) {
            MirTypeId field = first->payloadTypes[j];
            MirInst *v = t && t->edef ? zeroValue(b, payloadType(b->instance, t, 0, j), line) :
                materializeEmpty(b, NULL, field, mirClassifyValue(b->moduleIR, field).emptyOp, line);
            if (!v) return NULL;
            *(MirInst **)vecPush(&args) = v;
        }
        return variantValue(b, id, first->name, args, line);
    }
    MirInst *v = emit(b, op, line, NULL);
    v->typeId = id;
    v->isRef = op == MIR_NULL;
    return v;
}

/** @brief Materialize a typed default. Trivial aggregates keep one zero initializer. */
static MirInst *zeroValue(Builder *b, Type *source, int line) {
    Type *t = concrete(b->instance, source);
    if (t && t->sdef && t->sdef->emptyMethod)
        return hookCall(b, t, t->sdef->emptyMethod, line, NULL, NULL);
    MirTypeId id = lowerType(b->moduleIR, b->instance, source);
    MirValueCapabilities caps = mirClassifyValue(b->moduleIR, id);
    if (caps.emptyOp != MIR_VARIANT && (caps.obligations.effective & MIR_VALUE_EMPTY)) {
        if (!t || caps.empty != MIR_PROTOCOL_DERIVED) return NULL;
        if (t->kind == TY_ARRAY) {
            if (loopElements(t)) return fillArray(b, t, id, NULL, NULL, false, line);
            Vec args;
            vecInit(&args, b->arena, sizeof(MirInst *));
            for (int64_t n = 0; n < t->asize; n++) {
                MirInst *v = zeroValue(b, t->inner, line);
                if (!v) return NULL;
                *(MirInst **)vecPush(&args) = v;
            }
            carryInputs(b, &args, line);
            MirInst *array = emit(b, MIR_AGGREGATE, line, NULL);
            array->typeId = id;
            array->inputs = mirFreezeInputs(args);
            return array;
        }
        MirInst *out = emit(b, MIR_AGGREGATE, line, NULL);
        out->typeId = id;
        return initializeMembers(b, out, NULL, t, id, line);
    }
    return materializeEmpty(b, t, id, caps.emptyOp, line);
}

/** @brief Limit mutation to stable bindings and fixed projections. */
static Expr *transferRoot(Builder *b, Expr *e) {
    while (e->kind == EX_FIELD || e->kind == EX_INDEX) {
        Expr *obj = e->kind == EX_FIELD ? e->u.field.obj : e->u.index.obj;
        Type *t = concrete(b->instance, obj->type);
        if (!t || t->kind == TY_REF || (e->kind == EX_INDEX && t->kind != TY_ARRAY)) return NULL;
        e = obj;
    }
    return e->kind == EX_IDENT ? e : NULL;
}

/** @brief Freeze a checked subscript once before any read or write. */
static MirPlace freezeTransfer(Builder *b, Expr *e, MirPlace p) {
    if (p.kind != MP_INDEX) return p;
    MirInst *addr = accessPlace(b, MIR_ADDR, e->line, p, addressType(b, e->type, p));
    addr->isRef = true;
    return (MirPlace){.kind = MP_DEREF, .base = addr};
}

/** @brief Exchange disjoint positions, honoring member implementations recursively. */
static void swapPlaces(Builder *b, Type *t, MirPlace left, MirPlace right, int line) {
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    MirValueCapabilities caps = mirClassifyValue(b->moduleIR, id);
    if (caps.swap == MIR_PROTOCOL_TRIVIAL) {
        MirInst *x = accessPlace(b, MIR_LOAD, line, left, id);
        MirInst *y = accessPlace(b, MIR_LOAD, line, right, id);
        accessPlace(b, MIR_STORE, line, left, id)->value = y;
        accessPlace(b, MIR_STORE, line, right, id)->value = x;
        return;
    }
    MirInst *a = placeAddress(b, left, id, line, true);
    MirInst *z = placeAddress(b, right, id, line, true);
    useOrigin(b, a)->swapPosition = useOrigin(b, z)->swapPosition = true;
    if (caps.swap == MIR_PROTOCOL_DECLARED) {
        hookCall(b, t, t->sdef->swapMethod, line, a, z);
    } else if (caps.swap != MIR_PROTOCOL_DERIVED || mirShape(b->moduleIR, id) != MIR_PLAIN) {
        emit(b, MIR_GAP, line, "swap-member-layout");
    } else if (t->kind == TY_ARRAY && t->asize > 0) {
        if (loopElements(t)) {
            ElementLoop loop = beginElements(b, 0, t->asize, false, line);
            swapPlaces(b, t->inner, (MirPlace){MP_INDEX, {.key = NULL}, a, loop.index},
                       (MirPlace){MP_INDEX, {.key = NULL}, z, loop.index}, line);
            endElements(b, loop);
            return;
        }
        for (int64_t n = 0; n < t->asize; n++) {
            MirInst *index = emit(b, MIR_INT, line, NULL);
            index->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            index->data.integer = n;
            swapPlaces(b, t->inner, (MirPlace){MP_INDEX, {.key = NULL}, a, index},
                       (MirPlace){MP_INDEX, {.key = NULL}, z, index}, line);
        }
    } else if (t->sdef) {
        for (size_t n = 0; n < t->sdef->fields.len; n++) {
            FieldDef *field = *(FieldDef **)vecAt(&t->sdef->fields, n);
            swapPlaces(b, memberType(b, t, field), (MirPlace){MP_FIELD, {.key = field->name}, a, NULL},
                       (MirPlace){MP_FIELD, {.key = field->name}, z, NULL}, line);
        }
    } else emit(b, MIR_GAP, line, "swap-member-layout");
}

static MirInst *takePlace(Builder *b, Expr *e, MirPlace p, MirTypeId id, MirValueCapabilities caps);

/** @brief Snapshot before resetting the source with its typed empty value. */
static MirInst *explicitTransfer(Builder *b, Expr *e) {
    if (e->prefix == PREFIX_MOVE) return emit(b, MIR_GAP, e->line, "move-position");
    Expr *src = e->u.un.operand;
    bool clone = e->prefix == PREFIX_CLONE;
    MirTypeId id = lowerType(b->moduleIR, b->instance, src->type);
    MirValueCapabilities caps = mirClassifyValue(b->moduleIR, id);
    bool reset = e->prefix == PREFIX_TAKE || e->prefix == PREFIX_SWAP_INIT;
    if ((!clone && !reset) || !transferRoot(b, src))
        return emit(b, MIR_GAP, e->line, "unsupported-explicit-transfer");
    if (reset && matchBorrow(b, binding(transferRoot(b, src)), true))
        return emit(b, MIR_GAP, e->line, "active-payload-borrow");
    if (reset && caps.localSwapOnly && src->kind != EX_IDENT)
        return emit(b, MIR_GAP, e->line, "take-local-required");
    if (reset && caps.take != MIR_PROTOCOL_DERIVED && caps.take != MIR_PROTOCOL_DECLARED)
        return emit(b, MIR_GAP, e->line, "take-capability");
    MirPlace p = freezeTransfer(b, src, lowerPlace(b, src));
    if (!p.kind) return emit(b, MIR_GAP, e->line, "transfer-place");
    Type *t = concrete(b->instance, src->type);
    if (clone) return copyPlace(b, t, p, e->line, true);
    return takePlace(b, e, p, id, caps);
}

/** @brief Consume a frozen place; the caller has already checked overlap. */
static MirInst *takePlace(Builder *b, Expr *e, MirPlace p, MirTypeId id, MirValueCapabilities caps) {
    Type *t = concrete(b->instance, e->u.un.operand->type);
    if (caps.take == MIR_PROTOCOL_DECLARED) {
        MirInst *addr = placeAddress(b, p, id, e->line, true);
        MirInst *result = hookCall(b, t, t->sdef->takeMethod, e->line, addr, NULL);
        useOrigin(b, result)->form = MIR_FROM_TAKE;
        return result;
    }
    if (requiresValue(b, t, e, DERIVE_ZERO)) return emit(b, MIR_GAP, e->line, "take-requires-authorized-default");
    MirInst *empty = zeroValue(b, t, e->line);
    if (!empty) return emit(b, MIR_GAP, e->line, "transfer-empty");
    MirInst *v;
    if (caps.swap == MIR_PROTOCOL_DECLARED || caps.swap == MIR_PROTOCOL_DERIVED) {
        MirPlace tmp = snapshot(b, empty, e->line);
        swapPlaces(b, t, p, tmp, e->line);
        v = accessPlace(b, MIR_LOAD, e->line, tmp, id);
    } else {
        v = accessPlace(b, MIR_LOAD, e->line, p, id);
        accessPlace(b, MIR_STORE, e->line, p, id)->value = empty;
    }
    useOrigin(b, v)->form = MIR_FROM_TAKE;
    return v;
}

/** @brief Exchange two snapshots with no reset, construction or cleanup. */
static void exchange(Builder *b, Expr *dst, MirPlace left, Expr *src, MirTypeId id, int line) {
    MirValueCapabilities caps = mirClassifyValue(b->moduleIR, id);
    if (caps.swap != MIR_PROTOCOL_TRIVIAL && caps.swap != MIR_PROTOCOL_DECLARED && caps.swap != MIR_PROTOCOL_DERIVED) {
        emit(b, MIR_GAP, line, "swap-capability");
        return;
    }
    if (!transferRoot(b, dst) || !transferRoot(b, src) ||
        id != lowerType(b->moduleIR, b->instance, src->type) ||
        (caps.localSwapOnly && (dst->kind != EX_IDENT || src->kind != EX_IDENT || left.kind != MP_LOCAL))) {
        emit(b, MIR_GAP, line, "swap-requires-stable-same-type");
        return;
    }
    if (matchBorrow(b, binding(transferRoot(b, dst)), true) ||
        matchBorrow(b, binding(transferRoot(b, src)), true)) {
        emit(b, MIR_GAP, line, "active-payload-borrow");
        return;
    }
    left = freezeTransfer(b, dst, left);
    MirPlace right = freezeTransfer(b, src, lowerPlace(b, src));
    if (!right.kind || (caps.localSwapOnly && right.kind != MP_LOCAL)) {
        emit(b, MIR_GAP, line, "swap-place");
        return;
    }
    left.base = carry(b, left.base, line);
    if (caps.swap != MIR_PROTOCOL_TRIVIAL) {
        Type *t = concrete(b->instance, dst->type);
        if (left.kind != MP_LOCAL || right.kind != MP_LOCAL) {
            emit(b, MIR_GAP, line, "custom-swap-alias");
            return;
        }
        if (!strcmp(left.key, right.key)) return;
        swapPlaces(b, t, left, right, line);
        return;
    }
    MirInst *oldLeft = accessPlace(b, MIR_LOAD, line, left, id);
    MirInst *oldRight = accessPlace(b, MIR_LOAD, line, right, id);
    useOrigin(b, oldLeft)->form = useOrigin(b, oldRight)->form = MIR_FROM_SWAP;
    MirInst *writeLeft = accessPlace(b, MIR_STORE, line, left, id);
    writeLeft->value = oldRight;
    useOrigin(b, writeLeft)->store = MIR_USE_UPDATE;
    MirInst *writeRight = accessPlace(b, MIR_STORE, line, right, id);
    writeRight->value = oldLeft;
    useOrigin(b, writeRight)->store = MIR_USE_UPDATE;
}

/** @brief Reuse the address already checked for the write. This applies to
 * both a mutating hook and the ordinary binary operation followed by a store. */
static MirInst *compoundValue(Builder *b, Stmt *s, MirPlace p, MirTypeId id, FuncDef *op) {
    Expr *bin = s->u.assign.opExpr;
    const MirDecl *d = resolveDecl(b, op, callOwner(b, bin, op));
    if (!d || d->parameterTypes.len != 2) return emit(b, MIR_GAP, s->line, "operator-signature");
    MirTypeId self = *(const MirTypeId *)d->parameterTypes.data;
    bool ref = mirType(b->moduleIR, self)->kind == MT_REF;
    MirInst *left = accessPlace(b, ref ? MIR_ADDR : MIR_LOAD, s->line, p, ref ? self : id);
    left->isRef = ref || borrowedMember(b->moduleIR, p, id);
    size_t start = b->temporaries.len;
    MirInst *right = lowerArgument(b, s->u.assign.value, d, 1);
    left = carry(b, left, s->line);
    MirInst *value = emit(b, MIR_CALL, s->line, d->name);
    value->typeId = d->returnType;
    mirAppendInput(b->arena, &value->inputs, left);
    mirAppendInput(b->arena, &value->inputs, right);
    recordCall(b, value, bin, d, MIR_IO_NONE);
    finishArgument(b, s->u.assign.value, right, true);
    finishReceivers(b, start, s->line);
    return carry(b, value, s->line);
}

/** @brief Resolve a deferred compound expression on the actual receiver. */
static FuncDef *compoundMethod(Builder *b, Stmt *s) {
    Expr *bin = s->u.assign.opExpr;
    if (!bin || planCallee(bin) || !planNeedOp(bin)) return bin ? planCallee(bin) : NULL;
    Type *left = concrete(b->instance, s->u.assign.target->type);
    Type *right = concrete(b->instance, s->u.assign.value->type);
    return findOp(b->instance->tt, ttBase(left), bin->u.bin.op, ttBase(right), NULL);
}

static void stmt(Builder *b, Stmt *s);

/** @brief Preserve a sole open tail, and allocate a join only for two or more. */
static void joinStatements(Builder *b, MirBlock **tails, size_t count, int line) {
    MirBlock *first = NULL;
    Join join = {0};
    for (size_t j = 0; j < count; j++) {
        if (!tails[j]) continue;
        if (!first) {
            first = tails[j];
            continue;
        }
        if (!join.continuation) {
            b->current = first;
            join = beginJoin(b, 0);
            joinArm(b, join, NULL, line);
        }
        b->current = tails[j];
        joinArm(b, join, NULL, line);
    }
    b->current = join.continuation ? join.continuation : first;
}

/** @brief Enter a lexical block, including the implicit block of a value arm. */
static void enterBlock(Builder *b, int line) {
    size_t inner = b->fn->parents.len;
    *(size_t *)vecPush(&b->fn->parents) = b->current->scope;
    MirBlock *entry = block(b, inner);
    jump(b, entry, line);
    b->current = entry;
}

/** @brief Void branches can meet without a parameter. Diverging branches never meet. */
static Join valueJoin(Builder *b, Type *type) {
    Type *t = concrete(b->instance, type);
    if (t && t->kind == TY_NEVER) return (Join){0};
    return beginJoin(b, t && t->kind != TY_VOID ? lowerType(b->moduleIR, b->instance, t) : 0);
}

typedef struct {
    AstVisit visit;
    const char *key;
    bool *slotsUsed, whole, projected;
    size_t arity;
} WholeUse;

/** @brief Record exactly which lexical input is read. A projection's
 * synthetic base is not a separate use of the whole product. */
static bool scanProduct(void *ctx, Expr *e) {
    WholeUse *scan = ctx;
    if (e->pipeUse && e->kind == EX_IDENT && !strcmp(binding(e), scan->key)) scan->whole = true;
    if (e->pipeUse && e->kind == EX_FIELD && e->tupleProjection && e->pipeSlot && e->pipeSlot <= scan->arity &&
        !strcmp(binding(e->u.field.obj), scan->key)) {
        scan->slotsUsed[e->pipeSlot - 1] = true;
        scan->projected = true;
        return true;
    }
    return astWalkExprChildren(e, &scan->visit);
}

/** @brief Save a completed input, registering cleanup before any subsequent
 * operand may exit. Values carried between blocks use the existing MIR moves. */
static MirPlace stageLocal(Builder *b, Type *t, MirInst *v, int line, const char *key) {
    MirPlace p = local(key);
    MirInst *store = accessPlace(b, MIR_STORE, line, p, v->typeId);
    store->declaration = true;
    store->value = v;
    store->isRef = t->kind == TY_REF;
    useOrigin(b, store)->store = MIR_USE_INIT;
    if (mirValueObligations(b->moduleIR, v->typeId).effective & MIR_VALUE_RELEASE)
        *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){p, t, b->current->scope, NULL, true};
    return p;
}

/** @brief A non-consuming operand may borrow a resource which already has
 * storage. Owned results and explicit transfers retain their own cleanup. */
static bool inputPlace(Expr *init) {
    return !init->fromMethod && !consumeRepresentation(init) &&
        (init->kind == EX_IDENT || init->kind == EX_FIELD || init->kind == EX_INDEX || init->kind == EX_DEREF);
}

/** @brief Evaluate a projected place once, before later operands can run. */
static bool borrowInput(Builder *b, StageInput *s, Expr *init, MirTypeId id) {
    s->external = true;
    s->place = lowerPlace(b, init);
    if (!s->place.kind) return false;
    if (s->place.kind != MP_LOCAL && s->place.kind != MP_GLOBAL) {
        MirInst *addr = placeAddress(b, s->place, id, init->line, false);
        s->place = (MirPlace){.kind = MP_DEREF, .base = addr};
    }
    return true;
}

/** @brief Bind a stable loan or acquire the input before checking any successor. */
static bool openInput(Builder *b, StageInput *s, Stmt *input, Expr *tail) {
    Expr *init = input->u.var.init;
    Type *t = concrete(b->instance, input->type);
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    bool resource = mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RESOURCE;
    s->key = planCName(input) ? planCName(input) : input->u.var.name;
    s->outer = b->inputs;
    s->remaining = input->unpackArity;
    s->mark = b->owned.len;
    MirPlace previous;
    StageInput *prior = stageSource(b, init, &previous);
    bool forward = prior && !prior->external && resource && (init->pipeUse || init->tupleProjection);
    if (forward && !input->unpackArity && !ttIsTuple(t)) {
        /* The left side of a nested stage names a still-live slot. Reuse
         * its identity. Only an owning use, never a read, ends that slot. */
        s->alias = true;
        s->forwarded = prior->forwarded ? prior->forwarded : prior;
        s->place = previous;
    } else if (resource && !forward && inputPlace(init)) {
        if (!borrowInput(b,s,init,id)) return false;
    } else {
        MirInst *v = init->prefix == PREFIX_MOVE ? moveValue(b, init) :
                     forward ? ownedExpr(b, init, false) : exprForUse(b, init, true);
        if (!v || !b->current) return false;
        WholeUse scan = {.visit.expr = scanProduct, .key = s->key};
        scan.visit.ctx = &scan;
        if (resource && ttIsTuple(t)) {
            scan.arity = t->targs.len;
            scan.slotsUsed = arenaAllocZero(b->arena, scan.arity * sizeof *scan.slotsUsed);
            if (tail) scanProduct(&scan, tail);
        }
        if (resource && borrowedSource(b, v)) {
            if (v->opcode != MIR_LOAD) return false;
            s->external = true;
            s->place = v->place;
        } else if (resource && ttIsTuple(t) && (!scan.whole || scan.projected)) {
            s->layout = mirRecord(b->moduleIR, id);
            if (!s->layout || s->layout->count != t->targs.len) return false;
            s->parts = arenaAllocZero(b->arena, t->targs.len * sizeof *s->parts);
            if (scan.whole) {
                /* Preserve a stable address for whole reads. Only the
                 * independent components below are release owners. */
                s->place = local(s->key);
                MirInst *store = accessPlace(b, MIR_STORE, input->line, s->place, id);
                store->declaration = true;
                store->value = v;
                useOrigin(b, store)->store = MIR_USE_INIT;
                *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){s->place, NULL, b->current->scope, NULL, true};
            } else s->referenced = scan.slotsUsed;
            for (size_t k = 0; k < t->targs.len; ++k) {
                Type *part = *(Type **)vecAt(&t->targs, k);
                const char *field = s->layout->fields[k].name;
                MirPlace projection = {MP_FIELD, {.key = field}, v, NULL};
                MirInst *item = accessPlace(b, MIR_LOAD, init->line, projection, s->layout->fields[k].type);
                useOrigin(b, item)->form = MIR_FROM_RESULT;
                /* Compress the use mask to the subset with a release hook. */
                if (s->referenced) s->referenced[b->owned.len - s->mark] = scan.slotsUsed[k];
                s->parts[k] = stageLocal(b, part, item, input->line,
                                         arenaPrintf(b->arena, "%s%s", s->key, field));
            }
        } else s->place = stageLocal(b, t, v, input->line, s->key);
    }
    if (resource && !s->external && !s->alias) {
        if (s->place.kind)
            *(MirBindingOrigin *)vecPush(&b->origins->bindings) =
                (MirBindingOrigin){b->fn->id, s->place.key, "pipeline input `$`"};
        if (s->parts) for (size_t k = 0; k < t->targs.len; ++k)
            *(MirBindingOrigin *)vecPush(&b->origins->bindings) =
                (MirBindingOrigin){b->fn->id, s->parts[k].key, arenaPrintf(b->arena, "component `$%zu`", k + 1)};
    }
    s->end = b->owned.len;
    b->inputs = s;
    return true;
}

/** @brief Retire the still active components in reverse construction order.
 * An escaping edge already runs end() over this same ownership stack. */
static MirInst *closeInput(Builder *b, StageInput *s, MirInst *v, Expr *tail, int line) {
    b->inputs = s->outer;
    const MirType *out = v ? mirType(b->moduleIR, v->typeId) : NULL;
    const MirRecord *record = v ? mirRecord(b->moduleIR, v->typeId) : NULL;
    /* A lexical block stores its result in a join, even when the tail is
     * a literal with static storage and cannot borrow any stage owner. */
    while (tail && tail->kind == EX_BLOCK) tail = tail->u.block_.tail;
    bool lends = out && (!tail || tail->kind != EX_STR) && v->opcode != MIR_STRING && !(record && record->ownsStorage) &&
        (mirIsView(out) || out->kind == MT_REF || mirBorrowedAggregate(b->moduleIR, v->typeId));
    for (size_t n = s->end; b->current && n > s->mark; --n)
        if (!lends || (s->referenced && !s->referenced[n - 1 - s->mark]))
            retireLocal(b, *(OwnedLocal *)vecAt(&b->owned, n - 1), line, false);
    /* Preserve construction order when extending a loan. Both normal use
     * and early exits unwind this list in reverse, testing only owners that
     * a reachable path may have transferred. */
    if (b->current && lends) {
        for (size_t n = s->mark; n < s->end; ++n)
            if (!s->referenced || s->referenced[n - s->mark])
                *(OwnedLocal *)vecPush(&b->temporaries) = *(OwnedLocal *)vecAt(&b->owned, n);
    }
    if (s->end < b->owned.len && s->end != s->mark)
        memmove(vecAt(&b->owned, s->mark), vecAt(&b->owned, s->end),
                (b->owned.len - s->end) * sizeof(OwnedLocal));
    b->owned.len -= s->end - s->mark;
    return b->current && v ? carry(b, v, line) : NULL;
}

/** @brief Lower one expression stage without introducing an Arena or call. */
static MirInst *pipeline(Builder *b, Expr *e) {
    Stmt *input = *(Stmt **)vecAt(&e->u.block_.body->u.block.stmts, 0);
    Expr *tail = e->u.block_.tail;
    StageInput *frame = arenaAllocZero(b->arena, sizeof *frame);
    if (!openInput(b, frame, input, tail))
        return b->current ? emit(b, MIR_GAP, e->line, "pipeline-input") : NULL;
    MirTypeId id = lowerType(b->moduleIR, b->instance, tail->type);
    bool resource = mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RESOURCE;
    MirPlace p;
    StageInput *direct = stageSource(b, tail, &p);
    bool deliver = resource && (b->ownStage == e || (direct == frame && !frame->external && !frame->alias));
    MirInst *result = deliver ? ownedExpr(b, tail, false) : exprForUse(b, tail, true);
    return closeInput(b, frame, result, tail, e->line);
}

/** @brief A block is a logical Arena. Store its result before unwinding the scope,
 * so that the normal continuation observes only the fully evaluated value. */
static MirInst *branchValue(Builder *b, Expr *e) {
    /* A stage is a lexical binding in the current expression. There is no
     * runtime block, branch, Arena or extra call. Fix the input before any
     * explicit argument (including reordered labelled arguments) is evaluated. */
    if (e->pipeStage) return pipeline(b, e);
    Join join = valueJoin(b, e->type);
    if (e->kind == EX_IF) {
        MirBlock *yes = block(b, b->current->scope);
        MirBlock *no = block(b, b->current->scope);
        condition(b, e->u.if_.cond, yes, no, e->line);
        b->current = yes;
        joinArm(b, join, ownedExpr(b, e->u.if_.thenValue, false), e->u.if_.thenValue->line);
        b->current = no;
        joinArm(b, join, ownedExpr(b, e->u.if_.elseValue, false), e->u.if_.elseValue->line);
    } else {
        size_t mark = b->owned.len;
        StageInput *inputs = b->inputs;
        enterBlock(b, e->line);
        Vec *statements = &e->u.block_.body->u.block.stmts;
        for (size_t j = 0; b->current && j < statements->len; j++)
            stmt(b, *(Stmt **)vecAt(statements, j));
        if (b->current) {
            Expr *tail = e->u.block_.tail;
            MirInst *v = tail ? ownedExpr(b, tail, false) : NULL;
            joinArm(b, join, v, tail ? tail->line : e->line);
        }
        b->inputs = inputs;
        b->owned.len = mark;
    }
    return resumeJoin(b, join, e->line);
}

#include "match_dispatch.inc"

/** @brief Share subject evaluation and dispatch. NULL result selects statement arms. */
static MirInst *lowerMatch(Builder *b, Expr *subjectExpr, Vec *arms, Type *result, int line) {
    MirTypeId id = lowerType(b->moduleIR, b->instance, subjectExpr->type);
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    const MatchDomain *domain = planMatchDomain(subjectExpr);
    const MirType *key = mirType(b->moduleIR, id);
    const char *keyName = key ? (key->nominal ? key->nominal : key->name) : NULL;
    while (domain && (!keyName || strcmp(domain->keyType, keyName))) domain = domain->next;
    if ((!layout && !domain) || !arms->len) return emit(b, MIR_GAP, line, "match");
    bool consume = subjectExpr->prefix == PREFIX_MOVE;
    MirInst *value = consume ? moveValue(b, subjectExpr) : expr(b, subjectExpr);
    if (domain && domain->kind == MATCH_BYTES) {
        value = byteObservation(b, value, line);
        if (!value) return NULL;
        id = value->typeId;
    } else if (domain && mirType(b->moduleIR, id)->nominal) {
        value = scalarBits(b, value, line);
        id = value->typeId;
    }
    unsigned flags = mirValueObligations(b->moduleIR, id).effective;
    bool temporary = (flags & MIR_VALUE_RELEASE) && !borrowedSource(b, value);
    Type *subjectType = concrete(b->instance, subjectExpr->type);
    MirPlace slot = local(arenaPrintf(b->arena, "$match%zu", value->uid));
    MirInst *save = accessPlace(b, MIR_STORE, line, slot, id);
    save->declaration = true;
    save->value = value;
    size_t scope = b->current->scope;
    MirBlock *next = b->current;
    Join join = result ? valueJoin(b, result) : (Join){0};
    MirBlock **entries = NULL;
    if (domain && domain->selected == SIZE_MAX) {
        entries = arenaAlloc(b->arena, arms->len * sizeof *entries);
        for (size_t j = 0; j < arms->len; j++) entries[j] = block(b, scope);
        dispatchDomain(b, domain, slot, id, entries, line);
    }
    MirBlock **tails = result ? NULL : arenaAlloc(b->arena, arms->len * sizeof *tails);
    for (size_t j = 0; j < arms->len; j++) {
        MatchArm *arm = *(MatchArm **)vecAt(arms, j);
        if (domain && domain->selected != SIZE_MAX && j != domain->selected) {
            if (tails) tails[j] = NULL;
            continue;
        }
        b->current = entries ? entries[j] : next;
        size_t tag = domain ? SIZE_MAX : mirVariantIndex(layout, arm->variant);
        const MirVariant *v = tag == SIZE_MAX ? NULL : &layout->variants[tag];
        if (domain ? arm->binds.len != 0 : arm->wildcard ? (j + 1 != arms->len || arm->binds.len) : (!v || arm->binds.len != v->count)) {
            return emit(b, MIR_GAP, arm->line, "match");
        }
        if (!domain && j + 1 < arms->len) {
            if (!arm->patterns.len) next = variantArm(b, slot, id, v, arm->line);
            else {
                MirBlock *hit = block(b, scope);
                for (size_t k = 0; k < arm->patterns.len; k++) {
                    PatternAtom *atom = vecAt(&arm->patterns, k);
                    size_t index = mirVariantIndex(layout, atom->variant);
                    if (index == SIZE_MAX) return emit(b, MIR_GAP, arm->line, "match");
                    MirInst *item = accessPlace(b, MIR_LOAD, arm->line, slot, id);
                    MirInst *test = variantRead(b, item, layout->variants + index, SIZE_MAX, arm->line);
                    next = block(b, scope);
                    end(b, MIR_BRANCH, arm->line, test, hit, next);
                    b->current = next;
                }
                b->current = hit;
            }
        }
        if (result || temporary || consume) enterBlock(b, arm->line);
        size_t ownedStart = b->owned.len;
        if (temporary && (!consume || arm->wildcard))
            *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){slot, subjectType, b->current->scope, NULL, false};
        Expr *root = subjectExpr;
        while (root->kind == EX_FIELD) root = root->u.field.obj;
        MatchBorrow borrow = {.owner = root->kind == EX_IDENT ? binding(root) : NULL,
                              .bindings = &arm->binds, .parent = b->matched,
                              .slotType = subjectExpr->kind == EX_INDEX && mirSlotPayload(b->moduleIR, id) ? id : 0};
        if (subjectExpr->kind == EX_FIELD && (flags & MIR_VALUE_RESOURCE)) {
            Type *container = concrete(b->instance, subjectExpr->u.field.obj->type);
            if (container && container->kind == TY_REF) container = container->inner;
            borrow.borrowedRecord = lowerType(b->moduleIR, b->instance, container);
        }
        if (arm->binds.len) {
            MirInst *subject = accessPlace(b, MIR_LOAD, arm->line, slot, id);
            for (size_t k = 0; k < arm->binds.len; k++) {
                const char *key = *(const char **)vecAt(&arm->binds, k);
                unsigned obligations = mirValueObligations(b->moduleIR, v->payloadTypes[k]).effective;
                if (!consume && (obligations & MIR_VALUE_RESOURCE)) b->matched = &borrow;
                if (consume && (obligations & MIR_VALUE_RELEASE)) {
                    Type *type = payloadType(b->instance, subjectType, tag, k);
                    *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){local(key), type, b->current->scope, NULL, false};
                }
                MirInst *item = variantRead(b, subject, v, k, arm->line);
                MirInst *bind = accessPlace(b, MIR_STORE, arm->line, local(key), item->typeId);
                bind->declaration = true;
                bind->value = item;
            }
        }
        /* Payload locals now own the active variant. Only the wildcard
         * keeps the aggregate obligation until its arm exits. */
        if (consume && temporary && !arm->wildcard)
            emit(b, MIR_END, arm->line, slot.key);
        if (result) {
            Expr *armExpr = matchArmValue(arm);
            MirInst *item = armExpr->prefix == PREFIX_MOVE ? moveValue(b, armExpr) : ownedExpr(b, armExpr, false);
            joinArm(b, join, item, armExpr->line);
        } else {
            stmt(b, arm->body);
            if ((temporary || consume) && b->current) {
                MirBlock *out = block(b, scope);
                jump(b, out, arm->line);
                b->current = out;
            }
            tails[j] = b->current;
        }
        b->matched = borrow.parent;
        b->owned.len = ownedStart;
    }
    if (result) return resumeJoin(b, join, line);
    joinStatements(b, tails, arms->len, line);
    return NULL;
}

/** @brief Materialize an incoming obligation once inside the activation.
 * Its cleanup then participates in normal returns, propagation and branches. */
static void receiveInputs(Builder *b) {
    if (!b->fn->decl->incomingBindings) return;
    FuncDef *f = b->instance->func;
    for (size_t k = 0; k < f->params.len; k++) {
        if (!mirReceives(b->moduleIR, b->fn->decl, k)) continue;
        Param *p = *(Param **)vecAt(&f->params, k);
        MirParam *in = vecAt(&b->fn->params, k);
        MirPlace dst = local(p->cname ? p->cname : p->name);
        in->binding = arenaPrintf(b->arena, "$in.%zu", k);
        MirInst *src = accessPlace(b, MIR_LOAD, p->line, local(in->binding), in->typeId);
        MirInst *slot = accessPlace(b, MIR_STORE, p->line, dst, in->typeId);
        src->isRef = slot->isRef = mirBorrowedAggregate(b->moduleIR, in->typeId);
        slot->value = src;
        slot->declaration = true;
        *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){
            dst, concrete(b->instance, p->type), b->current->scope, NULL, false};
        if (!mayEnd(b, dst.key)) *(const char **)vecPush(&b->ended) = dst.key;
    }
}

/** @brief Allocate once at the declaration, before even the first alias.
 * A parameter contributes its local copy. Never promote the target of a
 * borrowed argument. The ordinary retention solver selects the cell's home. */
static bool bindCaptureCell(Builder *b, const char *name, MirTypeId id, MirInst *value, int line) {
    CaptureCell *cell = captureCell(b, name);
    if (!cell || mirShape(b->moduleIR, id) != MIR_PLAIN ||
        (mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RESOURCE)) return false;
    if (cell->groupOnly) {
        MirRegionId group = mirEnclosingGroup(b->fn, b->current->scope, MIR_GROUP_NURSERY);
        if (!group || group == b->current->scope) return false;
    }
    if (!value) value = accessPlace(b, MIR_LOAD, line, local(name), id);
    cell->pointer = mirInternType(b->moduleIR,
        (MirType){.kind = MT_REF, .element = id, .writable = true});
    cell->slot = arenaPrintf(b->arena, "$capture.%s", name);
    MirInst *ptr = emit(b, MIR_ALLOC, line, "capture");
    ptr->typeId = cell->pointer;
    MirInst *init = accessPlace(b, MIR_STORE, line, (MirPlace){.kind = MP_DEREF, .base = ptr}, id);
    init->value = value;
    useOrigin(b, init)->store = MIR_USE_INIT;
    MirInst *slot = accessPlace(b, MIR_STORE, line, local(cell->slot), cell->pointer);
    slot->declaration = slot->isRef = true;
    slot->value = ptr;
    useOrigin(b, slot)->store = MIR_USE_INIT;
    return true;
}

static void stmtCore(Builder *b, Stmt *s);
/** @brief A direct field of a reserved local, or a fixed array slot with
 * a literal index, has no address computation to observe. Take its address
 * at the store. Carrying the whole address over a ? or ! would expose the
 * partially initialized aggregate. Never delay references or index effects. */
static bool directInitialization(Builder *b, Expr *target, MirTypeId id) {
    if (!b->reserved.len || (target->kind != EX_FIELD && target->kind != EX_INDEX)) return false;
    bool indexed = target->kind == EX_INDEX;
    Expr *base = indexed ? target->u.index.obj : target->u.field.obj;
    if (base->kind != EX_IDENT || base->prefix != PREFIX_NONE || base->fromTarget) return false;
    Type *type = concrete(b->instance, base->type);
    if (!type || type->kind == TY_REF ||
        (indexed && (type->kind != TY_ARRAY ||
                     (target->u.index.index->kind != EX_INT && !generatedIndex(target->u.index.index))))) return false;
    if (mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RELEASE) return false;
    for (size_t k = b->reserved.len; k; k--)
        if (!strcmp(*(const char **)vecAt(&b->reserved, k - 1), binding(base))) return true;
    return false;
}

/** @brief Install the statement span for nested lowering and restore the surrounding source
 * location. */
static void stmt(Builder *b, Stmt *s) {
    SourceSpan saved = b->span;
    if (s && s->span.end) b->span = s->span;
    /* Patterns arrive in preorder. Bind their subject once and finish
     * the group as soon as all children have been delivered. A discarded
     * borrowed component needs no operation, an acquired one is still
     * pending on the group and is retired by closeInput. */
    if (b->current && s && s->unpackArity) {
        StageInput *frame = arenaAllocZero(b->arena, sizeof *frame);
        if (!openInput(b, frame, s, NULL) && b->current)
            emit(b, MIR_GAP, s->line, "tuple-input");
    } else {
        if (!s || !s->unpackDiscard) stmtCore(b, s);
        if (s && s->unpackSlot) {
            while (b->inputs && b->inputs->remaining && !--b->inputs->remaining)
                closeInput(b, b->inputs, NULL, NULL, s->line);
        }
    }
    b->span = saved;
}

#include "lower_cache.inc"

/** @brief Emit a reachable statement and advance or close the current control-flow
 * continuation. */
static void stmtCore(Builder *b, Stmt *s) {
    if (!s || !b->current) return;
    size_t scope = b->current->scope;
    /*@@all-kinds*/ /* Lowering must preserve branch order and region exits.
                      * Record a specific gap for every unsupported statement. */
    switch (s->kind) {
    case ST_NURSERY:
    case ST_DOMAIN:
    case ST_BLOCK: {
        StageInput *inputs = b->inputs;
        size_t ownedStart = b->owned.len;
        MirInst *policy = NULL;
        bool nursery = s->kind == ST_NURSERY;
        if (nursery) s = s->u.nursery_.body;
        if (s->kind == ST_DOMAIN) {
            policy = expr(b, s->u.domain_.callee->u.field.obj);
            if (!b->current) return;
            s = s->u.domain_.body;
        }
        MirBlock *from = b->current;
        enterBlock(b, s->line);
        if (nursery)
            *(MirGroup *)vecPush(&b->fn->groups) = (MirGroup){b->current->scope, MIR_GROUP_NURSERY};
        if (policy) {
            MirInst *open = *(MirInst **)vecAt(&from->code, from->code.len - 1);
            mirAppendInput(b->arena, &open->inputs, policy);
            *(MirGroup *)vecPush(&b->fn->groups) = (MirGroup){b->current->scope, MIR_GROUP_DOMAIN};
        }
        if (s == b->instance->func->body) {
            if (b->instance->resume) captureArguments(b);
            else {
                receiveInputs(b);
                for (size_t j = 0; b->cells.len && j < b->fn->params.len; j++) {
                    MirParam *p = vecAt(&b->fn->params, j);
                    if (p->kind == MIR_PARAM_SCALAR)
                        bindCaptureCell(b, p->binding, p->typeId, NULL, s->line);
                }
            }
        }
        Stmt *step = planForStep(s);
        MirBlock *saved = b->again;
        if (step && (!saved || !s->u.block.stmts.len ||
                     *(Stmt **)vecAt(&s->u.block.stmts, s->u.block.stmts.len - 1) != step))
            step = NULL;
        if (step) b->again = block(b, b->current->scope);
        size_t first = b->proof && s == b->instance->func->body ? replayPrefix(b, s) : 0;
        for (size_t j = first; j < s->u.block.stmts.len; j++) {
            Stmt *child = *(Stmt **)vecAt(&s->u.block.stmts, j);
            if (step && child == step) {
                jump(b, b->again, child->line);
                b->current = b->again;
            }
            stmt(b, child);
        }
        b->again = saved;
        if (b->current) {
            MirBlock *out = block(b, scope);
            jump(b, out, s->line);
            b->current = out;
        }
        b->inputs = inputs;
        b->owned.len = ownedStart;
        break;
    }
    case ST_VAR: {
        if (s->u.var.isGlobal) {
            if (!staticPlace(b, (PlanStaticBinding){.blockSlot = s}).kind)
                emit(b, MIR_GAP, s->line, "static-declaration");
            break;
        }
        Expr *init = s->u.var.init;
        if (s->macroInput && init && inputPlace(init)) {
            MirTypeId id = lowerType(b->moduleIR, b->instance, s->type);
            if ((mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RESOURCE) &&
                id == lowerType(b->moduleIR, b->instance, init->type)) {
                StageInput *frame = arenaAllocZero(b->arena, sizeof *frame);
                frame->key = planCName(s) ? planCName(s) : s->u.var.name;
                frame->outer = b->inputs;
                if (borrowInput(b,frame,init,id)) b->inputs = frame;
                else if (b->current) emit(b, MIR_GAP, s->line, "static-argument-place");
                break;
            }
        }
        MirInst *v = init && init->prefix == PREFIX_MOVE ? moveValue(b, init) : ownedExpr(b, init, false);
        bool delayed = false, restricted = false;
        if (!s->u.var.init && !s->u.var.overwrite) {
            MirTypeId id = lowerType(b->moduleIR, b->instance, s->type);
            delayed = restricted = requiresValue(b, s->type, NULL, DERIVE_ZERO);
            if (!delayed && mirNeedsInit(b->moduleIR, id)) {
                /* A component may provide its own well-typed value. Without
                 * a complete construction proof, retain path-sensitive checks. */
                delayed = !(mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_EMPTY);
                if (!delayed) {
                    MirProtocolSource empty = mirClassifyValue(b->moduleIR, id).empty;
                    delayed = empty != MIR_PROTOCOL_DECLARED && empty != MIR_PROTOCOL_DERIVED;
                }
            }
            if (!delayed) v = zeroValue(b, s->type, s->line);
        }
        if (!v && !delayed)
            emit(b, MIR_GAP, s->line, "declaration");
        else {
            MirPlace p = local(planCName(s) ? planCName(s) : s->u.var.name);
            if (!delayed && s->type && b->cells.len &&
                bindCaptureCell(b, p.key, lowerType(b->moduleIR, b->instance, s->type), v, s->line)) break;
            MirInst *i = accessPlace(b, delayed ? MIR_RESERVE : MIR_STORE, s->line, p, s->type ? lowerType(b->moduleIR, b->instance, s->type) : v->typeId);
            i->value = v;
            i->declaration = true;
            if (delayed) *(const char **)vecPush(&b->reserved) = p.key;
            if (restricted) {
                Type *owner = concrete(b->instance, s->type);
                const MirRecord *record = mirRecord(b->moduleIR, i->typeId);
                if (record && !record->nominalWrapper && owner->sdef && record->count == owner->sdef->fields.len) {
                    unsigned char *mask = arenaAllocZero(b->arena, record->count);
                    for (size_t k = 0; k < record->count; ++k) {
                        FieldDef *f = *(FieldDef **)vecAt(&owner->sdef->fields, k);
                        mask[k] = requiresValue(b, memberType(b, owner, f), NULL, DERIVE_ZERO);
                    }
                    i->data.requiredCount = record->count;
                    i->data.required = mask;
                } else if (owner->kind == TY_ARRAY) {
                    /* A private element representation cannot be synthesized
                     * even when the public layout admits a zero bit pattern. */
                    static const unsigned char element = 1;
                    i->data.requiredCount = 1;
                    i->data.required = &element;
                }
            }
            unsigned obligations = mirValueObligations(b->moduleIR, i->typeId).effective;
            if (obligations & MIR_VALUE_RELEASE) {
                Type *owner = concrete(b->instance, s->type);
                if (delayed && !mayEnd(b, p.key)) *(const char **)vecPush(&b->ended) = p.key;
                *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){p, owner, scope, NULL, false};
            }
            useOrigin(b, i)->store = MIR_USE_INIT;
            i->isRef = s->type && concrete(b->instance, s->type)->kind == TY_REF;
            if (delayed && obligations == MIR_VALUE_EMPTY) {
                /* A partially built value with a cleanup obligation must
                 * remain dormant until the entire value is installed. */
                const MirType *t = mirType(b->moduleIR, i->typeId);
                const MirRecord *r = mirRecord(b->moduleIR, i->typeId);
                if ((r && !r->nominalWrapper) || t->kind == MT_ARRAY) {
                    MirInst *base = placeAddress(b, p, i->typeId, s->line, true);
                    if (!initializeMembers(b, base, NULL, s->type, i->typeId, s->line))
                        emit(b, MIR_GAP, s->line, "member-empty");
                }
            }
        }
        break;
    }
    case ST_ASSIGN: {
        Expr *t = s->u.assign.target;
        const char *op = s->u.assign.op;
        Expr *rhs = s->u.assign.value;
        MirTypeId id = lowerType(b->moduleIR, b->instance, t->type);
        MirInst *taken = NULL;
        if (!op && rhs->prefix == PREFIX_NONE && directInitialization(b, t, id)) {
            taken = ownedExpr(b, rhs, false);
            if (!taken || !b->current) break;
        }
        MirPlace p = lowerPlace(b, t);
        if (!p.kind) {
            emit(b, MIR_GAP, s->line, "assignment-place");
            break;
        }
        FuncDef *method = op ? compoundMethod(b, s) : NULL;
        if (op && !method && (!isCompoundOp(op) || !ttIsNumeric(concrete(b->instance, t->type)) ||
                              !ttIsNumeric(concrete(b->instance, s->u.assign.value->type)))) {
            emit(b, MIR_GAP, s->line, "compound-assignment");
            break;
        }
        Expr *targetRoot = transferRoot(b, t);
        /* Writing a scalar sibling cannot displace a live variant. Keep
         * the prohibition for the binding itself and every owning field. */
        const MirType *targetType = mirType(b->moduleIR, id);
        bool scalarField = p.kind == MP_FIELD && targetType && targetType->kind == MT_BUILTIN;
        if (targetRoot && matchBorrow(b, binding(targetRoot), !scalarField)) {
            emit(b, MIR_GAP, s->line, "active-payload-borrow");
            break;
        }
        if (rhs->prefix == PREFIX_SWAP_UPDATE) {
            exchange(b, t, p, rhs->u.un.operand, id, s->line);
            break;
        }
        MirBlock *same = NULL;
        if (rhs->prefix == PREFIX_TAKE) {
            Expr *src = rhs->u.un.operand;
            Expr *left = transferRoot(b, t), *right = transferRoot(b, src);
            if (!left || !right) {
                emit(b, MIR_GAP, s->line, "take-overlap");
                break;
            }
            p = freezeTransfer(b, t, p);
            if (!strcmp(binding(left), binding(right))) {
                /* Distinct direct fields cannot overlap. For two elements
                 * compare checked addresses before any hook or reset. */
                bool fields = t->kind == EX_FIELD && src->kind == EX_FIELD &&
                              t->u.field.obj == left && src->u.field.obj == right &&
                              strcmp(t->u.field.name, src->u.field.name);
                if (!fields) {
                    MirValueCapabilities caps = mirClassifyValue(b->moduleIR, id);
                    if (op || rhs->fromMethod || t->kind != EX_INDEX || src->kind != EX_INDEX ||
                        p.kind != MP_DEREF || caps.localSwapOnly ||
                        (caps.take != MIR_PROTOCOL_DECLARED && caps.take != MIR_PROTOCOL_DERIVED) ||
                        id != lowerType(b->moduleIR, b->instance, src->type)) {
                        emit(b, MIR_GAP, s->line, "take-overlap");
                        break;
                    }
                    MirPlace q = freezeTransfer(b, src, lowerPlace(b, src));
                    if (q.kind != MP_DEREF) {
                        emit(b, MIR_GAP, s->line, "take-overlap");
                        break;
                    }
                    MirInst *x = p.base->place.subscript, *y = q.base->place.subscript;
                    if (x && y && x->opcode == MIR_INT && y->opcode == MIR_INT &&
                        t->u.index.obj == left && src->u.index.obj == right) {
                        if (x->data.integer == y->data.integer) break;
                    } else {
                        p.base = carry(b, p.base, s->line);
                        MirInst *different = nativeBinary(b, s->line, "!=", p.base, q.base);
                        different->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
                        MirBlock *move = block(b, scope);
                        same = block(b, scope);
                        end(b, MIR_BRANCH, s->line, different, move, same);
                        b->current = move;
                        q.base = carry(b, q.base, s->line);
                        p.base = carry(b, p.base, s->line);
                    }
                    taken = takePlace(b, rhs, q, id, caps);
                }
            }
        }
        if (op) p = freezeTransfer(b, t, p);
        if (method && planCompoundCall(s)) {
            compoundValue(b, s, p, id, method);
            break;
        }
        bool managed = mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RELEASE;
        MirRegionId deadline = 0;
        bool element = p.kind == MP_INDEX && mirIsView(mirType(b->moduleIR, p.base->typeId));
        if (managed && element) {
            MirTypeId slot = mirSlotPayload(b->moduleIR, id);
            Type *choice = concrete(b->instance, t->type);
            if (slot) cleanupDecl(b, payloadType(b->instance, choice, 1, 0), slot);
            for (MatchBorrow *borrow = b->matched; borrow; borrow = borrow->parent)
                if (borrow->slotType == id) {
                    emit(b, MIR_GAP, s->line, "active-slot-borrow");
                    return;
                }
            deadline = scope;
        } else if (managed) {
            for (MatchBorrow *borrow = b->matched; borrow; borrow = borrow->parent) {
                if (!borrow->borrowedRecord || p.kind != MP_FIELD || !p.base) continue;
                const MirType *base = mirType(b->moduleIR, p.base->typeId);
                unsigned budget = 128;
                if (base && coversOwner(b->moduleIR, base->kind == MT_REF ? base->element :
                                       p.base->typeId, borrow->borrowedRecord, &budget)) {
                    emit(b, MIR_GAP, s->line, "active-payload-borrow");
                    return;
                }
            }
            Expr *root = transferRoot(b, t);
            deadline = root ? ownerScope(b, binding(root)) : 0;
            if (!deadline && p.kind != MP_GLOBAL &&
                !(p.kind == MP_FIELD && borrowedReplacement(b, t, id))) {
                emit(b, MIR_GAP, s->line, "release-owner");
                break;
            }
            p = freezeTransfer(b, t, p);
        }
        if (rhs->prefix == PREFIX_MOVE && !op && p.kind == MP_LOCAL) {
            Expr *src = rhs->u.un.operand;
            if (src->kind == EX_IDENT && !strcmp(p.key, binding(src))) {
                emit(b, MIR_GAP, rhs->line, "move-overlap");
                break;
            }
            taken = moveValue(b, rhs);
        }
        MirInst *v = taken ? taken : method ? compoundValue(b, s, p, id, method) :
                     element && !op ? delivery(b, rhs) : ownedExpr(b, rhs, false);
        if (op && !method) {
            MirInst *old = accessPlace(b, MIR_LOAD, s->line, p, id);
            v = nativeBinary(b, s->line, arenaStrndup(b->arena, op, 1), old, v);
            v->typeId = id;
        }
        MirPlace old = {0};
        MirBlock *empty = NULL;
        if (managed && p.kind == MP_LOCAL && mayEnd(b, p.key)) {
            /* The RHS is already evaluated. Both edges commit it, but only
             * one may read and retire the previous value. */
            empty = whenActive(b, p.key, s->line);
            MirBlock *active = b->current;
            b->current = empty;
            MirInst *fresh = carry(b, v, s->line);
            MirInst *init = accessPlace(b, MIR_STORE, s->line, p, id);
            init->value = fresh;
            useOrigin(b, init)->store = MIR_USE_INIT;
            b->current = active;
            v = carry(b, v, s->line);
        }
        if (managed) {
            p.base = carry(b, p.base, s->line);
            p.subscript = carry(b, p.subscript, s->line);
            MirInst *read = accessPlace(b, MIR_LOAD, s->line, p, id);
            read->isRef = borrowedMember(b->moduleIR, p, id);
            old = snapshot(b, read, s->line);
        }
        MirInst *i = accessPlace(b, MIR_STORE, s->line, p, id);
        i->value = v;
        if (managed) {
            Type *owner = concrete(b->instance, t->type);
            releaseValue(b, owner, old, s->line, deadline, false);
            releaseValue(b, owner, old, s->line, deadline, true);
        }
        if (empty) {
            MirBlock *tails[] = {b->current, empty};
            joinStatements(b, tails, 2, s->line);
        }
        if (same) {
            jump(b, same, s->line);
            b->current = same;
        }
        useOrigin(b, i)->store = MIR_USE_UPDATE;
        i->isRef = t->type && concrete(b->instance, t->type)->kind == TY_REF;
        if (borrowedMember(b->moduleIR, p, id)) {
            i->isRef = true;
        } else if (p.kind != MP_LOCAL && p.kind != MP_GLOBAL) {
            if (mirIsView(mirType(b->moduleIR, i->typeId)))
                emit(b, MIR_GAP, s->line, "view-store");
            else if (mirEnumRefs(b->moduleIR, i->typeId) ||
                     mirShape(b->moduleIR, i->typeId) == MIR_REFS || mirChainField(b->moduleIR, i->typeId))
                emit(b, MIR_GAP, s->line, "aggregate-store");
        }
        break;
    }
    case ST_IF: {
        if (s->u.ifs.cond->kind == EX_BOOL) {
            stmt(b, s->u.ifs.cond->u.bval ? s->u.ifs.thenBody : s->u.ifs.elseBody);
            break;
        }
        MirBlock *yes = block(b, scope), *no = block(b, scope);
        condition(b, s->u.ifs.cond, yes, no, s->line);
        b->current = yes;
        stmt(b, s->u.ifs.thenBody);
        MirBlock *left = b->current;
        b->current = no;
        stmt(b, s->u.ifs.elseBody);
        MirBlock *tails[] = {left, b->current};
        joinStatements(b, tails, 2, s->line);
        break;
    }
    case ST_WHILE: {
        Expr *cond = s->u.whiles.cond;
        bool forever = cond->kind == EX_BOOL;
        if (forever && !cond->u.bval) break;
        MirBlock *test = block(b, scope), *body = block(b, scope);
        MirBlock *exit = forever ? NULL : block(b, scope);
        MirBlock *again = b->again, *done = b->done;
        jump(b, test, s->line);
        b->current = test;
        if (forever) jump(b, body, s->line);
        else condition(b, cond, body, exit, s->line);
        b->current = body;
        b->again = test;
        b->done = exit;
        stmt(b, s->u.whiles.body);
        jump(b, b->again, s->line);
        b->current = b->done;
        b->again = again;
        b->done = done;
        break;
    }
    case ST_BREAK: case ST_CONTINUE:
        /* A literal infinite loop gets an exit only when a break targets it. */
        if (b->again && !b->done && s->kind == ST_BREAK) b->done = block(b, b->again->scope);
        if (b->again) {
            b->leavingLoop = true;
            jump(b, s->kind == ST_BREAK ? b->done : b->again, s->line);
            b->leavingLoop = false;
        }
        else emit(b, MIR_GAP, s->line, "control");
        break;
    case ST_RETURN: {
        Expr *ret = s->u.ret.value;
        MirInst *v = ret && ret->prefix == PREFIX_MOVE ? moveValue(b, ret) : ownedExpr(b, ret, true);
        if (!b->current) break;
        if (v && s->u.ret.value->kind == EX_TRY && mirEnum(b->moduleIR, b->fn->decl->returnType)) {
            Type *outer = concrete(b->instance, b->instance->func->ret);
            v = rewrap(b, b->fn->decl->returnType, isProtoType(outer, "option", 1) ? "some" : "success", v, s->line);
        }
        /* A void expression still runs before cleanup. Its instruction
         * stays in the block and contributes no return operand. */
        const MirType *type = v ? mirType(b->moduleIR, v->typeId) : NULL;
        if (type && type->kind == MT_VOID && v->typeId == b->fn->decl->returnType) v = NULL;
        if (type && type->kind == MT_NEVER)
            terminate(b, MIR_DIVERGE, s->line, NULL);
        else end(b, MIR_RETURN, s->line, v, NULL, NULL);
        break;
    }
    case ST_EXPR: {
        Expr *e = s->u.expr.expr;
        MirInst *v = expr(b, e);
        if (v && mirType(b->moduleIR, v->typeId) && mirType(b->moduleIR, v->typeId)->kind == MT_NEVER) {
            terminate(b, MIR_DIVERGE, s->line, NULL);
            break;
        }
        if (v && (mirValueObligations(b->moduleIR, v->typeId).effective & MIR_VALUE_RELEASE) &&
            !borrowedSource(b, v))
            releaseValue(b, concrete(b->instance, e->type), snapshot(b, v, s->line), s->line, 0, false);
        break;
    }
    case ST_MATCH: lowerMatch(b, s->u.match.scrutinee, &s->u.match.arms, NULL, s->line); break;
    case ST_YIELD: suspendBody(b, s); break;
    case ST_TRAP: {
        MirInst *msg = expr(b, s->u.trap_.explanation);
        terminate(b, MIR_TRAP, s->line, msg);
        break;
    }
    case ST_DROP: {
        Expr *target = s->u.drop_.target;
        const char *key = binding(target);
        MirTypeId id = lowerType(b->moduleIR, b->instance, target->type);
        if (mirType(b->moduleIR, id) && mirType(b->moduleIR, id)->kind == MT_COROUTINE) {
            MirInst *h = accessPlace(b, MIR_LOAD, s->line, local(key), id);
            protocolCall(b, coroutineDriver(b, id, 7, s->line), s->line, h, NULL);
            emit(b, MIR_END, s->line, key);
            break;
        }
        if (!ownerScope(b, key)) emit(b, MIR_GAP, s->line, "drop-requires-local-owner");
        else if (matchBorrow(b, key, true)) emit(b, MIR_GAP, s->line, "active-payload-borrow");
        else {
            releaseValue(b, concrete(b->instance, target->type), local(key), s->line, 0, false);
            emit(b, MIR_END, s->line, key);
            if (resetsOnDrop(b, id, target)) {
                MirInst *empty = zeroValue(b, target->type, s->line);
                if (!empty) emit(b, MIR_GAP, s->line, "drop-empty");
                else accessPlace(b, MIR_STORE, s->line, local(key), id)->value = empty;
            }
        }
        break;
    }
    default: emit(b, MIR_GAP, s->line, "statement"); break;
    }
}

/** @brief Follow synthetic workers and lambda owners back to the enclosing source file. */
static const char *sourceFile(FuncDef *f) {
    if (f && planParOwner(f)) f = planParOwner(f);
    while (f && f->owner && anLamChecked(f)) {
        /* A module initializer's comptime closure has no enclosing
         * function. Its checker context still names the defining module. */
        FuncDef *scope = planLamScope(f->owner);
        if (!scope) return f->ctx ? f->ctx->path : f->srcPath;
        f = scope;
    }
    return f ? f->srcPath : NULL;
}

/** @brief Does a specialization key name an anonymous product? Follow only
 * type arguments, not declarations or recursively referenced field layouts. */
static bool queryTuple(Type *t) {
    if (!t) return false;
    if (ttIsTuple(t)) return true;
    if (t->kind == TY_ARRAY || t->kind == TY_REF) return queryTuple(t->inner);
    if (t->kind != TY_GENERIC && t->kind != TY_ENUM && t->kind != TY_FN) return false;
    if (t->kind == TY_FN && queryTuple(t->ret)) return true;
    Vec *args = t->kind == TY_FN ? &t->params : &t->targs;
    for (size_t i = 0; i < args->len; ++i)
        if (queryTuple(*(Type **)vecAt(args, i))) return true;
    return false;
}

/** @brief Keep query spellings separate from MIR instance keys. Ordinary
 * specializations retain their established names. */
static void queryOrigin(MirOrigins *origins, Source *s, size_t id, Arena *arena) {
    if (!s->func->ctx || !s->func->ctx->editor) return;
    bool product = queryTuple(s->owner);
    for (size_t i = 0; !product && i < s->func->targs.len; ++i)
        product = queryTuple(*(Type **)vecAt(&s->func->targs, i));
    if (!product) return;
    FuncDef *f = familyOf(s->func);
    const char *name = f->owner ? arenaPrintf(arena, "%s.%s", f->owner->name, f->name) : f->name;
    while (origins->queryNames.len < id) *(const char **)vecPush(&origins->queryNames) = NULL;
    *(const char **)vecPush(&origins->queryNames) = name;
}

/** @brief Classify a parameter for the MIR calling convention from its checked source type. */
static MirParamKind paramKind(Type *t) {
    if (t && t->kind == TY_REF) return MIR_PARAM_REF;
    return t && t->kind == TY_BUILTIN ? MIR_PARAM_SCALAR : MIR_PARAM_OTHER;
}

/**
 * @brief Decide whether a function can supply an executable MIR body.
 *
 * Checking an inner generic call can create a placeholder with no
 * declared parameters but arguments such as box<T>. Keep such calls
 * visible as declarations if reached, never enqueue an executable body. */
static bool concreteFunction(FuncDef *f) {
    return !f->typeParams.len && !ttArgsHaveParam(&f->targs);
}

#include "display.inc"
#include "dispatch.inc"
#include "interpolation.inc"

/** @brief A cleanup procedure has a single borrowed receiver and no user code. */
static void lowerCleanup(Builder *b, Type *t, int line) {
    MirTypeId ptr = *(MirTypeId *)b->fn->decl->parameterTypes.data;
    *(MirParam *)vecPush(&b->fn->params) = (MirParam){"self", "self", MIR_PARAM_REF, line, ptr};
    enterBlock(b, line);
    MirInst *addr = accessPlace(b, MIR_LOAD, line, local("self"), ptr);
    addr->isRef = true;
    releaseValue(b, t, (MirPlace){.kind = MP_DEREF, .base = addr}, line, 0, false);
    end(b, MIR_RETURN, line, NULL, NULL, NULL);
}

/** @brief Evaluate every requested site once, in dependency order. Only its
 * packed value survives the host process. Named build variables have an independent
 * copy so later mutations never alter an initial snapshot. */
static bool lowerRunnerEntry(Builder *b, MirBuildRequest *requests) {
    vecInit(&b->ended, b->arena, sizeof(const char *));
    enterBlock(b, 1);
    for (int id = 0; id < planCtCount(); id++) {
        const CtSite *site = planCtAt(id);
        MirBlock *first = block(b, b->current->scope);
        jump(b, first, site->line);
        b->current = first;
        requests[id].scopeOrder = site->scopeOrder;
        requests[id].first = first->id;
        MirPlace dst = buildPlace(b, id);
        MirTypeId type = ((MirGlobal *)vecAt(&b->moduleIR->globals, dst.globalId))->typeId;
        b->evaluating = site->siteBinding ? NULL : site->siteCall;
        MirInst *v = expr(b, site->siteCall);
        if (!b->current || !v) return false;
        /* Check a private snapshot before publishing the slot. A read of
         * the public slot here would be a cyclic build dependency. */
        MirPlace pending = {0};
        if (site->requirements) pending = snapshot(b, v, site->line);
        for (const CtRequirement *r = site->requirements; r; r = r->next) {
            MirBlock *accept = block(b, b->current->scope);
            MirBlock *reject = block(b, b->current->scope);
            valueCondition(b, r->target->valueDomain->test, pending, type, accept, reject, r->line);
            b->current = reject;
            projectionTrap(b, r->line, arenaPrintf(b->arena, "build-time value is outside the domain of '%s'",
                          r->target->edef->srcName ? r->target->edef->srcName : r->target->name));
            b->current = accept;
        }
        if (site->requirements) v = accessPlace(b, MIR_LOAD, site->line, pending, type);
        accessPlace(b, MIR_STORE, site->line, dst, type)->value = v;
        if (site->siteBinding) {
            /* The named host binding observes the same detached value as
             * consumers of this computation in the final product. */
            if (mirPackedVariable(b->moduleIR, type))
                v = accessPlace(b, MIR_LOAD, site->line, dst, type);
            MirPlace var = staticPlace(b, (PlanStaticBinding){.moduleSlot = site->siteBinding});
            if (var.kind != MP_GLOBAL) return false;
            accessPlace(b, MIR_STORE, site->line, var, type)->value = v;
        }
        requests[id].past = b->fn->blocks.len;
        requests[id].exit = b->current;
    }
    MirBlock *done = block(b, b->current->scope);
    jump(b, done, 1);
    b->current = done;
    b->evaluating = NULL;
    end(b, MIR_RETURN, 1, NULL, NULL, NULL);
    return true;
}

/** @brief Link the runner's single-entry computations in dependency order.
 * Each one publishes to its original global slot. Product references, line
 * numbers and transport ids remain independent of execution order. */
static bool linkRequests(Ctx *ctx, MirModule *m, MirOrigins *origins, MirBuildRequest *jobs) {
    size_t n = m->runnerSlots;
    size_t *writers = arenaAlloc(m->arena, sizeof(size_t) * m->globals.len);
    for (size_t k = 0; k < m->globals.len; k++) {
        const MirGlobal *g = vecAt(&m->globals, k);
        const MirGlobal *source = g->runnerSource ? vecAt(&m->globals, g->runnerSource - 1) : g;
        writers[k] = source->buildSlot;
    }
    size_t *order = arenaAlloc(m->arena, n * sizeof *order);
    size_t cycle = mirBuildOrder(m, jobs, writers, order);
    if (cycle != SIZE_MAX) {
        const CtSite *site = planCtAt((int)cycle);
        ctxError(ctx, site->line, 1, NULL, "cyclic build-time dependency at %s:%d",
                 site->siteFile ? site->siteFile : "<build>", site->line);
        return false;
    }
    MirBody *entry = vecAt(&m->bodies, 0);
    origins->runnerSites = arenaAllocZero(m->arena, entry->blocks.len * sizeof(size_t));
    MirBlock *previous = *(MirBlock **)vecAt(&entry->blocks, jobs[0].first - 1);
    MirBlock *done = jobs[n - 1].exit->yes;
    for (size_t j = 0; j < n; j++) {
        MirBuildRequest *job = &jobs[order[j]];
        origins->runnerSites[job->first] = order[j] + 1;
        previous->yes = *(MirBlock **)vecAt(&entry->blocks, job->first);
        previous = job->exit;
    }
    previous->yes = done;
    return true;
}

#include "direct_callback.inc"

/** @brief Instantiate a verified conditional loan, retaining each separate exit. */
static const unsigned char *importLoan(Builder *b, const unsigned char *pc) {
    MirParam *param = vecAt(&b->fn->params, pc[1]-1);
    MirInst *v = accessPlace(b, MIR_LOAD, 1, local(param->binding), param->typeId);
    useOrigin(b, v)->form = MIR_FROM_PARAM;
    if (*pc == 'r') {
        v->isRef = true;
        end(b, MIR_RETURN, 1, v, NULL, NULL);
        return pc+3;
    }
    MirBlock *yes = block(b, b->current->scope);
    MirBlock *no = block(b, b->current->scope);
    end(b, MIR_BRANCH, 1, v, yes, no);
    b->current = yes;
    pc = importLoan(b, pc+3);
    b->current = no;
    return importLoan(b, pc);
}

#include "sdk_body.inc"

/** @brief Relocate validated local operand numbers into this MIR arena.
 * The normal verifier, analyses, and GC planner consume the resulting CFG. */
static void importLinear(Builder *b, const unsigned char *program) {
    MirInst *values[126];
    unsigned count = *program++;
    enterBlock(b, 1);
    MirTypeId type = b->fn->decl->returnType;
    if (*program == 'n') {
        MirTypeId item = mirType(b->moduleIR, type)->element;
        MirInst *v = emit(b, MIR_ALLOC, 1, "i64");
        v->typeId = mirInternType(b->moduleIR, (MirType){.kind=MT_REF, .element=item, .writable=true});
        useOrigin(b, v)->form = MIR_FROM_RESULT;
        end(b, MIR_RETURN, 1, v, NULL, NULL);
        return;
    }
    if (*program == 'r' || *program == '?') {
        importLoan(b, program);
        return;
    }
    for (unsigned i = 0; i < count; i++, program += 3) {
        unsigned x = program[1]-1;
        if (program[0] == 'p') {
            MirParam *param = vecAt(&b->fn->params, x);
            values[i] = accessPlace(b, MIR_LOAD, 1, local(param->binding), type);
        } else {
            const char *op = program[0] == '+' ? "+" : program[0] == '-' ? "-" : "*";
            values[i] = nativeBinary(b, 1, op, values[x], values[program[2]-1]);
            values[i]->typeId = type;
        }
    }
    end(b, MIR_RETURN, 1, values[count-1], NULL, NULL);
}

/** @brief Lower concrete bodies and close over their actual dependencies. */
static bool lowerBodies(Arena *arena, MirModule *unit, MirOrigins *origins, Vec sources,
                        const char *path, Module *module, Ctx *runner) {
    if (module) {
        for (size_t j = 0; j < module->cprologues.len; j++) {
            CBodyDecl *p = *(CBodyDecl **)vecAt(&module->cprologues, j);
            if (runner && !p->fromStdlib) continue;
            *(MirCText *)vecPush(&unit->prologues) = (MirCText){p->cPath, p->cText, p->line};
        }
    }
    MirBuildRequest *jobs = runner ? arenaAllocZero(arena, unit->runnerSlots * sizeof *jobs) : NULL;
    Dynamic dynamic = {.module = module};
    vecInit(&dynamic.alternatives, arena, sizeof(Alternative *));
    vecInit(&dynamic.methods, arena, sizeof(DispatchMethod *));
    vecInit(&dynamic.targets, arena, sizeof(const MirDecl *));
    Vec definitions, staticOrigins;
    vecInit(&staticOrigins, arena, sizeof(PlanStaticBinding));
    vecInit(&origins->bindings, arena, sizeof(MirBindingOrigin));
    vecInit(&origins->uses, arena, sizeof(MirUseOrigin));
    vecInit(&origins->spans, arena, sizeof(SourceSpan));
    vecInit(&origins->declarations, arena, sizeof(SourceSpan));
    vecInit(&origins->queryNames, arena, sizeof(const char *));
    vecInit(&definitions, arena, sizeof(MirBlock *));
    FamilyIndex families = {0};
    size_t bodyCount = sources.len;
    for (size_t j = 0; j < bodyCount; j++) {
        Source *s = *(Source **)vecAt(&sources, j);
        mirAddBody(unit, declare(unit, s, familyHead(&families, &sources, s->func)->ordinal));
    }
    for (size_t j = 0; j < unit->bodies.len; j++) {
        MirBody *fn = vecAt(&unit->bodies, j);
        Source *source = *(Source **)vecAt(&sources, fn->decl->id);
        FuncDef *f = source->func;
        size_t firstDecl = unit->declarations.len;
        size_t firstCall = unit->calls.len;
        fn->declarationLine = f->line;
        *(SourceSpan *)vecPush(&origins->declarations) = f->nameSpan;
        queryOrigin(origins, source, j, arena);
        /* Every emitted body needs a printable origin for runtime checks,
         * including synthetic helpers with no source declaration. */
        const char *file = sourceFile(f);
        *(const char **)vecPush(&origins->files) = file ? file : path ? path : "<generated>";
        Builder b = {.dynamic = &dynamic, .staticOrigins = &staticOrigins, .arena = arena,
                     .moduleIR = unit, .fn = fn, .origins = origins, .sources = &sources, .families = &families, .instance = source};
        definitions.len = 0;
        vecInit(&b.temporaries, arena, sizeof(OwnedLocal));
        vecInit(&b.owned, arena, sizeof(OwnedLocal));
        vecInit(&b.reserved, arena, sizeof(const char *));
        b.definitions = &definitions;
        b.firstUid = origins->lines.len;
        b.current = block(&b, MIR_CALLER_REGION);
        /* Even an unreferenced module resource has an observable exit.
         * Reserve just the owners, in declaration order. Trivial data stays lazy. */
        if (!j && module) {
            for (size_t k = 0; k < module->globals.len; k++) {
                GlobalDef *g = *(GlobalDef **)vecAt(&module->globals, k);
                Type *t = g->ann;
                if (!t || (t->kind != TY_STRUCT && t->kind != TY_GENERIC &&
                           t->kind != TY_ENUM && t->kind != TY_ARRAY)) continue;
                MirTypeId id = lowerType(unit, source, t);
                if (mirValueObligations(unit, id).effective & MIR_VALUE_RELEASE)
                    staticPlace(&b, (PlanStaticBinding){.moduleSlot = g});
            }
        }
        if (!j && unit->runnerSlots) {
            if (!lowerRunnerEntry(&b, jobs)) return false;
        } else if (source->dispatch) {
            lowerDispatch(&b, source->dispatch);
        } else if (source->display) {
            lowerDisplay(&b, source->display, f->line);
        } else if (source->cleanup) {
            lowerCleanup(&b, source->cleanup, f->line);
        } else {
            if (source->resume) stepParameters(&b, f->line);
            for (size_t k = 0; !source->resume && k < f->params.len; k++) {
                Param *p = *(Param **)vecAt(&f->params, k);
                *(MirParam *)vecPush(&fn->params) = (MirParam){
                    p->name, p->cname ? p->cname : p->name, paramKind(concrete(source, p->type)), p->line,
                    *(MirTypeId *)vecAt(&fn->decl->parameterTypes, k)};
            }
            for (size_t k = 0; k < fn->params.len; k++) {
                MirParam *param = vecAt(&fn->params, k);
                const MirType *t = mirType(unit, param->typeId);
                if (mirIsView(t) && mirViewElement(unit, t->element))
                    param->kind = MIR_PARAM_VIEW;
                else if (mirEnumRefs(unit, param->typeId))
                    param->kind = MIR_PARAM_FIELDS;
                else if (param->kind == MIR_PARAM_OTHER &&
                         (mirShape(unit, param->typeId) == MIR_PLAIN || mirEnum(unit, param->typeId)))
                    param->kind = MIR_PARAM_SCALAR;
                else if (mirShape(unit, param->typeId) == MIR_REFS)
                    param->kind = MIR_PARAM_FIELDS;
            }
            if (source->owner) planEnterInst(source->owner);
            planEnterFunc(f);
            vecInit(&b.ended, arena, sizeof(const char *));
            vecInit(&b.cells, arena, sizeof(CaptureCell));
            EndScan scan = {{scanEndExpr, scanEndStmt, NULL}, &b};
            scan.children.ctx = &scan;
            if (!runner && source->tt && source->tt->lowerCache)
                b.proof = lowerProof(&b);
            if (!b.proof) scanEndStmt(&scan, f->body);
            const unsigned char *proof=sdkProof(source->tt,f);
            if (fn->decl->yieldType) coroutineConstructor(&b);
            else if (f->moduleProgram) importLinear(&b, f->moduleProgram);
            else if (!proof || !sdkReplayBody(&b,proof)) {
                /* A publication round trip must exercise every sealed body.
                 * Ordinary clients may lower ineligible bodies from syntax. */
                if (proof && f->ctx->sdkLowered && f->ctx->sdkMirSize) return false;
                stmt(&b, f->body);
            }
            if (b.proof && !b.proof->hit) recordPrefix(&b);
            planLeaveFunc();
            if (source->owner) planLeaveInst();
            if (b.current) end(&b, MIR_RETURN, f->body->line, NULL, NULL, NULL);
            if (proof && f->ctx->sdkLowered) sdkRecordBody(&b,proof);

        }

        /* Appending bodies may move fn. Queue only after the builder is done.
         * Assign bodyId on enqueue so recursive edges never duplicate a body. */
        /* Arena cleanup callbacks can be retained without an immediate call. */
        for (size_t k = firstDecl; k < unit->declarations.len; k++) {
            MirDecl *decl = *(MirDecl **)vecAt(&unit->declarations, k);
            if (!decl->resumes && !decl->completeRelease && !(decl->addressed && decl->kind == MIR_DECL_FUNCTION &&
                                           !decl->boundary) &&
                !decl->closure) continue;
            (*(Source **)vecAt(&sources, k))->parent = source;
            mirAddBody(unit, decl)->dependency = true;
        }
        for (size_t k = firstCall; k < unit->calls.len; k++) {
            MirCallSite *site = vecAt(&unit->calls, k);
            if (site->output || site->kind != MIR_CALL_DIRECT) continue;
            MirDecl *decl = *(MirDecl **)vecAt(&unit->declarations, site->declId);
            if (decl->bodyId != SIZE_MAX || decl->kind != MIR_DECL_FUNCTION) continue;
            Source *next = *(Source **)vecAt(&sources, decl->id);
            if (next->dispatch) continue;
            if (next->display) {
                next->parent = source;
                mirAddBody(unit, decl)->dependency = true;
                continue;
            }
            FuncDef *dep = next->func;
            if (!dep->body || !sourceFile(dep) || (!concreteFunction(dep) && !next->methodTypes.len) ||
                (needsCallOwner(dep) && !next->owner) ||
                planCoroProto(dep) || planProvider(dep)) continue;
            /* Existing instances were skipped above. Count only fresh
             * specializations of this template on the discovery path. */
            next->parent = source;
            if (next->methodTypes.len || next->owner || planTemplate(dep)) {
                size_t count = 1;
                for (Source *p = source; p; p = p->parent) {
                    if (familyOf(p->func) != familyOf(dep)) continue;
                    if (++count > 64) {
                        if (path) fprintf(stderr, "MIR generic expansion exceeds 64 instances on one path at %s\n",
                                          decl->name);
                        return false;
                    }
                }
            }
            mirAddBody(unit, decl)->dependency = !path || strcmp(sourceFile(dep), path) != 0;
        }
        /* Concrete targets can themselves construct new alternatives. Finish
         * these dependencies before generating any dispatch bodies. */
        if (!queueDynamic(&b, j)) return false;
    }
    /* A C helper may be referenced only by another C body. Collect these
     * declarations transitively before freezing the module. C never calls
     * an arbitrary Native implementation through an invented signature. */
    for (size_t k = 0; module && k < unit->declarations.len; k++) {
        const MirBoundary *c = mirDecl(unit, k)->boundary;
        if (!c || !c->body) continue;
        Source *source = *(Source **)vecAt(&sources, k);
        Builder b = {.arena = arena, .moduleIR = unit, .sources = &sources, .families = &families, .instance = source};
        for (size_t h = 0; h < module->funcs.len; h++) {
            FuncDef *helper = *(FuncDef **)vecAt(&module->funcs, h);
            if (!helper->cBody || (runner && !planIsStdlib(helper))) continue;
            const char *tag = arenaPrintf(arena, "extc_%s", cBodyBaseName(helper));
            if (strstr(c->body, tag)) resolveDecl(&b, helper, NULL);
        }
    }
    if (runner && !linkRequests(runner, unit, origins, jobs)) return false;
    unit->instructionCount = origins->lines.len;
    if (!mirVerify(unit)) return false;
    return runner || !resolveCallbacks(unit) || mirVerify(unit);
}

/** @brief Only build-time roots and their ordinary dependencies enter the runner. */
bool mirLowerRunner(Arena *arena, TypeTable *tt, Module *m, Ctx *ctx,
                    MirModule *unit, MirOrigins *origins) {
    mirInitModule(unit, arena);
    unit->providers = tt->providers;
    const char *path = ctx->path;
    unit->runnerSlots = (size_t)planCtCount();
    if (!unit->runnerSlots) return false;
    vecInit(&origins->files, arena, sizeof(const char *));
    vecInit(&origins->lines, arena, sizeof(int));
    Vec sources;
    vecInit(&sources, arena, sizeof(Source *));
    FuncDef *entry = astRunnerMain(arena, path ? path : "<build>");
    addSource(&sources, arena, tt, entry, NULL);
    return lowerBodies(arena, unit, origins, sources, path, m, ctx);
}

/** @brief Lower the checked module and concrete instances into typed MIR, keeping origins
 * separate from instructions. */
bool mirLowerProduct(Arena *arena, TypeTable *tt, Module *m, const char *path, MirModule *unit, MirOrigins *origins, bool rootsOnly) {
    mirInitModule(unit, arena);
    unit->providers = tt->providers;
    vecInit(&origins->files, arena, sizeof(const char *));
    vecInit(&origins->lines, arena, sizeof(int));
    Vec sources;
    vecInit(&sources, arena, sizeof(Source *));
    /* Assign ids before lowering calls, including forward and mutual calls. */
    for (size_t j = 0; j < m->funcs.len; j++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, j);
        if (f->isComptime || !f->body || !f->srcPath || !concreteFunction(f)) continue;
        /* C callers cannot appear in the extC call graph. */
        if (!f->isModuleEntry && !f->isExport && strcmp(f->srcPath, path) &&
            !(f->ctx && f->ctx->sdkLowered && sdkProof(tt,f))) continue;
        if (rootsOnly && !f->isModuleEntry && !f->isExport && strcmp(f->name, "main")) continue;
        addSource(&sources, arena, tt, f, NULL);
    }
    for (size_t j = 0; !rootsOnly && j < m->structs.len; j++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, j);
        if (sd->typeParams.len) continue;
        for (size_t k = 0; k < sd->methods.len; k++) {
            FuncDef *method = *(FuncDef **)vecAt(&sd->methods, k);
            const char *file = sourceFile(method);
            /* Queue a literal at its concrete lexical instance, including an unused one. */
            if (!method->isComptime && !anLamChecked(method) && method->body && concreteFunction(method) && file && !strcmp(file, path))
                addSource(&sources, arena, tt, method, NULL);
        }
    }
    return lowerBodies(arena, unit, origins, sources, path, m, NULL);
}
