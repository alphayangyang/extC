#include "mir.h"
#include "literal.h"
#include "origins.h"
#include <string.h>
#include <math.h>
#include <stdlib.h>

/** @brief Initialize an empty module and all of its identity tables in the supplied arena. */
void mirInitModule(MirModule *m, Arena *arena) {
    *m = (MirModule){.arena = arena};
    vecInit(&m->prologues, arena, sizeof(MirCText));
    vecInit(&m->modules, arena, sizeof(const char *));
    vecInit(&m->globals, arena, sizeof(MirGlobal));
    vecInit(&m->instances, arena, sizeof(MirInstance));
    vecInit(&m->declarations, arena, sizeof(MirDecl *));
    vecInit(&m->bodies, arena, sizeof(MirBody));
    vecInit(&m->calls, arena, sizeof(MirCallSite));
}

/** @brief Reserve matching declaration and instance IDs. The declaration has no body until one
 * is attached. */
MirDecl *mirAddDecl(MirModule *m, const char *name, MirDeclKind kind, MirAbi abi) {
    MirDecl *decl = arenaAllocZero(m->arena, sizeof *decl);
    *decl = (MirDecl){.id = m->declarations.len, .bodyId = SIZE_MAX,
                      .name = name, .kind = kind, .abi = abi};
    MirInstance *inst = vecPush(&m->instances);
    *inst = (MirInstance){.family = decl->id};
    vecInit(&inst->arguments, m->arena, sizeof(MirTypeId));
    vecInit(&decl->parameterTypes, m->arena, sizeof(MirTypeId));
    *(MirDecl **)vecPush(&m->declarations) = decl;
    return decl;
}

/** @brief Link a new body to its declaration and establish its initial region ancestry. */
MirBody *mirAddBody(MirModule *m, MirDecl *decl) {
    MirBodyId id = m->bodies.len;
    MirBody *body = vecPush(&m->bodies);
    *body = (MirBody){.id = id, .decl = decl, .root = MIR_ROOT_REGION};
    decl->bodyId = id;
    vecInit(&body->params, m->arena, sizeof(MirParam));
    vecInit(&body->blocks, m->arena, sizeof(MirBlock *));
    vecInit(&body->groups, m->arena, sizeof(MirGroup));
    vecInit(&body->parents, m->arena, sizeof(MirRegionId));
    *(MirRegionId *)vecPush(&body->parents) = MIR_CALLER_REGION;
    return body;
}

/** @brief Resolve execution semantics independently of physical storage. */
MirGroupKind mirGroup(MirBody *fn, MirRegionId scope) {
    for (size_t k = 0; k < fn->groups.len; k++) {
        const MirGroup *g = vecAt(&fn->groups, k);
        if (g->scope == scope) return g->kind;
    }
    return MIR_GROUP_NONE;
}

/** @brief Resolve the innermost lexical group of a particular kind. */
MirRegionId mirEnclosingGroup(MirBody *fn, MirRegionId scope, MirGroupKind kind) {
    while (scope && scope < fn->parents.len) {
        if (mirGroup(fn, scope) == kind) return scope;
        scope = *(MirRegionId *)vecAt(&fn->parents, scope);
    }
    return 0;
}

/** @brief Borrow the specialization record for a declaration ID, or NULL outside the instance
 * table. */
const MirInstance *mirInstance(MirModule *m, MirDeclId id) {
    return id < m->instances.len ? vecAt(&m->instances, id) : NULL;
}

/** @brief Resolve a module-local declaration ID without requiring a body. */
const MirDecl *mirDecl(MirModule *m, MirDeclId id) {
    return id < m->declarations.len ? *(MirDecl **)vecAt(&m->declarations, id) : NULL;
}

/** @brief Return a call record only when the opcode, index and instruction identity agree. */
const MirCallSite *mirCallSite(MirModule *m, const MirInst *i) {
    if (i->opcode != MIR_CALL || i->callId >= m->calls.len) return NULL;
    const MirCallSite *site = vecAt(&m->calls, i->callId);
    return site->uid == i->uid ? site : NULL;
}

/** @brief Return the body ID for a direct non-output call, or SIZE_MAX when no body is known. */
MirBodyId mirCallee(MirModule *m, const MirInst *i) {
    const MirCallSite *site = mirCallSite(m, i);
    if (!site || site->output || site->kind != MIR_CALL_DIRECT) return SIZE_MAX;
    const MirDecl *decl = mirDecl(m, site->declId);
    return decl ? decl->bodyId : SIZE_MAX;
}

/* Depth is not identity: two sibling blocks can both have level 2. */
/** @brief Resolve the planned depth on this scope's ancestor chain. Return SIZE_MAX for a
 * missing or unreachable level. */
size_t mirArenaOperand(MirBody *fn, MirOrigins *o, size_t scope, size_t uid) {
    if (scope >= fn->parents.len) return SIZE_MAX;
    int level = mirLevel(o, uid);
    if (level == MIR_HOME) return 0;
    if (level <= 0) return SIZE_MAX;
    size_t depth = 0;
    for (size_t s = scope; s; s = *(size_t *)vecAt(&fn->parents, s)) depth++;
    if (depth < (size_t)level) return SIZE_MAX;
    while (depth > (size_t)level) {
        scope = *(size_t *)vecAt(&fn->parents, scope);
        depth--;
    }
    return scope;
}

/* Distinct from legal field names. Indexing is a weak, whole-array
 * projection in the may analysis, even for a constant index. */
/** @brief Return a field or local key, a shared projection for indexed or indirect access, or
 * NULL for a global. */
const char *mirPlaceKey(const MirPlace *p) {
    if (p->kind == MP_GLOBAL) return NULL;
    if (p->kind == MP_DEREF) return "<slot>";
    if (p->kind == MP_INDEX) return "[*]";
    return p->key;
}

/** @brief Resolve an interned descriptor. ID zero and unknown IDs have no descriptor. */
const MirType *mirType(MirModule *unit, MirTypeId id) {
    return id && id < unit->types.len ? vecAt(&unit->types, id) : NULL;
}

/** @brief Never follow a reference to its referent's ownership facts. */
MirValueObligations mirValueObligations(MirModule *m, MirTypeId id) {
    if (!id || id >= m->obligations.len) return (MirValueObligations){0};
    return *(MirValueObligations *)vecAt(&m->obligations, id);
}

/** @brief Canonicalize a concrete type within a module. Zero is reserved for an unavailable
 * type. */
MirTypeId mirInternType(MirModule *unit, MirType desc) {
    if (desc.kind == MT_UNKNOWN || (desc.argCount && !desc.argIds)) return 0;
    if (!unit->types.len) {
        vecInit(&unit->types, unit->arena, sizeof(MirType));
        vecInit(&unit->obligations, unit->arena, sizeof(MirValueObligations));
        *(MirValueObligations *)vecPush(&unit->obligations) = (MirValueObligations){0};
        vecInit(&unit->enums, unit->arena, sizeof(MirEnum *));
        *(MirEnum **)vecPush(&unit->enums) = NULL;
        vecInit(&unit->records, unit->arena, sizeof(MirRecord));
        *(MirRecord *)vecPush(&unit->records) = (MirRecord){0};
        *(MirType *)vecPush(&unit->types) = (MirType){0};
    }
    for (size_t j = 1; j < unit->types.len; j++) {
        const MirType *t = mirType(unit, j);
        if (t->fixedLayout != desc.fixedLayout || t->kind != desc.kind || t->element != desc.element ||
            t->writable != desc.writable || t->nullable != desc.nullable ||
            t->length != desc.length || t->argCount != desc.argCount) continue;
        if (t->unaryOps != desc.unaryOps) continue;
        if (t->hiddenRepresentation != desc.hiddenRepresentation || t->allowed != desc.allowed || t->scalarParent != desc.scalarParent) continue;
        if (t->nominal != desc.nominal &&
            (!t->nominal || !desc.nominal || strcmp(t->nominal, desc.nominal))) continue;
        if (t->name != desc.name && (!t->name || !desc.name || strcmp(t->name, desc.name))) continue;
        if (!desc.argCount || !memcmp(t->argIds, desc.argIds, desc.argCount * sizeof *desc.argIds)) return j;
    }
    if (desc.argCount) {
        size_t bytes = desc.argCount * sizeof *desc.argIds;
        desc.argIds = memcpy(arenaAlloc(unit->arena, bytes), desc.argIds, bytes);
    }
    *(MirEnum **)vecPush(&unit->enums) = NULL;
    *(MirRecord *)vecPush(&unit->records) = (MirRecord){0};
    *(MirType *)vecPush(&unit->types) = desc;
    *(MirValueObligations *)vecPush(&unit->obligations) = (MirValueObligations){0};
    size_t id = unit->types.len - 1;
    if (desc.kind == MT_DYNAMIC || desc.kind == MT_ANY || desc.kind == MT_COROUTINE) {
        /* The descriptor has a stable borrowed shape before discovery of the
         * first concrete type, including when embedded in a record or enum. */
        MirVariant *empty = arenaAllocZero(unit->arena, sizeof *empty);
        empty->name = "$empty";
        MirEnum *layout = arenaAlloc(unit->arena, sizeof *layout);
        *layout = (MirEnum){.count = 1, .variants = empty, .tagOnly = true,
                            .hasRefs = true, .canDefault = true};
        *(MirEnum **)vecAt(&unit->enums, id) = layout;
    }
    return id;
}

/** @brief Return the specialized variant table, or NULL for an opaque enum. */
const MirEnum *mirEnum(MirModule *m, MirTypeId id) {
    return id && id < m->enums.len ? *(MirEnum **)vecAt(&m->enums, id) : NULL;
}

/** @brief Grow the closed set of alternatives during dependency discovery.
 * Each tag carries a typed address. No unchecked pointer cast is needed. */
size_t mirDynamicCase(MirModule *m, MirTypeId family, MirTypeId payload) {
    const MirType *owner = mirType(m, family);
    const MirType *t = mirType(m, payload);
    if (!owner || (owner->kind != MT_DYNAMIC && owner->kind != MT_ANY && owner->kind != MT_COROUTINE) || !t ||
        (mirValueObligations(m, payload).effective & MIR_VALUE_RESOURCE) ||
        (mirShape(m, payload) == MIR_OPAQUE && !mirIsView(t))) return 0;
    MirEnum *layout = *(MirEnum **)vecAt(&m->enums, family);
    for (size_t k = 1; k < layout->count; k++)
        if (mirType(m, layout->variants[k].payloadTypes[0])->element == payload) return k;
    size_t tag = layout->count;
    /* Capacity doubles at powers of two. The tag and member metadata are stable. */
    if (!(tag & (tag - 1))) {
        size_t bytes = tag * sizeof(MirVariant);
        layout->variants = memcpy(arenaAlloc(m->arena, bytes * 2), layout->variants, bytes);
    }
    MirTypeId *pointer = arenaAlloc(m->arena, sizeof *pointer);
    *pointer = mirInternType(m, (MirType){.kind = MT_REF, .element = payload, .writable = true});
    const char **keys = arenaAlloc(m->arena, sizeof *keys);
    *keys = arenaPrintf(m->arena, "$T%zu.T%zu[0]", family, payload);
    ((MirVariant *)layout->variants)[tag] = (MirVariant){arenaPrintf(m->arena, "T%zu", payload), 1, pointer, keys};
    layout->count++;
    layout->tagOnly = false;
    return tag;
}

/** @brief Resolve a variant within one nominal enum. */
size_t mirVariantIndex(const MirEnum *layout, const char *name) {
    if (layout && name)
        for (size_t k = 0; k < layout->count; k++)
            if (!strcmp(layout->variants[k].name, name)) return k;
    return SIZE_MAX;
}

/** @brief Find an addressable one-field alternative, using the same path as borrow tracking. */
size_t mirPayloadMember(const MirEnum *layout, const char *key) {
    for (size_t k = 0; layout && key && k < layout->count; k++) {
        const MirVariant *v = &layout->variants[k];
        if (v->count == 1 && !strcmp(v->refKeys ? v->refKeys[0] : v->name, key)) return k;
    }
    return SIZE_MAX;
}

/** @brief Identify enums with reference members without treating them as records. */
bool mirEnumRefs(MirModule *m, MirTypeId id) {
    const MirEnum *layout = mirEnum(m, id);
    return layout && (layout->hasRefs || layout->hasViews);
}

/** @brief Reference positions of a verified constructor or projection. */
const char *const *mirPayloadKeys(MirModule *m, const MirInst *i) {
    MirTypeId id = i->typeId;
    if (i->opcode == MIR_PAYLOAD) id = (*(MirInst **)i->inputs.data)->typeId;
    else if (i->opcode != MIR_VARIANT) return NULL;
    const MirEnum *layout = mirEnum(m, id);
    if (!layout || (!layout->hasRefs && !layout->hasViews)) return NULL;
    size_t tag = mirVariantIndex(layout, i->name);
    return tag == SIZE_MAX ? NULL : layout->variants[tag].refKeys;
}

/** @brief A nested view keeps its element layout when mutability changes. */
static bool compatibleViews(MirModule *m, MirTypeId dst, MirTypeId src, bool permissions) {
    while (dst != src) {
        const MirType *a = mirType(m, dst), *b = mirType(m, src);
        if (!mirIsView(a) || !mirIsView(b) || a->kind != b->kind ||
            (permissions && a->writable && !b->writable)) return false;
        if (a->element >= dst || b->element >= src) return false;
        dst = a->element;
        src = b->element;
    }
    return dst && mirType(m, dst);
}

/** @brief Compare physical view layouts without granting write permission. */
bool mirSameViewLayout(MirModule *m, MirTypeId x, MirTypeId y) {
    return mirIsView(mirType(m, x)) && compatibleViews(m, x, y, false);
}

/** @brief Check a directional view conversion including the mutability of its elements. */
bool mirViewAccepts(MirModule *m, MirTypeId dst, MirTypeId src) {
    return mirIsView(mirType(m, dst)) && compatibleViews(m, dst, src, true);
}

/** @brief Payload conversion may drop write permission or widen nullability. */
bool mirPayloadAccepts(MirModule *m, MirTypeId dst, MirTypeId src) {
    if (dst == src) return true;
    const MirType *to = mirType(m, dst), *from = mirType(m, src);
    if (mirIsView(to)) return mirViewAccepts(m, dst, src);
    return to && from && to->kind == from->kind && to->kind == MT_REF &&
           (!to->writable || from->writable) && (!from->nullable || to->nullable) && to->element == from->element;
}

/** @brief Validate the supported payload types before publishing a layout. */
static bool validEnum(MirModule *m, const MirEnum *layout, bool declaring) {
    if (!layout->count || !layout->variants) return false;
    bool tagOnly = true;
    for (size_t j = 0; j < layout->count; j++) {
        const MirVariant *v = &layout->variants[j];
        if (!v->name || mirVariantIndex(layout, v->name) != j || (v->count && !v->payloadTypes)) return false;
        if (v->count) tagOnly = false;
        for (size_t k = 0; k < v->count; k++) {
            const MirType *t = mirType(m, v->payloadTypes[k]);
            if (!t || (t->kind != MT_BUILTIN &&
                       !(mirIsView(t) && mirViewElement(m, t->element)) &&
                       !((t->kind == MT_RECORD || t->kind == MT_ARRAY || mirEnum(m, v->payloadTypes[k])) &&
                         mirShape(m, v->payloadTypes[k]) != MIR_OPAQUE &&
                         !(mirValueObligations(m, v->payloadTypes[k]).effective & MIR_VALUE_DROP)) &&
                       t->kind != MT_FUNCTION &&
                       !(t->kind == MT_REF &&
                         (mirShape(m, t->element) != MIR_OPAQUE || mirIsView(mirType(m, t->element)) ||
                          /* Only a reference may name an unfinished declaration.
                           * Final module validation requires its complete layout. */
                          (declaring && mirType(m, t->element) &&
                            (mirType(m, t->element)->kind == MT_ENUM || mirType(m, t->element)->kind == MT_RECORD)) ||
                          (mirType(m, t->element) && mirType(m, t->element)->kind == MT_VOID)))))
                return false;
        }
    }
    return tagOnly == layout->tagOnly;
}

/** @brief Own a copy of variant metadata independently of frontend storage. */
bool mirDefineEnum(MirModule *m, MirTypeId id, const MirVariant *variants, size_t count) {
    const MirType *t = mirType(m, id);
    if (!t || t->kind != MT_ENUM || mirEnum(m, id) || !variants || !count) return false;
    MirEnum layout = {.count = count, .variants = variants, .tagOnly = true, .canDefault = true};
    for (size_t j = 0; j < count; j++) if (variants[j].count) layout.tagOnly = false;
    if (!validEnum(m, &layout, true)) return false;
    unsigned obligations = 0;
    MirVariant *copy = arenaAlloc(m->arena, count * sizeof *copy);
    for (size_t j = 0; j < count; j++) {
        copy[j] = variants[j];
        size_t bytes = copy[j].count * sizeof(MirTypeId);
        if (bytes) copy[j].payloadTypes = memcpy(arenaAlloc(m->arena, bytes), variants[j].payloadTypes, bytes);
        const char **keys = NULL;
        for (size_t k = 0; k < copy[j].count; k++) {
            const MirType *field = mirType(m, copy[j].payloadTypes[k]);
            unsigned flags = mirValueObligations(m, copy[j].payloadTypes[k]).effective;
            obligations |= flags & (MIR_VALUE_RESOURCE | MIR_VALUE_SWAP | MIR_VALUE_DEFER);
            if (!j) obligations |= flags & MIR_VALUE_EMPTY;
            if (mirIsView(field)) layout.hasViews = true;
            else if (field->kind == MT_REF || mirBorrowedAggregate(m, copy[j].payloadTypes[k]))
                layout.hasRefs = true;
            else continue;
            if (!keys) keys = arenaAllocZero(m->arena, copy[j].count * sizeof *keys);
            keys[k] = arenaPrintf(m->arena, "$T%zu.%s[%zu]", id, copy[j].name, k);
        }
        copy[j].refKeys = keys;
    }
    /* A tag change exchanges complete alternatives. Only the first variant
     * is constructed by default, so inactive payloads must not add hooks. */
    MirValueObligations *facts = vecAt(&m->obligations, id);
    facts->effective |= obligations;
    /* By-value payloads already have complete layouts. Reduce the active
     * ones once, even if the same type occurs in many branches of a DAG. */
    for (size_t k = 0; k < copy[0].count; ++k) {
        MirTypeId member = copy[0].payloadTypes[k];
        layout.needsInit |= mirNeedsInit(m, member);
        layout.canDefault &= mirDefaultOperation(m, member) != MIR_UNKNOWN;
        /* A resource alternative requires an agreed replacement for every
         * compound payload, even if its raw storage admits zero. */
        if ((facts->effective & MIR_VALUE_RESOURCE) && mirType(m, member)->kind != MT_BUILTIN &&
            !(mirValueObligations(m, member).declared & MIR_VALUE_EMPTY))
            layout.canDefault = false;
    }
    /* A partially specified variant has no active payload yet. Its tag
     * and every payload are installed by the same whole-value write. */
    if (layout.needsInit && !layout.canDefault && !(facts->effective & MIR_VALUE_RESOURCE))
        facts->effective &= ~MIR_VALUE_EMPTY;
    MirEnum *owned = arenaAlloc(m->arena, sizeof *owned);
    layout.variants = copy;
    *owned = layout;
    *(MirEnum **)vecAt(&m->enums, id) = owned;
    return true;
}

/** @brief Return the concrete protocol argument of an opaque handle. */
MirTypeId mirHandleElement(MirModule *m, MirTypeId id, MirExecutionRole role) {
    const MirType *t = mirType(m, id);
    const MirRecord *r = mirRecord(m, id);
    return r && r->role == role && t && t->argCount == 1 && t->argIds ? t->argIds[0] : 0;
}

/** @brief Find the concrete record layout associated with the type ID, if defined. */
const MirRecord *mirRecord(MirModule *m, MirTypeId id) {
    if (!id || id >= m->records.len) return NULL;
    const MirRecord *r = vecAt(&m->records, id);
    return r->fields ? r : NULL;
}

/** @brief Return the ordinal of a declared field. A missing name or record yields SIZE_MAX. */
size_t mirFieldIndex(const MirRecord *r, const char *key) {
    if (r && key)
        for (size_t k = 0; k < r->count; k++)
            if (!strcmp(r->fields[k].name, key)) return k;
    return SIZE_MAX;
}

/** @brief Identify a linked record without admitting it to by-value aggregate flow. */
const MirField *mirChainField(MirModule *m, MirTypeId id) {
    const MirRecord *r = mirRecord(m, id);
    const MirField *link = NULL;
    if (!r) return NULL;
    for (size_t k = 0; k < r->count; k++) {
        const MirField *field = &r->fields[k];
        const MirType *t = mirType(m, field->type);
        if (t->kind == MT_BUILTIN) continue;
        if (link || t->kind != MT_REF || !t->nullable || t->writable || t->element != id)
            return NULL;
        link = field;
    }
    return link;
}

/** @brief Classify value storage and embedded borrows without following pointers. */
MirShape mirShape(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    bool array = t && t->kind == MT_ARRAY;
    while (t && t->kind == MT_ARRAY) {
        if (t->length <= 0 || t->element >= id) return MIR_OPAQUE;
        id = t->element;
        t = mirType(m, id);
    }
    if (t && (t->kind == MT_BUILTIN || t->kind == MT_FUNCTION)) return MIR_PLAIN;
    const MirEnum *layout = mirEnum(m, id);
    if (layout) return layout->hasRefs || layout->hasViews ? MIR_REFS : MIR_PLAIN;
    if (array && (mirIsView(t) || (t && t->kind == MT_REF))) return MIR_REFS;
    const MirRecord *r = mirRecord(m, id);
    return r ? r->shape : MIR_OPAQUE;
}

/** @brief Nullable slots default to null independently of the target layout. */
static bool nullableReference(MirModule *m, const MirType *t) {
    return t && t->kind == MT_REF && t->nullable && (mirType(m, t->element) != NULL);
}

/** @brief Check that a nonempty fixed array can be zero-initialized without bypassing any
 * element obligations. */
bool mirZeroArray(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (!t || t->kind != MT_ARRAY || t->length <= 0 || mirNeedsInit(m, id)) return false;
    /* A fixed array of zeroable records can contain nullable references.
     * Never replace a resource protocol or required initializer with zeros. */
    const MirType *item = mirType(m, t->element);
    if (item && t->element < id && mirShape(m, id) == MIR_REFS &&
        !(mirValueObligations(m, id).effective & (MIR_VALUE_RESOURCE | MIR_VALUE_EMPTY)) &&
        (mirZeroRecord(m, t->element) || (item->kind == MT_ARRAY && mirZeroArray(m, t->element))))
        return true;
    const MirEnum *layout = mirEnum(m, t->element);
    return mirShape(m, id) == MIR_PLAIN || nullableReference(m, mirType(m, t->element)) ||
           (layout && layout->count && !layout->variants[0].count);
}

/** @brief Values whose copies keep references to separate backing storage. */
bool mirBorrowedAggregate(MirModule *m, MirTypeId id) {
    return mirShape(m, id) == MIR_REFS || mirEnumRefs(m, id);
}

/** @brief Check the concrete layout, including generic instances. */
bool mirNeedsInit(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (!t) return true;
    if (t->kind == MT_REF) return !t->nullable;
    if (t->kind == MT_BUILTIN && t->allowed)
        return !t->name || !keysAcceptBits(t->allowed, 0, mirPackedWidth(m, id), *t->name == 'i');
    if (t->kind == MT_FUNCTION || mirIsView(t)) return true;
    if (t->kind == MT_ARRAY) return t->element >= id || mirNeedsInit(m, t->element);
    const MirRecord *r = mirRecord(m, id);
    if (r) return r->needsInit;
    const MirEnum *e = mirEnum(m, id);
    return e && e->needsInit;
}

/** @brief Require legal zero initialization for every nested member. */
bool mirZeroRecord(MirModule *m, MirTypeId id) {
    const MirRecord *r = mirRecord(m, id);
    return r && r->rawZero;
}

/** @brief Select a representation for an empty value independently of mobility. */
MirOp mirDefaultOperation(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (!t) return MIR_UNKNOWN;
    if (t->kind == MT_RECORD && (mirValueObligations(m, id).declared & MIR_VALUE_EMPTY))
        return MIR_CALL;
    if (t->kind == MT_REF && t->nullable) return MIR_NULL;
    if (t->kind == MT_BUILTIN && t->name) {
        if (t->allowed && mirNeedsInit(m, id)) return MIR_UNKNOWN;
        if (!strcmp(t->name, "bool")) return MIR_BOOL;
        if (!strcmp(t->name, "f32") || !strcmp(t->name, "f64")) return MIR_FLOAT;
        static const char *const integers[] = {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64"};
        for (size_t j = 0; j < sizeof integers / sizeof *integers; j++)
            if (!strcmp(t->name, integers[j])) return MIR_INT;
    }
    const MirEnum *layout = mirEnum(m, id);
    if (layout) return layout->canDefault ? MIR_VARIANT : MIR_UNKNOWN;
    if (t->kind == MT_ARRAY && t->length > 0 && t->element < id) {
        if (mirDefaultOperation(m, t->element) != MIR_UNKNOWN) return MIR_AGGREGATE;
        if (!(mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE) && mirZeroArray(m, id))
            return MIR_AGGREGATE;
    }
    const MirRecord *record = mirRecord(m, id);
    return record && record->canDefault ? MIR_AGGREGATE : MIR_UNKNOWN;
}

/** @brief Test the initial state of a cell in a counted allocation. */
static bool arrayDefault(MirModule *m, MirTypeId id);

/** @brief Complete a nominal layout after reserving its recursive identity. */
bool mirDefineRecord(MirModule *m, MirTypeId id, const MirField *fields, size_t count) {
    const MirType *t = mirType(m, id);
    if (!t || t->kind != MT_RECORD || mirRecord(m, id) || (count && !fields)) return false;
    MirShape shape = MIR_PLAIN;
    bool needsInit = false, rawZero = true, canDefault = true, cellDefault = true;
    for (size_t j = 0; j < count; j++) {
        const MirRecord prefix = {.count = j, .fields = fields, .shape = shape};
        const MirField *f = &fields[j];
        const MirType *field = mirType(m, f->type);
        if (!f->name || !field || mirFieldIndex(&prefix, f->name) != SIZE_MAX) return false;
        MirTypeId value = f->type;
        while (mirType(m, value) && mirType(m, value)->kind == MT_ARRAY) {
            MirTypeId element = mirType(m, value)->element;
            if (element >= value) return false;
            value = element;
        }
        if (value == id) return false;
        needsInit |= mirNeedsInit(m, f->type);
        const MirEnum *layout = mirEnum(m, f->type);
        if ((field->kind == MT_RECORD && !mirZeroRecord(m, f->type)) ||
            (layout && layout->variants[0].count)) rawZero = false;
        canDefault &= mirDefaultOperation(m, f->type) != MIR_UNKNOWN;
        cellDefault &= arrayDefault(m, f->type);
        if ((field->kind == MT_REF && field->element) ||
            (mirIsView(field) && mirViewElement(m, field->element)) || mirBorrowedAggregate(m, f->type)) {
            if (shape == MIR_PLAIN) shape = MIR_REFS;
        } else if (mirShape(m, f->type) != MIR_PLAIN) shape = MIR_OPAQUE;
    }
    size_t bytes = count * sizeof *fields;
    /* Keep a non-null identity even for a zero-field record. */
    MirField *copy = arenaAlloc(m->arena, bytes ? bytes : sizeof *copy);
    if (bytes) memcpy(copy, fields, bytes);
    rawZero = rawZero && !needsInit && shape != MIR_OPAQUE;
    *(MirRecord *)vecAt(&m->records, id) = (MirRecord){
        .count = count, .fields = copy, .shape = shape, .needsInit = needsInit, .rawZero = rawZero,
        .canDefault = shape != MIR_OPAQUE && (canDefault || rawZero),
        .arrayDefault = shape != MIR_OPAQUE && cellDefault
    };
    return true;
}

/** @brief An empty first variant separates capacity from a live resource.
 * A typed cleanup procedure handles all nested active members. */
MirTypeId mirSlotPayload(MirModule *m, MirTypeId id) {
    const MirEnum *e = mirEnum(m, id);
    if (!e || e->count != 2 || e->variants[0].count || e->variants[1].count != 1 ||
        !e->variants[1].payloadTypes) return 0;
    MirTypeId item = e->variants[1].payloadTypes[0];
    if (mirShape(m, item) == MIR_OPAQUE || !(mirValueObligations(m, item).effective & MIR_VALUE_RELEASE))
        return 0;
    return item;
}

/** @brief External cells separate vacancy from their payload, even when
 * that payload is a legal empty variant. */
bool mirManagedElement(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    return (mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE) != 0 ||
           (t && t->kind == MT_REF && !t->nullable);
}

/** @brief A view can borrow typed values without promising a zero initializer. */
bool mirViewElement(MirModule *m, MirTypeId id) {
    /* Exclusivity restricts value transfers, not the existence of addressable
     * elements. The allocation checks the legal default independently. */
    if (mirValueObligations(m, id).effective & MIR_VALUE_RELEASE)
        return mirSlotPayload(m, id) || mirShape(m, id) != MIR_OPAQUE;
    const MirEnum *e = mirEnum(m, id);
    const MirType *item = mirType(m, id);
    return mirShape(m, id) != MIR_OPAQUE || mirIsView(item) || (item && item->kind == MT_REF && mirType(m, item->element)) ||
           (e && !e->variants[0].count);
}

/** @brief Zero initialization of an element creates empty view descriptors,
 * never a live non-null reference or a fabricated resource. */
static bool arrayDefault(MirModule *m, MirTypeId id) {
    if (mirSlotPayload(m, id)) return true;
    const MirType *t = mirType(m, id);
    if (!t || mirValueObligations(m, id).effective & MIR_VALUE_RELEASE) return false;
    if (t->kind == MT_ARRAY) return t->element < id && arrayDefault(m, t->element);
    if (t->kind == MT_REF) return t->nullable;
    if (t->kind == MT_RECORD) {
        const MirRecord *r = mirRecord(m, id);
        return r && r->arrayDefault;
    }
    const MirEnum *e = mirEnum(m, id);
    /* A plain, structurally zeroable payload needs no per-element work.
     * For borrowed or resource families keep the stricter tag-zero rule. */
    if (e && e->canDefault && !e->needsInit && !e->hasRefs && !e->hasViews &&
        !(mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE)) return true;
    if (e && e->count) {
        const MirVariant *first = &e->variants[0];
        for (size_t k = 0; k < first->count; ++k) {
            const MirType *field = mirType(m, first->payloadTypes[k]);
            if (!field || field->kind != MT_BUILTIN) return false;
        }
        return true;
    }
    return t->kind == MT_BUILTIN || mirIsView(t);
}

/* An unfilled required reference is represented by a null cell, never
 * exposed as a language value. Only direct fields can be initialized
 * independently. Nested values must still have a legal default. */
/** @brief Recognize required references and data records whose non-null fields can be checked
 * individually at initialization. */
bool mirCheckedElement(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (!t) return false;
    if (t->kind == MT_REF) return !t->nullable;
    if (t->kind != MT_RECORD) return false;
    const MirRecord *r = mirRecord(m, id);
    if (!r || r->role != MIR_ROLE_DATA || r->shape == MIR_OPAQUE ||
        (mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE)) return false;
    bool required = false;
    for (size_t k = 0; k < r->count; ++k) {
        MirTypeId field = r->fields[k].type;
        const MirType *f = mirType(m, field);
        if (f && f->kind == MT_REF && !f->nullable) required = true;
        else if (!arrayDefault(m, field) && (!(mirValueObligations(m, field).effective & MIR_VALUE_EMPTY) ||
                 mirDefaultOperation(m, field) == MIR_UNKNOWN)) return false;
    }
    return required;
}


/** @brief Verify that a writable view can be allocated with this integer count type and element
 * initialization policy. */
bool mirArrayAllocation(MirModule *m, MirTypeId result, MirTypeId count) {
    const MirType *view = mirType(m, result), *n = mirType(m, count);
    if (!mirIsView(view) || !view->writable || !n || n->kind != MT_BUILTIN || !n->name ||
        !mirViewElement(m, view->element)) return false;
    /* A typed element constructor can supply a value even when raw zero
     * cannot. Dynamic cleanup still needs a separately tracked slot. */
    unsigned flags = mirValueObligations(m, view->element).effective;
    if (flags & MIR_VALUE_EMPTY) {
        if ((flags & (MIR_VALUE_DROP | MIR_VALUE_RELEASE)) ||
            (mirDefaultOperation(m, view->element) == MIR_UNKNOWN && !mirCheckedElement(m, view->element)))
            return false;
    } else if (!arrayDefault(m, view->element) && !mirCheckedElement(m, view->element))
        return false;
    const char *width = n->name + 1;
    return (n->name[0] == 'i' || n->name[0] == 'u') &&
           (!strcmp(width, "8") || !strcmp(width, "16") || !strcmp(width, "32") || !strcmp(width, "64"));
}

/** @brief Recognize typed slices and byte views, tolerating an absent descriptor. */
bool mirIsView(const MirType *type) {
    return type && (type->kind == MT_VIEW || type->kind == MT_BYTES);
}

/** @brief Recognize the instruction family handled by scalar validation, including tag tests
 * and payload extraction. */
bool mirIsScalarOp(MirOp op) {
    return op == MIR_SCALAR || op == MIR_VARIANT || op == MIR_IS_VARIANT || op == MIR_PAYLOAD ||
           (op >= MIR_INT && op <= MIR_CAST && op != MIR_STRING);
}

/** @brief Check construction, discrimination and checked projection against the same layout. */
static bool verifyVariant(MirModule *m, MirInst *i) {
    MirInst **args = (MirInst **)i->inputs.data;
    if (i->isRef || (i->opcode != MIR_VARIANT && i->inputs.len != 1)) return false;
    const MirEnum *layout = mirEnum(m, i->opcode == MIR_VARIANT ? i->typeId : args[0]->typeId);
    size_t tag = mirVariantIndex(layout, i->name);
    if (tag == SIZE_MAX) return false;
    const MirVariant *v = &layout->variants[tag];
    if (i->opcode == MIR_VARIANT) {
        if (i->inputs.len != v->count) return false;
        const MirType *family = mirType(m, i->typeId);
        if (tag && (family->kind == MT_DYNAMIC || family->kind == MT_ANY || family->kind == MT_COROUTINE) &&
            (v->count != 1 || args[0]->opcode != MIR_ALLOC || args[0]->data.payload != i->typeId))
            return false;
        for (size_t k = 0; k < v->count; k++)
            if (!mirPayloadAccepts(m, v->payloadTypes[k], args[k]->typeId)) return false;
        return true;
    }
    if (i->opcode == MIR_PAYLOAD)
        return i->data.payloadIndex < v->count && i->typeId == v->payloadTypes[i->data.payloadIndex];
    const MirType *t = mirType(m, i->typeId);
    return t && t->kind == MT_BUILTIN && t->name && !strcmp(t->name, "bool");
}

/** @brief Accept an optional zero type ID or a concrete entry from this module. */
static bool validType(MirModule *m, MirTypeId id) {
    return !id || mirType(m, id);
}

/** @brief A never result may occur only on a terminating native call. */
static bool isNever(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    return t && t->kind == MT_NEVER;
}

/** @brief Verify the block pointer and its index against the owning body's table. */
static bool member(MirBody *fn, MirBlock *p) {
    return p && p->id < fn->blocks.len && *(MirBlock **)vecAt(&fn->blocks, p->id) == p;
}

/** @brief Check that a usable value precedes its consumer in the same block. */
static bool defined(MirBlock *p, MirInst *i, size_t before) {
    return i && i->opcode != MIR_FORMAT && i->opcode != MIR_RESERVE && i->id < before && *(MirInst **)vecAt(&p->code, i->id) == i;
}

/** @brief Validate the operand types and shape of a local, global or projected memory
 * operation. */
static bool verifyPlace(MirModule *m, MirBody *fn, MirBlock *b, MirInst *i) {
    MirPlace *p = &i->place;
    if (i->opcode == MIR_RESERVE) {
        const MirRecord *r = mirRecord(m, i->typeId);
        const MirType *t = mirType(m, i->typeId);
        size_t parts = r ? r->count : (t && t->kind == MT_ARRAY ? 1 : 0);
        if (i->data.required ? (!parts || i->data.requiredCount != parts) : i->data.requiredCount != 0)
            return false;
        return i->declaration && !i->name && p->kind == MP_LOCAL &&
               p->key && !p->base && !p->subscript && mirType(m, i->typeId);
    }
    if (i->opcode != MIR_LOAD && i->opcode != MIR_STORE && i->opcode != MIR_ADDR)
        return p->kind == MP_NONE && !p->key && !p->base && !p->subscript;
    if (i->name || (i->declaration && (i->opcode != MIR_STORE || p->kind != MP_LOCAL))) return false;
    if (i->opcode == MIR_ADDR) {
        const MirType *t = mirType(m, i->typeId);
        if (!t || t->kind != MT_REF) return false;
    }
    if (p->kind == MP_GLOBAL) {
        if (p->globalId >= m->globals.len || p->base || p->subscript)
            return false;
        const MirGlobal *g = vecAt(&m->globals, p->globalId);
        if (g->owner != SIZE_MAX && g->owner != fn->id) return false;
        if (i->opcode == MIR_ADDR) {
            const MirType *ref = mirType(m, i->typeId);
            return ref->element == g->typeId && (!ref->writable || g->writable);
        }
        return i->typeId == g->typeId && (i->opcode != MIR_STORE || g->writable);
    }
    if (p->kind == MP_LOCAL) return p->key && !p->base && !p->subscript;
    if (!defined(b, p->base, i->id)) return false;
    const MirType *t = mirType(m, p->base->typeId);
    if (p->kind == MP_FIELD) {
        if (!p->key || p->subscript) return false;
        MirTypeId id = t && t->kind == MT_REF ? t->element : p->base->typeId;
        const MirEnum *e = mirEnum(m, id);
        if (e) {
            size_t tag = mirPayloadMember(e, p->key);
            MirTypeId target = i->opcode == MIR_ADDR ? mirType(m, i->typeId)->element : i->typeId;
            return tag != SIZE_MAX && target == e->variants[tag].payloadTypes[0];
        }
        const MirRecord *record = mirRecord(m, id);
        /* Other projections include closure captures and synthetic
         * members of types for which no record has been defined. */
        return !record || mirFieldIndex(record, p->key) != SIZE_MAX;
    }
    if (p->kind == MP_DEREF) return !p->key && !p->subscript && t && t->kind == MT_REF;
    if (p->kind != MP_INDEX || p->key || !defined(b, p->subscript, i->id)) return false;
    if (t && t->kind == MT_REF) t = mirType(m, t->element);
    if (mirIsView(t) && mirSlotPayload(m, t->element) && i->opcode == MIR_ADDR) return false;
    if (mirIsView(t) && !t->writable &&
        (i->opcode == MIR_STORE || (i->opcode == MIR_ADDR && mirType(m, i->typeId)->writable)))
        return false;
    return t && (t->kind == MT_ARRAY || mirIsView(t));
}

/** @brief Scalars with a complete, pointer-free target representation. */
static bool scalarType(const MirType *t) {
    if (!t || t->kind != MT_BUILTIN || !t->name) return false;
    if (!strcmp(t->name, "bool") || !strcmp(t->name, "f32") || !strcmp(t->name, "f64")) return true;
    const char *w = t->name + 1;
    return (*t->name == 'i' || *t->name == 'u') &&
           (!strcmp(w, "8") || !strcmp(w, "16") || !strcmp(w, "32") || !strcmp(w, "64"));
}

/** @brief Width after scalarType has validated the spelling. */
static int scalarWidth(const char *name) {
    if (name[0] == 'b') return 1;
    if (name[1] == '8') return 8;
    return 10 * (name[1] - '0') + name[2] - '0';
}

/** @brief A nominal change of type preserves every bit of the operand. */
bool mirNominalCast(MirModule *m, const MirInst *i) {
    if (i->opcode != MIR_CAST || i->data.checkedCast || i->inputs.len != 1) return false;
    const MirInst *v = *(MirInst **)i->inputs.data;
    const MirType *to = mirType(m, i->typeId), *from = v ? mirType(m, v->typeId) : NULL;
    return i->data.nominalBoundary && scalarType(to) && scalarType(from) && (to->nominal || from->nominal) &&
           (to->scalarParent == v->typeId || from->scalarParent == i->typeId || i->typeId == v->typeId) &&
           !strcmp(to->name, from->name);
}

/** @brief Permit lossless widening and already checked literal adaptation. */
bool mirScalarAccepts(MirModule *m, MirTypeId to, const MirInst *value) {
    const MirType *dst = mirType(m, to), *src = mirType(m, value->typeId);
    if (!scalarType(dst) || !scalarType(src)) return false;
    if (to == value->typeId) return true;
    if (dst->nominal || src->nominal) return false;
    char d = dst->name[0], s = src->name[0];
    if (d == 'b' || s == 'b') return false;
    int width = scalarWidth(dst->name), from = scalarWidth(src->name);
    if (s == 'f') return d == 'f' && (width >= from || value->opcode == MIR_FLOAT);
    if (d == 'f') {
        int precision = width == 32 ? 24 : 53;
        if (from <= precision) return true;
        if (value->opcode != MIR_INT) return false;
        uint64_t n = (uint64_t)value->data.integer;
        if (s == 'i' && value->data.integer < 0) n = 0 - n;
        return literalExactFloat(n, precision);
    }
    if (width > from && (d == 'i' || s == 'u')) return true;
    /* Positive literals above INT32_MAX are lowered as i64. Check the
     * destination range without permitting implicit casts of variables. */
    if (value->opcode != MIR_INT || s != 'i' || (from != 32 && from != 64)) return false;
    int64_t n = value->data.integer;
    if (from == 32 && (n < INT32_MIN || n > INT32_MAX)) return false;
    if (width == 64) return d == 'i' || n >= 0;
    if (d == 'u') return n >= 0 && n < (INT64_C(1) << width);
    int64_t limit = INT64_C(1) << (width - 1);
    return -limit <= n && n < limit;
}

/** @brief Shared type check for stores, specialized operands and call results. */
bool mirAssignable(MirModule *m, MirTypeId to, const MirInst *value) {
    MirTypeId from = value->typeId;
    if (to == from) return true;
    const MirType *dst = mirType(m, to), *src = mirType(m, from);
    if (!dst || !src) return false;
    if (mirIsView(dst)) return mirViewAccepts(m, to, from);
    if (dst->kind == MT_REF && src->kind == MT_REF)
        return (dst->element == src->element ||
                (mirType(m, dst->element) && mirType(m, dst->element)->kind == MT_VOID) ||
                (!dst->writable && mirViewAccepts(m, dst->element, src->element))) &&
               (!dst->writable || src->writable) && (dst->nullable || !src->nullable);
    return mirScalarAccepts(m, to, value);
}

/** @brief The C boundary permits explicit pointer erasure, without changing
 * the lifetime of the pointee. Other arguments follow checked value conversions. */
bool mirCArgument(MirModule *m, MirTypeId to, const MirInst *v) {
    if (mirAssignable(m, to, v)) return true;
    const MirType *a = mirType(m, to), *b = mirType(m, v->typeId);
    if (!a || !b || a->kind != MT_REF || b->kind != MT_REF || (a->writable && !b->writable) ||
        (!a->nullable && b->nullable)) return false;
    const MirType *dst = mirType(m, a->element), *src = mirType(m, b->element);
    return dst && src && (dst->kind == MT_VOID || src->kind == MT_VOID);
}

/** @brief Concrete argument transfers an obligation to the receiver. */
bool mirReceives(MirModule *m, const MirDecl *d, size_t k) {
    if (!d || k >= d->parameterTypes.len) return false;
    if (!(d->primitive == PRIM_PUT && k == 2) && !(d->incomingBindings && d->incomingBindings[k])) return false;
    MirTypeId type = ((const MirTypeId *)d->parameterTypes.data)[k];
    return (mirValueObligations(m, type).effective & MIR_VALUE_RESOURCE) != 0;
}

/** @brief A validated element or backing operation has no implicit Native body. */
Primitive mirMemoryOp(MirModule *m, const MirInst *call) {
    const MirCallSite *site = mirCallSite(m, call);
    if (!site || site->kind != MIR_CALL_INTRINSIC) return PRIM_NONE;
    const MirDecl *d = mirDecl(m, site->declId);
    if (!d || d->kind != MIR_DECL_BUILTIN) return PRIM_NONE;
    switch (d->primitive) {
    case PRIM_SIZE: case PRIM_COPY: case PRIM_VIEW: case PRIM_BYTE_VIEW:
    case PRIM_PUT: case PRIM_TAKE: case PRIM_DROP:
    case PRIM_WEAK_ADDR: case PRIM_WEAK_TAG: case PRIM_WEAK_GEN:
        return d->primitive;
    default: return PRIM_NONE;
    }
}

/** @brief Find the specified boundary contract for an indirect call through a matching record
 * field. */
const MirBoundary *mirSlotContract(MirModule *m, const MirInst *callee) {
    if (!callee || callee->opcode != MIR_LOAD || callee->place.kind != MP_FIELD ||
        !callee->place.base || !callee->place.key) return NULL;
    MirTypeId id = callee->place.base->typeId;
    const MirType *t = mirType(m, id);
    if (t && t->kind == MT_REF) id = t->element;
    const MirRecord *r = mirRecord(m, id);
    if (!r || !r->slots) return NULL;
    size_t k = mirFieldIndex(r, callee->place.key);
    return k < r->count && r->fields[k].type == callee->typeId && r->slots[k].specified ?
           &r->slots[k] : NULL;
}

/** @brief Without a field signature an indirect call can retain *every*
 * pointer, share state, trap, and return interior pointers. */
const MirBoundary *mirForeign(MirModule *m, const MirInst *i) {
    const MirCallSite *site = mirCallSite(m, i);
    if (!site || site->output || site->abi != MIR_ABI_C) return NULL;
    static const MirBoundary worst = {.addresses = UINT64_MAX, .contents = UINT64_MAX, .thread = 1};
    if (site->kind == MIR_CALL_INDIRECT) {
        static const MirBoundary leaves = {0};
        if (m->modelGcBoundaries && site->nonRetainingLeaves && !site->slot && site->signature)
            return &leaves;
        return site->slot ? site->slot : site->signature ? &worst : NULL;
    }
    const MirDecl *d = mirDecl(m, site->declId);
    /* No managed input or native Arena operand crosses this ABI.
     * A foreign reference is tracked as external program storage by
     * applyForeign. It provides no proof of freshness or ownership.
     * Preserve worst external effects, including callbacks and threads. */
    if (m->modelGcBoundaries && d && site->kind == MIR_CALL_DIRECT && d->kind == MIR_DECL_EXTERN &&
        d->bodyId == SIZE_MAX && i->inputs.len == d->parameterTypes.len &&
        (!d->boundary || (!d->boundary->specified && !d->boundary->exported && !d->boundary->body))) {
        const MirType *t = mirType(m,i->typeId);
        for (size_t n = 0; n < i->inputs.len; ++n) {
            const MirType *arg = mirType(m, ((const MirTypeId *)d->parameterTypes.data)[n]);
            const MirType *value = mirType(m, ((MirInst *const *)i->inputs.data)[n]->typeId);
            if (!arg || !value || arg->kind != MT_BUILTIN || value->kind != MT_BUILTIN) return NULL;
        }
        if (t && (t->kind == MT_BUILTIN || t->kind == MT_VOID || t->kind == MT_REF)) return &worst;
    }
    if (!d || site->kind != MIR_CALL_DIRECT || d->bodyId != SIZE_MAX ||
        !d->boundary || !d->boundary->specified || d->boundary->exported) return NULL;
    return d->kind == MIR_DECL_EXTERN || d->boundary->body ? d->boundary : NULL;
}

/** @brief Validate the arity and operand types of a resolved output primitive. */
bool mirOutputAccepts(MirModule *m, MirOutput output, Vec *inputs) {
    if (output == MIR_IO_FLUSH || output == MIR_IO_FLUSH_ALL) return !inputs->len;
    if (output == MIR_IO_OUT || output == MIR_IO_ERR) {
        if (inputs->len != 2) return false;
        MirInst *self = *(MirInst **)vecAt(inputs, 0);
        const MirType *ref = mirType(m, self->typeId);
        const MirType *t = ref && ref->kind == MT_REF ? mirType(m, ref->element) : NULL;
        if (!t || t->kind != MT_STREAM) return false;
    } else if (output == MIR_IO_PRINT || output == MIR_IO_LINE ||
               output == MIR_IO_TRAP_PREFIX || output == MIR_IO_DIAGNOSTIC) {
        if (inputs->len != 1) return false;
    } else if (output != MIR_IO_BYTES || inputs->len != 1) return false;
    MirInst *arg = *(MirInst **)vecAt(inputs, inputs->len - 1);
    const MirType *t = mirType(m, arg->typeId);
    return t && t->kind == MT_BYTES;
}

/** @brief Builtin operands must be real integer types, never floats or booleans. */
bool mirIntegerOperand(const MirType *t) {
    return scalarType(t) && (t->name[0] == 'i' || t->name[0] == 'u');
}

/** @brief Return the bit width for checking integer operations for this operand type. */
int mirIntegerWidth(const MirType *t) {
    return mirIntegerOperand(t) ? scalarWidth(t->name) : 0;
}

/** @brief A nominal prefix keeps its exact identity and must have a closed
 * scalar signature. Unary plus is erased while lowering its operand. */
static bool nominalPrefix(const MirType *t, const char *op) {
    if (!scalarType(t) || t->allowed || !(t->unaryOps & primitiveUnaryBit(op))) return false;
    if (*op == '!') return !strcmp(t->name, "bool");
    if (*op == '~') return mirIntegerOperand(t);
    return *op == '-' && strcmp(t->name, "bool");
}

/** @brief A word operation may never fabricate a nominal value, a private
 * representation or a record with a resource protocol. */
static bool productSignature(MirModule *m, MirTypeId pair, MirTypeId a, MirTypeId b) {
    const MirType *word = mirType(m, a), *type = mirType(m, pair);
    const MirRecord *r = mirRecord(m, pair);
    return a == b && mirIntegerOperand(word) && !word->nominal && !strcmp(word->name, "u64") &&
           type && type->fixedLayout && !type->hiddenRepresentation && r && r->count == 2 &&
           !r->nominalWrapper && !r->ownsStorage && !r->privateFields && r->role == MIR_ROLE_DATA &&
           r->fields[0].type == a && r->fields[1].type == a &&
           !strcmp(r->fields[0].name, "lo") && !strcmp(r->fields[1].name, "hi") &&
           !(mirValueObligations(m, pair).effective & MIR_VALUE_RESOURCE);
}

/** @brief A bit projection cannot inspect a nominal type, construct a
 * restricted numeric value or turn an address into a word. */
static bool floatBitsSignature(MirModule *m, MirTypeId target, MirTypeId source) {
    const MirType *from = mirType(m, source), *to = mirType(m, target);
    return from && from->kind == MT_BUILTIN && !from->nominal && !from->allowed &&
           to && to->kind == MT_BUILTIN && !to->nominal && !to->allowed &&
           primitiveFloatPair(from->name, to->name);
}

/** @brief Validate the generic operation independent of the declaration name.
 * Type substitution and permissions are checked before importing any effects. */
static bool primitiveSignature(MirModule *m, const MirDecl *d, MirInstance *inst) {
    if (inst->values || inst->arguments.len != 1) return false;
    MirTypeId item = *(MirTypeId *)inst->arguments.data;
    const MirType *element = mirType(m, item);
    const MirType *r = mirType(m, d->returnType);
    if (!r || !element || element->kind == MT_VOID || element->kind == MT_NEVER) return false;
    size_t n = d->parameterTypes.len;
    const MirTypeId *args = (const MirTypeId *)d->parameterTypes.data;
    const MirType *x = n ? mirType(m, args[0]) : NULL;
    const MirType *y = n > 1 ? mirType(m, args[1]) : NULL;
    const MirType *z = n > 2 ? mirType(m, args[2]) : NULL;
    bool i64 = mirIntegerOperand(r) && !strcmp(r->name, "i64");
    bool dest = mirIsView(x) && x->writable && x->element == item;
    switch (d->primitive) {
    case PRIM_SIZE: return !n && i64;
    case PRIM_ALLOC:
        return n == 1 && mirIntegerOperand(x) && r->kind == MT_REF && r->writable && !r->nullable &&
               r->element == item;
    case PRIM_VIEW: {
        const MirType *ptr = x && x->kind == MT_REF ? mirType(m, x->element) : NULL;
        bool bytes = x && x->kind == MT_BYTES && x->writable;
        bool raw = mirIntegerOperand(ptr) && !strcmp(ptr->name, "u8");
        return n == 2 && (bytes || raw) && mirIntegerOperand(y) &&
               mirIsView(r) && r->writable && r->element == item;
    }
    case PRIM_COPY:
        return n == 3 && dest && mirIsView(y) && y->element == item && mirIntegerOperand(z) && i64;
    case PRIM_DROP: return n == 3 && dest && mirIntegerOperand(y) && mirIntegerOperand(z) && r->kind == MT_VOID;
    case PRIM_TAKE: return n == 2 && dest && mirIntegerOperand(y) && d->returnType == item;
    case PRIM_PUT:
        return n == 3 && dest && mirIntegerOperand(y) && z && args[2] == item && scalarType(r) && !strcmp(r->name, "bool");
    case PRIM_WEAK_ADDR: case PRIM_WEAK_TAG: case PRIM_WEAK_GEN:
        return n == 1 && x && x->kind == MT_REF && x->element == item && i64;
    case PRIM_WEAK_UPGRADE:
        return n == 3 && mirIntegerOperand(x) && mirIntegerOperand(y) && mirIntegerOperand(z) &&
               r->kind == MT_REF && r->nullable && !r->writable && r->element == item;
    default: return false;
    }
}

/** @brief A message may include by-value fields and storage explicitly
 * governed by its owner. Do not follow a reference into a sender's Arena. */
static bool independent(MirModule *m, MirTypeId id, size_t depth) {
    const MirType *t = mirType(m, id);
    if (!t || depth > m->types.len) return false;
    if (t->kind == MT_BUILTIN) return true;
    if (t->kind == MT_ARRAY) return independent(m, t->element, depth + 1);
    if (t->kind == MT_ENUM) {
        const MirEnum *e = mirEnum(m, id);
        if (!e) return false;
        for (size_t k = 0; k < e->count; k++) {
            const MirVariant *v = &e->variants[k];
            for (size_t j = 0; j < v->count; j++)
                if (!independent(m, v->payloadTypes[j], depth + 1)) return false;
        }
        return true;
    }
    const MirRecord *r = mirRecord(m, id);
    if (!r || r->role >= MIR_ROLE_TASK || r->activation) return false;
    for (size_t k = 0; k < r->count; k++) {
        MirTypeId member = r->fields[k].type;
        if (r->ownsStorage && (mirValueObligations(m, id).effective & MIR_VALUE_RELEASE)) {
            const MirEnum *e;
            size_t layers = 0;
            while ((e = mirEnum(m, member)) && e->count == 2 && !e->variants[0].count &&
                   e->variants[1].count == 1) {
                if (++layers > m->types.len) return false;
                member = e->variants[1].payloadTypes[0];
            }
            const MirType *field = mirType(m, member);
            if (mirIsView(field)) member = field->element;
        }
        if (!independent(m, member, depth + 1)) return false;
    }
    return true;
}

/** @brief Check that the type and each contained value are independent enough to cross a task
 * boundary. */
bool mirSendable(MirModule *m, MirTypeId id) {
    return independent(m, id, 0);
}

/** @brief Require a sendable, plain value without resource obligations for publication. */
bool mirPublishable(MirModule *m, MirTypeId id) {
    return mirShape(m, id) == MIR_PLAIN && !(mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE) &&
           mirSendable(m, id);
}

/** @brief Spell a synchronization operation for diagnostics and MIR dumps. */
const char *mirSyncName(MirSync op) {
    static const char *const names[] = {
        "send", "recv", "try-recv", "close", "descriptor", "publish", "snapshot", "generation", "shared-read", "adopt",
        "snapshot-len", "snapshot-at", "snapshot-release", "snapshot-clone"
    };
    return (unsigned)op < sizeof names / sizeof *names ? names[op] : "invalid";
}

/** @brief A synchronization provider owns the storage referenced by the
 * private state slot. The user-facing shape only determines the item type. */
static bool syncState(MirModule *m, MirTypeId owner, MirTypeId pointer) {
    const MirRecord *r = mirRecord(m, owner);
    size_t k = mirFieldIndex(r, "$state");
    if (k == SIZE_MAX || !r->privateFields || !r->privateFields[k]) return false;
    const MirType *slot = mirType(m, r->fields[k].type);
    const MirType *byte = slot ? mirType(m, slot->element) : NULL;
    if (!slot || slot->kind != MT_REF || !slot->writable || !slot->nullable ||
        !byte || byte->kind != MT_BUILTIN || !byte->name || strcmp(byte->name, "u8")) return false;
    const MirType *p = mirType(m, pointer);
    return !pointer || (p && p->kind == MT_REF && p->writable && !p->nullable && p->element == slot->element);
}

/** @brief Verify receiver authority, message type and the tag layout of
 * both possible receive results before querying a provider. */
static bool verifySync(MirModule *m, MirInst *i) {
    MirSync op = i->data.sync;
    bool binary = op == MIR_SEND || op == MIR_PUBLISH || op == MIR_SNAPSHOT_AT ||
                  op == MIR_SHARED_READ || op == MIR_ADOPT;
    if (i->inputs.len != (binary ? 2u : 1u)) return false;
    MirInst *const *args = (MirInst *const *)i->inputs.data;
    const MirType *self = mirType(m, args[0]->typeId), *t = mirType(m, i->typeId);
    if (!self || self->kind != MT_REF || self->nullable || !t) return false;
    if (op >= MIR_SNAPSHOT_LEN) {
        MirTypeId item = mirHandleElement(m, self->element, MIR_ROLE_SNAPSHOT);
        if (!item || !mirPublishable(m, item) ||
            !(mirValueObligations(m, self->element).declared & MIR_VALUE_RELEASE)) return false;
        if (op == MIR_SNAPSHOT_LEN) return mirIntegerOperand(t) && !strcmp(t->name, "i64");
        if (op == MIR_SNAPSHOT_RELEASE) return self->writable && t->kind == MT_VOID;
        if (op == MIR_SNAPSHOT_CLONE) return i->typeId == self->element;
        return op == MIR_SNAPSHOT_AT && i->typeId == item && mirIntegerOperand(mirType(m, args[1]->typeId));
    }
    if (op >= MIR_PUBLISH) {
        MirTypeId item = mirHandleElement(m, self->element, MIR_ROLE_SHARED);
        if (!item || !syncState(m, self->element, 0) || !mirPublishable(m, item)) return false;
        if (op == MIR_SHARED_READ)
            return i->typeId == item && mirIntegerOperand(mirType(m, args[1]->typeId));
        if (op == MIR_ADOPT)
            return self->writable && t->kind == MT_VOID &&
                   mirHandleElement(m, args[1]->typeId, MIR_ROLE_SNAPSHOT) == item &&
                   (mirValueObligations(m, args[1]->typeId).declared & MIR_VALUE_RELEASE);
        if (op == MIR_GENERATION) return mirIntegerOperand(t) && !strcmp(t->name, "i64");
        if (op == MIR_SNAPSHOT)
            return mirHandleElement(m, i->typeId, MIR_ROLE_SNAPSHOT) == item &&
                   (mirValueObligations(m, i->typeId).declared & MIR_VALUE_RELEASE);
        const MirType *v = mirType(m, args[1]->typeId);
        return self->writable && t->kind == MT_VOID && mirIsView(v) && v->element == item;
    }
    MirTypeId item = mirHandleElement(m, self->element, MIR_ROLE_CHANNEL);
    if (!item || !syncState(m, self->element, 0) || !mirSendable(m, item)) return false;
    if (op == MIR_DESCRIPTOR) return mirIntegerOperand(t) && !strcmp(t->name, "i64");
    if (!self->writable) return false;
    if (op == MIR_SEND)
        return t->kind == MT_BUILTIN && t->name && !strcmp(t->name, "bool") && mirAssignable(m, item, args[1]);
    if (op == MIR_CLOSE) return t->kind == MT_VOID;
    if (op != MIR_RECV && op != MIR_TRY_RECV) return false;
    const MirEnum *e = mirEnum(m, i->typeId);
    if (!e || e->count != 2) return false;
    size_t some = mirVariantIndex(e, "some"), none = mirVariantIndex(e, "none");
    return some < 2 && none < 2 && !e->variants[none].count && e->variants[some].count == 1 &&
           e->variants[some].payloadTypes[0] == item;
}

/** @brief A signed retention bit must name an existing formal, including the final bit at arity 64. */
static bool boundaryMasksFit(const MirBoundary *boundary, size_t arity) {
    uint64_t retained = boundary->addresses | boundary->contents;
    return arity <= 64 && (arity == 64 || !(retained >> arity));
}

/** @brief Verify a call's signature, operand identities and execution context against its
 * registered site. */
static bool verifyCall(MirModule *m, MirBody *fn, MirInst *i, MirRegionId active) {
    const MirCallSite *site = mirCallSite(m, i);
    if (!site || site->caller != fn->id || site->kind > MIR_CALL_INTRINSIC ||
        site->abi > MIR_ABI_C) return false;
    if ((site->kind == MIR_CALL_INDIRECT) != (i->calleeValue != NULL)) return false;
    if (site->slot && (site->kind != MIR_CALL_INDIRECT || !site->signature ||
                       site->slot != mirSlotContract(m, i->calleeValue) ||
                       !boundaryMasksFit(site->slot, i->inputs.len))) return false;
    if (site->signature) {
        const MirType *sig = mirType(m, site->signature);
        if (!sig || sig->kind != MT_FUNCTION || site->kind != MIR_CALL_INDIRECT ||
            site->abi != MIR_ABI_C || site->declId != SIZE_MAX || !i->calleeValue ||
            site->signature != i->calleeValue->typeId || sig->element != i->typeId ||
            sig->argCount != i->inputs.len) return false;
        for (size_t k = 0; k < i->inputs.len; k++)
            if (!mirCArgument(m, sig->argIds[k], *(MirInst **)vecAt(&i->inputs, k))) return false;
    }
    const MirDecl *decl = mirDecl(m, site->declId);
    if (decl && (decl->primitive == PRIM_MUL_FULL64 || decl->primitive == PRIM_FLOAT_BITS))
        return false; /* pure value operations cannot survive as calls */
    if (site->partition) {
        size_t n = i->inputs.len, outputs = 0;
        bool rows = site->partition == MIR_ROWS;
        const MirType *r = mirType(m, i->typeId);
        if ((!rows && site->partition != MIR_SPLIT) || site->kind != MIR_CALL_DIRECT ||
            site->abi != MIR_ABI_NATIVE || site->implicitCopy || site->boxedFrame ||
            !decl || decl->bodyId >= m->bodies.len || decl->parameterTypes.len != n ||
            n < (rows ? 7u : 4u) || !r || r->kind != MT_BUILTIN || strcmp(r->name, "i32")) return false;
        for (size_t k = 0; k < n; k++) {
            MirTypeId id = ((MirTypeId *)decl->parameterTypes.data)[k];
            const MirType *t = mirType(m, id);
            if (!t) return false;
            if (k < 3 || (rows && k >= n-4 && k < n-1)) {
                if (t->kind != MT_BUILTIN || strcmp(t->name, "i64")) return false;
            } else if (mirIsView(t)) {
                if (t->writable) {
                    if (rows && k != n-1) return false;
                    outputs++;
                }
            } else if (t->kind != MT_BUILTIN || !mirPublishable(m, id)) return false;
        }
        if (outputs != 1) return false;
    }
    if (site->group) {
        MirGroupKind kind = mirGroup(fn, site->group);
        if (kind == MIR_GROUP_NONE || mirEnclosingGroup(fn, active, kind) != site->group ||
            !decl || decl->bodyId >= m->bodies.len || site->kind != MIR_CALL_DIRECT ||
            site->abi != MIR_ABI_NATIVE || site->output || site->implicitCopy || site->deferScope ||
            site->partition || site->boxedFrame) return false;
        if (kind == MIR_GROUP_DOMAIN) {
            const MirType *r = mirType(m, i->typeId);
            if (!r || r->kind != MT_VOID || i->inputs.len != 1 || decl->parameterTypes.len != 1) return false;
            const MirType *handle = mirType(m, (*(MirInst **)i->inputs.data)->typeId);
            if (!handle || handle->kind != MT_COROUTINE) return false;
        }
    }
    if (site->boxedFrame) {
        const MirType *handle = mirType(m, i->typeId);
        if (!decl || !decl->yieldType || site->kind != MIR_CALL_DIRECT ||
            !handle || handle->kind != MT_COROUTINE || handle->argCount != 2 ||
            handle->argIds[1] != decl->yieldType || decl->returnType != i->typeId) return false;
    }
    if (isNever(m, i->typeId) || (decl && isNever(m, decl->returnType))) {
        if (!decl || site->kind != MIR_CALL_DIRECT || site->abi != MIR_ABI_NATIVE ||
            decl->returnType != i->typeId || site->deferScope || site->output) return false;
    }
    if (site->implicitCopy || site->deferScope) {
        if (!decl || site->kind != MIR_CALL_DIRECT || site->abi != MIR_ABI_NATIVE ||
            site->output || site->partition || i->inputs.len != 1 || decl->parameterTypes.len != 1 ||
            i->typeId != decl->returnType) return false;
        if (site->implicitCopy && (!decl->readHook || site->deferScope)) return false;
        if (site->deferScope) {
            while (active > site->deferScope) active = *(MirRegionId *)vecAt(&fn->parents, active);
            if (!decl->releaseHook || active != site->deferScope) return false;
        }
    }
    if (site->output) {
        const MirType *result = mirType(m, i->typeId);
        if (!result || site->partition) return false;
        if (site->output == MIR_IO_PRINT || site->output == MIR_IO_LINE || site->output == MIR_IO_FLUSH_ALL ||
            site->output == MIR_IO_TRAP_PREFIX || site->output == MIR_IO_DIAGNOSTIC) {
            if (decl || site->kind != MIR_CALL_INTRINSIC || result->kind != MT_VOID) return false;
        } else {
            if (!decl || decl->output != site->output || site->kind != MIR_CALL_DIRECT || decl->kind != MIR_DECL_FUNCTION ||
                decl->abi != MIR_ABI_NATIVE || decl->returnType != i->typeId ||
                decl->parameterTypes.len != i->inputs.len) return false;
            if (site->output == MIR_IO_FLUSH && result->kind != MT_VOID) return false;
            if (site->output == MIR_IO_BYTES &&
                (result->kind != MT_BUILTIN || !result->name || strcmp(result->name, "i64"))) return false;
            if ((site->output == MIR_IO_OUT || site->output == MIR_IO_ERR) && result->kind != MT_STREAM)
                return false;
        }
    }
    if (!decl) {
        if (site->declId != SIZE_MAX || site->kind == MIR_CALL_DIRECT) return false;
        if (site->kind == MIR_CALL_INTRINSIC) return site->output && site->abi == MIR_ABI_UNKNOWN;
        return site->kind != MIR_CALL_UNRESOLVED || site->abi == MIR_ABI_UNKNOWN;
    }
    if (decl->abi != site->abi) return false;
    if (site->kind == MIR_CALL_DIRECT && decl->abi == MIR_ABI_C && decl->boundary) {
        if (decl->returnType != i->typeId || decl->parameterTypes.len != i->inputs.len) return false;
        for (size_t k = 0; k < i->inputs.len; k++) {
            MirInst *arg = *(MirInst **)vecAt(&i->inputs, k);
            if (!mirCArgument(m, ((const MirTypeId *)decl->parameterTypes.data)[k], arg)) return false;
        }
    }
    if (site->kind == MIR_CALL_DIRECT && !site->output && decl->abi == MIR_ABI_NATIVE &&
        decl->bodyId < m->bodies.len) {
        MirBody *target = vecAt(&m->bodies, decl->bodyId);
        if (target->params.len != i->inputs.len) return false;
        if (site->group && mirGroup(fn, site->group) == MIR_GROUP_NURSERY) {
            MirTypeId result = mirHandleElement(m, i->typeId, MIR_ROLE_TASK);
            const MirRecord *r = mirRecord(m, result);
            const MirType *out = mirType(m, decl->returnType);
            if (!result || !out || (decl->returnType != result &&
                !(out->kind == MT_VOID && r && r->role == MIR_ROLE_UNIT))) return false;
        } else if (!site->boxedFrame && decl->returnType != i->typeId) return false;
        for (size_t k = 0; k < i->inputs.len; k++) {
            MirTypeId formal = ((MirParam *)vecAt(&target->params, k))->typeId;
            MirInst *v = *(MirInst **)vecAt(&i->inputs, k);
            if (formal && v->typeId && !mirAssignable(m, formal, v)) return false;
        }
    }
    if (site->kind == MIR_CALL_INTRINSIC) {
        if (decl->kind != MIR_DECL_BUILTIN) return false;
        if (decl->primitive && decl->primitive <= PRIM_BYTE_VIEW) {
            if (decl->primitive == PRIM_VIEW && !fn->decl->unchecked) {
                if (!i->inputs.len) return false;
                const MirType *t = mirType(m, (*(MirInst **)i->inputs.data)->typeId);
                if (!t || t->kind != MT_BYTES || !t->writable) return false;
            }
            if (decl->primitive == PRIM_PUT) {
                const MirInstance *inst = mirInstance(m, decl->id);
                MirTypeId item = *(const MirTypeId *)inst->arguments.data;
                if (i->inputs.len != 3) return false;
                MirInst *v = *(MirInst **)vecAt(&i->inputs, 2);
                if (!mirPayloadAccepts(m, item, v->typeId) && !mirScalarAccepts(m, item, v)) return false;
            }
            if (i->typeId != decl->returnType || i->inputs.len != decl->parameterTypes.len) return false;
            for (size_t k = 0; k < i->inputs.len; k++) {
                MirInst *arg = *(MirInst **)vecAt(&i->inputs, k);
                MirTypeId formal = ((const MirTypeId *)decl->parameterTypes.data)[k];
                if (mirAssignable(m, formal, arg)) continue;
                /* The byte-view primitive explicitly checks the null/length
                 * pair before exposure, even when nullability was narrowed. */
                const MirType *p = mirType(m, arg->typeId);
                if (decl->primitive != PRIM_BYTE_VIEW || k || !p || p->kind != MT_REF ||
                    p->element != mirType(m, formal)->element) return false;
            }
        }
        return true;
    }
    return (site->kind == MIR_CALL_DIRECT || site->kind == MIR_CALL_VIRTUAL) &&
           decl->kind != MIR_DECL_BUILTIN;
}

typedef struct {
    const char *key;
    MirTypeId type;
    size_t join;
    bool declaration;
} SlotWitness;

/** @brief Put all declarations and addresses of one resolved binding together. */
static int slotOrder(const void *x, const void *y) {
    return strcmp(((const SlotWitness *)x)->key, ((const SlotWitness *)y)->key);
}

/** @brief One local address must always identify the same storage. Only
 * incoming definitions of a single continuation may redeclare that slot. */
static bool verifySlots(MirModule *m, MirBody *fn) {
    Vec slots;
    vecInit(&slots, m->arena, sizeof(SlotWitness));
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        if (!p->binding) return false;
        *(SlotWitness *)vecPush(&slots) = (SlotWitness){p->binding, p->typeId, 0, true};
    }
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind != MP_LOCAL || (!i->declaration && i->opcode != MIR_ADDR)) continue;
            MirTypeId id = i->declaration ? i->typeId : mirType(m, i->typeId)->element;
            *(SlotWitness *)vecPush(&slots) = (SlotWitness){i->place.key, id,
                i->opcode == MIR_STORE ? i->data.join : 0, i->declaration};
        }
    }
    if (slots.len < 2) return true;
    qsort(slots.data, slots.len, sizeof(SlotWitness), slotOrder);
    SlotWitness *items = (SlotWitness *)slots.data;
    for (size_t k = 0; k < slots.len;) {
        SlotWitness *first = &items[k++], *decl = first->declaration ? first : NULL;
        while (k < slots.len && !strcmp(first->key, items[k].key)) {
            SlotWitness *s = &items[k++];
            if (first->type != s->type) return false;
            if (!s->declaration) continue;
            if (decl && (!s->join || s->join != decl->join)) return false;
            decl = s;
        }
    }
    return true;
}

/** @brief Check the normal predecessors of a continuation, including paths
 * through nested cleanup dispatch. Re-entering the same join without a
 * definition cannot borrow the previous iteration's result. */
static bool verifyJoins(MirModule *m, MirBody *fn) {
    size_t n = fn->blocks.len;
    Vec *pred = arenaAlloc(m->arena, n * sizeof *pred);
    for (size_t j = 0; j < n; j++) vecInit(&pred[j], m->arena, sizeof(size_t));
    for (size_t j = 0; j < n; j++) {
        MirBlock *p = *(MirBlock **)vecAt(&fn->blocks, j);
        if (p->yes) *(size_t *)vecPush(&pred[p->yes->id]) = j;
        if (p->no) *(size_t *)vecPush(&pred[p->no->id]) = j;
        for (size_t k = 0; k < p->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&p->code, k);
            if ((i->opcode != MIR_STORE && i->opcode != MIR_LOAD) || !i->data.join) continue;
            if (i->place.kind != MP_LOCAL || i->data.join >= n) return false;
            if (i->opcode == MIR_LOAD) {
                if (k || j != i->data.join) return false;
                continue;
            }
            MirBlock *to = *(MirBlock **)vecAt(&fn->blocks, i->data.join);
            if (!i->declaration || !to->code.len) return false;
            MirInst *receive = *(MirInst **)to->code.data;
            if (receive->opcode != MIR_LOAD || receive->data.join != to->id ||
                receive->place.kind != MP_LOCAL || strcmp(receive->place.key, i->place.key) ||
                receive->typeId != i->typeId) return false;
        }
    }
    size_t *seen = arenaAllocZero(m->arena, n * sizeof *seen);
    size_t *queue = arenaAlloc(m->arena, n * sizeof *queue);
    for (size_t dest = 1; dest < n; dest++) {
        MirBlock *to = *(MirBlock **)vecAt(&fn->blocks, dest);
        MirInst *first = to->code.len ? *(MirInst **)to->code.data : NULL;
        if (!first || first->opcode != MIR_LOAD || first->data.join != dest) continue;
        bool definedHere = false;
        size_t end = 1;
        queue[0] = dest;
        for (size_t head = 0; head < end; head++) {
            Vec *edges = &pred[queue[head]];
            if (!edges->len) return false;
            for (size_t j = 0; j < edges->len; j++) {
                size_t src = *(size_t *)vecAt(edges, j);
                if (seen[src] == dest) continue;
                seen[src] = dest;
                MirBlock *p = *(MirBlock **)vecAt(&fn->blocks, src);
                bool found = false;
                for (size_t k = 0; k < p->code.len; k++) {
                    MirInst *i = *(MirInst **)vecAt(&p->code, k);
                    if (i->opcode == MIR_STORE && i->data.join == dest) {
                        if (found) return false;
                        definedHere = found = true;
                    }
                }
                if (found) continue;
                if (src == dest || !src) return false;
                queue[end++] = src;
            }
        }
        if (!definedHere) return false;
    }
    return true;
}

/** @brief Validate block-local operands, transitions, exits and continuation parameters. */
static bool verify(MirModule *unit, MirBody *fn, bool *seen) {
    if (!fn->decl || mirDecl(unit, fn->decl->id) != fn->decl || fn->decl->bodyId != fn->id ||
        fn->root != MIR_ROOT_REGION || fn->parents.len <= fn->root ||
        *(MirRegionId *)vecAt(&fn->parents, 0) != MIR_CALLER_REGION ||
        fn->params.len != fn->decl->parameterTypes.len)
        return false;
    for (size_t j = 0; j < fn->params.len; j++)
        if (((MirParam *)vecAt(&fn->params, j))->typeId !=
            *(MirTypeId *)vecAt(&fn->decl->parameterTypes, j)) return false;
    if (!fn->blocks.len) return false;
    MirBlock *entry = *(MirBlock **)vecAt(&fn->blocks, 0);
    if (!entry || entry->term != MIR_JUMP || !entry->yes || entry->yes->scope != fn->root)
        return false;
    for (size_t j = 0; j < fn->params.len; j++)
        if (!validType(unit, ((MirParam *)vecAt(&fn->params, j))->typeId)) return false;
    for (MirRegionId j = 1; j < fn->parents.len; j++) {
        MirRegionId parent = *(MirRegionId *)vecAt(&fn->parents, j);
        if (parent >= j || (j != fn->root && parent == MIR_CALLER_REGION)) return false;
    }
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *p = *(MirBlock **)vecAt(&fn->blocks, j);
        if (!p || p->term > MIR_DIVERGE || p->id != j || p->scope >= fn->parents.len) return false;
        if (j == 0 && p->scope != 0) return false;
        bool terminal = p->term == MIR_TRAP || p->term == MIR_DIVERGE;
        bool split = p->term == MIR_BRANCH || p->term == MIR_SUSPEND;
        bool edge = split || p->term == MIR_JUMP;
        if (p->term == MIR_OPEN || (edge ? !member(fn, p->yes) : p->yes != NULL)) return false;
        if (!split && p->no) return false;
        if (p->term == MIR_JUMP && p->value) return false;
        if (split && (!member(fn, p->no) || !p->value)) return false;
        if (p->term == MIR_SUSPEND) {
            const MirType *h = mirType(unit, fn->decl->resumes);
            if (!h || h->kind != MT_COROUTINE || h->argCount != 2 || p->yes == p->no ||
                p->yes->scope != p->scope || p->no->scope != p->scope ||
                (p->value->typeId != h->argIds[1] && !mirScalarAccepts(unit, h->argIds[1], p->value)))
                return false;
        }
        if (p->value && !defined(p, p->value, p->code.len)) return false;
        if (p->term == MIR_TRAP) {
            const MirType *msg = p->value ? mirType(unit, p->value->typeId) : NULL;
            const MirType *byte = msg ? mirType(unit, msg->element) : NULL;
            if (!msg || msg->kind != MT_BYTES || !byte || byte->kind != MT_BUILTIN ||
                !byte->name || strcmp(byte->name, "u8")) return false;
        }
        if (p->term == MIR_DIVERGE && (!p->code.len || p->value)) return false;
        size_t active = p->scope;
        bool transition = false, prefixed = false;
        for (size_t k = 0; k < p->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&p->code, k);
            if (!i || !validType(unit, i->typeId)) return false;
            bool bottom = isNever(unit, i->typeId);
            if (bottom && i->opcode != MIR_CALL) return false;
            if (bottom != (p->term == MIR_DIVERGE && k + 1 == p->code.len)) return false;
            if (i->opcode == MIR_ACTIVE || i->opcode == MIR_END) {
                if (!i->name || !*i->name || i->isRef) return false;
                if (i->opcode == MIR_END) {
                    if (i->typeId || p->value == i) return false;
                } else {
                    const MirType *t = mirType(unit, i->typeId);
                    if (!t || t->kind != MT_BUILTIN || !t->name || strcmp(t->name, "bool") ||
                        p->term != MIR_BRANCH || p->value != i) return false;
                }
            }
            const MirType *sig = mirType(unit, i->typeId);
            if (i->opcode == MIR_SCALAR && sig && sig->kind == MT_FUNCTION) {
                const MirDecl *d = mirDecl(unit, i->data.function - 1);
                if (!d || !d->addressed || d->returnType != sig->element ||
                    d->parameterTypes.len != sig->argCount + d->emptyEnvironment) return false;
                for (size_t n = 0; n < sig->argCount; n++)
                    if (sig->argIds[n] != ((MirTypeId *)d->parameterTypes.data)[n + d->emptyEnvironment])
                        return false;
                if (d->emptyEnvironment) {
                    const MirType *self = mirType(unit, *(MirTypeId *)d->parameterTypes.data);
                    const MirRecord *r = self && self->kind == MT_REF ? mirRecord(unit, self->element) : NULL;
                    if (!r || r->count || d->bodyId >= unit->bodies.len) return false;
                }
            }
            if (i->opcode == MIR_CAST && sig && sig->kind == MT_FUNCTION) {
                if (i->inputs.len != 1 || i->data.checkedCast) return false;
                const MirType *t = mirType(unit, (*(MirInst **)vecAt(&i->inputs, 0))->typeId);
                const MirType *item = t && t->kind == MT_REF && !t->nullable ? mirType(unit, t->element) : NULL;
                if (!item || item->kind != MT_VOID) return false;
            } else if (i->opcode >= MIR_INT && i->opcode <= MIR_CAST && !mirFullProduct(i)) {
                const MirType *t = mirType(unit, i->typeId);
                if (!t || !t->name) return false;
                if (i->opcode == MIR_STRING ? t->kind != MT_BYTES : t->kind != MT_BUILTIN) return false;
                if (i->opcode == MIR_INT && (!scalarType(t) || (*t->name != 'i' && *t->name != 'u'))) return false;
                if (i->opcode == MIR_FLOAT && (!scalarType(t) || *t->name != 'f')) return false;
                if (i->opcode == MIR_BOOL && strcmp(t->name, "bool")) return false;
                if (t->allowed && (i->opcode == MIR_BOOL || i->opcode == MIR_INT)) {
                    uint64_t raw = i->opcode == MIR_BOOL ? i->data.boolean : (uint64_t)i->data.integer;
                    if (!keysAcceptBits(t->allowed, raw, mirPackedWidth(unit, i->typeId), *t->name == 'i'))
                        return false;
                }
            }
            if (i->opcode == MIR_QUIESCE && (!active || i->data.arenaId != active ||
                (i->data.cancel && mirGroup(fn, active) != MIR_GROUP_NURSERY &&
                 (!fn->decl->resumes || !mirGroup(fn, active))) ||
                i->typeId || i->inputs.len || i->place.base || i->value || i == p->value)) return false;
            if (i->opcode == MIR_ARENA_ENTER || i->opcode == MIR_ARENA_EXIT) {
                if (i->typeId || i->place.base || i->value || i == p->value) return false;
                size_t scope = i->data.arenaId;
                if (!scope || scope >= fn->parents.len) return false;
                size_t parent = *(size_t *)vecAt(&fn->parents, scope);
                if (i->opcode == MIR_ARENA_ENTER) {
                    if (parent != active || transition) return false;
                    active = scope;
                } else {
                    if (scope != active) return false;
                    active = parent;
                }
                transition = true;
            } else if (transition) return false;
            bool variant = i->opcode == MIR_VARIANT || i->opcode == MIR_IS_VARIANT || i->opcode == MIR_PAYLOAD;
            if (!variant && i->opcode != MIR_BINARY && i->opcode != MIR_UNARY && i->opcode != MIR_CAST &&
                i->opcode != MIR_CALL && i->opcode != MIR_AGGREGATE && i->opcode != MIR_VIEW &&
                i->opcode != MIR_ALLOC && i->opcode != MIR_FORMAT && i->opcode != MIR_ARENA_ENTER &&
                i->opcode != MIR_AWAIT && i->opcode != MIR_SYNC && i->inputs.len) return false;
            if (i->declaration && i->opcode != MIR_STORE && i->opcode != MIR_RESERVE) return false;
            if (i->opcode == MIR_BINARY && (!i->name || i->inputs.len != 2)) return false;
            if (mirFullProduct(i)) {
                const MirInst *x = *(MirInst **)vecAt(&i->inputs, 0);
                const MirInst *y = *(MirInst **)vecAt(&i->inputs, 1);
                if (i->isRef || !x || !y || !productSignature(unit, i->typeId, x->typeId, y->typeId)) return false;
            }
            if (i->opcode == MIR_UNARY && (!i->name || i->inputs.len != 1)) return false;
            if (i->opcode == MIR_UNARY) {
                const MirInst *v = *(MirInst **)vecAt(&i->inputs, 0);
                const MirType *src = v ? mirType(unit, v->typeId) : NULL;
                if (!src || !sig || i->isRef || v->isRef) return false;
                if (mirFloatBits(i)) {
                    if (!floatBitsSignature(unit, i->typeId, v->typeId)) return false;
                } else if ((src->nominal || sig->nominal) &&
                           (v->typeId != i->typeId || !nominalPrefix(sig, i->name))) return false;
            }
            if (i->opcode == MIR_CAST) {
                if (i->inputs.len != 1) return false;
                const MirInst *v = *(MirInst **)i->inputs.data;
                const MirType *src = v ? mirType(unit, v->typeId) : NULL;
                if (!src || !sig || ((sig->nominal || src->nominal) && !mirNominalCast(unit, i))) return false;
            }
            if (i->opcode == MIR_STRING && !i->data.string) return false;
            if (i->uid >= unit->instructionCount || seen[i->uid]) return false;
            seen[i->uid] = true;
            for (size_t a = 0; a < i->inputs.len; a++) {
                MirInst *v = *(MirInst **)vecAt(&i->inputs, a);
                if (defined(p, v, k)) continue;
                /* Only this use can see the temporary formatting buffer. It
                 * cannot be stored, returned or passed to an arbitrary call. */
                const MirCallSite *sink = mirCallSite(unit, i);
                if (!v || v->opcode != MIR_FORMAT || !k || v != *(MirInst **)vecAt(&p->code, k - 1) ||
                    !sink || !sink->output || a + 1 != i->inputs.len) return false;
            }
            if (i->opcode == MIR_ARENA_ENTER) {
                bool policy = mirGroup(fn, active) == MIR_GROUP_DOMAIN;
                if (i->inputs.len != (size_t)policy) return false;
                if (policy) {
                    MirTypeId id = (*(MirInst **)i->inputs.data)->typeId;
                    const MirType *t = mirType(unit, id);
                    while (t && t->kind == MT_REF) {
                        if (t->nullable) return false;
                        id = t->element;
                        t = mirType(unit, id);
                    }
                    const MirRecord *r = mirRecord(unit, id);
                    if (!r || r->role != MIR_ROLE_DOMAIN) return false;
                }
            }
            if (i->opcode == MIR_SYNC && !verifySync(unit, i)) return false;
            if (i->opcode == MIR_AWAIT) {
                if (i->inputs.len != 1 || !i->typeId || !mirEnclosingGroup(fn, active, MIR_GROUP_NURSERY) ||
                    mirHandleElement(unit, (*(MirInst **)i->inputs.data)->typeId, MIR_ROLE_TASK) != i->typeId)
                    return false;
            }
            if (i->opcode == MIR_FORMAT) {
                const MirType *dst = mirType(unit, i->typeId);
                if (i->inputs.len != 1 || !dst || dst->kind != MT_BYTES || dst->writable ||
                    !scalarType(mirType(unit, (*(MirInst **)vecAt(&i->inputs, 0))->typeId)) ||
                    k + 1 >= p->code.len) return false;
                MirInst *sink = *(MirInst **)vecAt(&p->code, k + 1);
                if (!sink || sink->opcode != MIR_CALL || !sink->inputs.len ||
                    *(MirInst **)vecAt(&sink->inputs, sink->inputs.len - 1) != i) return false;
            }
            if (i->calleeValue && (i->opcode != MIR_CALL || !defined(p, i->calleeValue, k))) return false;
            if (i->opcode == MIR_CALL) {
                if (!verifyCall(unit, fn, i, active)) return false;
                if (mirCallSite(unit, i)->output == MIR_IO_TRAP_PREFIX) {
                    if (p->term != MIR_TRAP || prefixed) return false;
                    prefixed = true;
                }
            }
            if (i->id != k || i->opcode > MIR_UNKNOWN) return false;
            if (!verifyPlace(unit, fn, p, i)) return false;
            if (i->opcode == MIR_STORE ? !defined(p, i->value, k) : i->value != NULL) return false;
            if (i->place.kind == MP_GLOBAL && i->opcode == MIR_STORE &&
                !mirAssignable(unit, i->typeId, i->value)) return false;
            if (i->opcode == MIR_ENV) {
                const MirDecl *entry = i->data.function ? mirDecl(unit, i->data.function - 1) : NULL;
                if (!entry || !entry->closure || !entry->parameterTypes.len || i->inputs.len ||
                    !mirRecord(unit, i->typeId)) return false;
                const MirType *env = mirType(unit, *(MirTypeId *)entry->parameterTypes.data);
                if (!env || env->kind != MT_REF || env->element != i->typeId) return false;
            }
            if (i->opcode == MIR_AGGREGATE) {
                const MirType *t = mirType(unit, i->typeId);
                if (!t || (t->kind != MT_RECORD && t->kind != MT_ARRAY)) return false;
                if (t->kind == MT_ARRAY && (uint64_t)t->length < i->inputs.len) return false;
                if (t->kind == MT_RECORD && i->inputs.len) return false;
            }
            if (i->opcode == MIR_ALLOC && mirHandleElement(unit, i->data.payload, MIR_ROLE_SHARED)) {
                MirTypeId item = mirHandleElement(unit, i->data.payload, MIR_ROLE_SHARED);
                if (!i->typeId || !syncState(unit, i->data.payload, i->typeId) || !mirPublishable(unit, item) ||
                    i->inputs.len || i->data.upgrade || i->data.reuse) return false;
            } else if (i->opcode == MIR_ALLOC && mirHandleElement(unit, i->data.payload, MIR_ROLE_CHANNEL)) {
                MirTypeId item = mirHandleElement(unit, i->data.payload, MIR_ROLE_CHANNEL);
                if (!i->typeId || !syncState(unit, i->data.payload, i->typeId) || !mirSendable(unit, item) ||
                    i->inputs.len != 1 || !mirIntegerOperand(mirType(unit, (*(MirInst **)i->inputs.data)->typeId)) ||
                    i->data.upgrade || i->data.reuse) return false;
            } else if (i->opcode == MIR_ALLOC) {
                const MirType *allocated = mirType(unit, i->typeId);
                bool array = mirIsView(allocated);
                if (i->data.payload) {
                    const MirType *family = mirType(unit, i->data.payload);
                    if (!family || (family->kind != MT_DYNAMIC && family->kind != MT_ANY && family->kind != MT_COROUTINE)) return false;
                }
                if (i->data.payload && (!allocated || allocated->kind != MT_REF || allocated->nullable ||
                    !allocated->writable || i->inputs.len || i->data.upgrade || i->data.reuse ||
                    (mirValueObligations(unit, allocated->element).effective & MIR_VALUE_RESOURCE))) return false;
                if (i->data.reuse && (!allocated || (!array && allocated->kind != MT_REF) ||
                    (mirValueObligations(unit, allocated->element).effective & (MIR_VALUE_DROP | MIR_VALUE_RELEASE))))
                    return false;
                if (i->data.upgrade) {
                    if (!allocated || allocated->kind != MT_REF || allocated->writable ||
                        !allocated->nullable || i->inputs.len != 3 || i->data.reuse) return false;
                    for (size_t n = 0; n < 3; n++)
                        if (!mirIntegerOperand(mirType(unit, (*(MirInst **)vecAt(&i->inputs, n))->typeId)))
                            return false;
                } else if (!array && i->inputs.len) {
                    if (i->inputs.len != 1 || !allocated || allocated->kind != MT_REF ||
                        !allocated->writable || allocated->nullable ||
                        !mirIntegerOperand(mirType(unit, (*(MirInst **)i->inputs.data)->typeId))) return false;
                }
                if (array && i->inputs.len != 1) return false;
                if (array && !mirArrayAllocation(unit, i->typeId, (*(MirInst **)i->inputs.data)->typeId))
                    return false;
            }
            if (variant && !verifyVariant(unit, i)) return false;
            if (i->opcode == MIR_VIEW) {
                if (i->inputs.len != 2 && i->inputs.len != 3) return false;
                const MirType *result = mirType(unit, i->typeId);
                MirInst **inputs = (MirInst **)i->inputs.data;
                const MirType *src = mirType(unit, inputs[0]->typeId);
                if (!mirIsView(result) || !src || (result->writable && !src->writable)) return false;
                if (i->data.singleton) {
                    if (src->kind != MT_REF || src->nullable || i->inputs.len != 3 ||
                        mirShape(unit, src->element) != MIR_PLAIN ||
                        mirValueObligations(unit, src->element).effective) return false;
                } else if (src->kind == MT_REF) {
                    if (src->nullable) return false;
                    src = mirType(unit, src->element);
                    if (!src || src->kind != MT_ARRAY) return false;
                } else if (!mirIsView(src)) return false;
                if (!result->element || src->element != result->element) return false;
                for (size_t k = 1; k < i->inputs.len; k++) {
                    const MirType *bound = mirType(unit, inputs[k]->typeId);
                    if (!bound || bound->kind != MT_BUILTIN) return false;
                }
            }
            if (i->opcode == MIR_CALL) {
                const MirCallSite *site = mirCallSite(unit, i);
                if (site->output && !mirOutputAccepts(unit, site->output, &i->inputs))
                    return false;
            }
        }
        if (terminal) {
            if (transition) return false;
        } else if (active != (p->yes ? p->yes->scope : 0) || (p->no && active != p->no->scope)) return false;
    }
    return verifySlots(unit, fn) && verifyJoins(unit, fn);
}

/** @brief Check the static data tree against the exact nominal layout. */
static bool verifyConstant(MirModule *m, MirTypeId id, const MirConstant *v) {
    const MirType *t = mirType(m, id);
    if (!t || (v->childCount && !v->children)) return false;
    if (v->kind == MC_FUNCTION) {
        const MirDecl *d = mirDecl(m, v->function - 1);
        if (v->childCount || !d || !d->addressed || d->emptyEnvironment || t->kind != MT_FUNCTION ||
            t->element != d->returnType || t->argCount != d->parameterTypes.len) return false;
        for (size_t k = 0; k < t->argCount; k++)
            if (t->argIds[k] != ((MirTypeId *)d->parameterTypes.data)[k]) return false;
        return true;
    }
    if (v->kind == MC_ZERO)
        return !v->childCount && !mirNeedsInit(m, id) && (scalarType(t) || (t->kind == MT_REF && t->nullable) ||
               mirShape(m, id) == MIR_PLAIN || mirZeroRecord(m, id) || mirZeroArray(m, id));
    if (scalarType(t)) {
        if (v->childCount) return false;
        if (t->name[0] == 'f') return v->kind == MC_REAL &&
                                      (strcmp(t->name, "f32") || isnan(v->real) || (double)(float)v->real == v->real);
        return v->kind == MC_BITS && (strcmp(t->name, "bool") || v->bits <= 1) &&
               (!t->allowed || keysAcceptBits(t->allowed, v->bits, mirPackedWidth(m, id), *t->name == 'i'));
    }
    if (t->kind == MT_BYTES) return !t->writable && v->kind == MC_STRING && !v->childCount && v->string;
    const MirRecord *record = mirRecord(m, id);
    const MirEnum *en = mirEnum(m, id);
    if (record) {
        if (v->kind != MC_FIELDS || v->childCount != record->count) return false;
    } else if (en) {
        if (v->kind != MC_VARIANT || v->tag >= en->count || v->childCount != en->variants[v->tag].count)
            return false;
    } else if (t->kind != MT_ARRAY || v->kind != MC_ARRAY || v->childCount > (size_t)t->length ||
               (v->childCount < (size_t)t->length && mirNeedsInit(m, t->element)))
        return false;
    for (size_t k = 0; k < v->childCount; k++) {
        MirTypeId child = record ? record->fields[k].type :
                          en ? en->variants[v->tag].payloadTypes[k] : t->element;
        if (!verifyConstant(m, child, &v->children[k])) return false;
    }
    return true;
}

/** @brief Recognize only a direct wrapper of a read-only byte slice.
 * Bare views, other elements and writable views have no representation here. */
bool mirPackedBlob(MirModule *m, MirTypeId id) {
    const MirRecord *r = mirRecord(m, id);
    if (!r || !r->nominalWrapper || r->count != 1 || r->ownsStorage) return false;
    const MirType *v = mirType(m, r->fields[0].type);
    if (!v || v->kind != MT_BYTES || v->writable) return false;
    const MirType *byte = mirType(m, v->element);
    return byte && byte->kind == MT_BUILTIN && !byte->nominal && byte->name && !strcmp(byte->name, "u8");
}

/** @brief All offsets in the fixed prefix are independent of actual byte
 * lengths. Each byte sequence contributes a 32-bit length here and appends
 * its contents, in field order, after the entire prefix. */
static size_t packedWidth(MirModule *m, MirTypeId id, size_t depth, bool *variable) {
    if (depth > 64) return 0;
    const MirType *t = mirType(m, id);
    if (!t || (mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE)) return 0;
    if (t->kind == MT_BUILTIN && t->name) {
        if (!strcmp(t->name, "bool")) return 1;
        if (!strcmp(t->name, "f32")) return 4;
        if (!strcmp(t->name, "f64")) return 8;
        if (t->name[0] != 'u' && t->name[0] != 'i') return 0;
        const char *bits = t->name + 1;
        return !strcmp(bits, "8") ? 1 : !strcmp(bits, "16") ? 2 :
               !strcmp(bits, "32") ? 4 : !strcmp(bits, "64") ? 8 : 0;
    }
    const MirEnum *en = mirEnum(m, id);
    if (en) {
        if (t->kind != MT_ENUM || !en->count) return 0;
        size_t max = 0;
        for (size_t j = 0; j < en->count; ++j) {
            const MirVariant *v = &en->variants[j];
            size_t width = 0;
            for (size_t k = 0; k < v->count; ++k) {
                size_t w = packedWidth(m, v->payloadTypes[k], depth + 1, variable);
                if (!w || w > UINT32_MAX - 4 - width) return 0;
                width += w;
            }
            if (width > max) max = width;
        }
        return 4 + max;
    }
    if (t->kind == MT_ARRAY) {
        size_t w = packedWidth(m, t->element, depth + 1, variable);
        if (!w || t->length <= 0 || (uint64_t)t->length > UINT32_MAX / w) return 0;
        return w * (size_t)t->length;
    }
    const MirRecord *record = mirRecord(m, id);
    if (!record) return 0;
    if (mirPackedBlob(m, id)) {
        if (variable) *variable = true;
        return 4;
    }
    size_t width = 0;
    for (size_t j = 0; j < record->count; j++) {
        size_t w = packedWidth(m, record->fields[j].type, depth + 1, variable);
        if (!w || width > UINT32_MAX - w) return 0;
        width += w;
    }
    return width ? width : 1; /* empty record */
}

/** @brief Only the build host needs to detach backing storage. */
bool mirPackedVariable(MirModule *m, MirTypeId id) {
    bool variable = false;
    return packedWidth(m, id, 0, &variable) && variable;
}

/** @brief Identify publication of a variable-length build-time value into its runner slot. */
bool mirSnapshotStore(MirModule *m, const MirInst *i) {
    if (!m->runnerSlots || i->opcode != MIR_STORE || i->place.kind != MP_GLOBAL ||
        i->place.globalId >= m->globals.len) return false;
    const MirGlobal *g = vecAt(&m->globals, i->place.globalId);
    return g->buildSlot && g->typeId == i->typeId && mirPackedVariable(m, g->typeId);
}

/** @brief Width of the fixed prefix. Validate the tail separately. */
size_t mirPackedWidth(MirModule *m, MirTypeId id) {
    return packedWidth(m, id, 0, NULL);
}

/** @brief Inspect constrained scalars after the complete shape has been checked. */
static bool packedFields(MirModule *m, MirTypeId id, const unsigned char *bytes, size_t *tail) {
    if (mirPackedBlob(m, id)) {
        uint32_t n = 0;
        for (unsigned j = 0; j < 4; ++j) n |= (uint32_t)bytes[j] << (8*j);
        if (n > *tail) return false;
        *tail -= n;
        return true;
    }
    const MirType *t = mirType(m, id);
    const MirRecord *record = mirRecord(m, id);
    if (record) {
        if (!record->count) return !*bytes;
        for (size_t j = 0; j < record->count; j++) {
            MirTypeId field = record->fields[j].type;
            if (!packedFields(m, field, bytes, tail)) return false;
            bytes += mirPackedWidth(m, field);
        }
        return true;
    }
    if (t->kind == MT_ARRAY) {
        const MirType *element = mirType(m, t->element);
        if (!element->allowed && element->kind == MT_BUILTIN && (element->name[0] == 'u' || element->name[0] == 'i'))
            return true;
        size_t stride = mirPackedWidth(m, t->element);
        for (int64_t j = 0; j < t->length; j++, bytes += stride)
            if (!packedFields(m, t->element, bytes, tail)) return false;
        return true;
    }
    if (t->kind == MT_BUILTIN && t->name[0] != 'f') {
        if (!strcmp(t->name, "bool") && *bytes > 1) return false;
        if (!t->allowed) return true;
    }
    size_t width = mirPackedWidth(m, id);
    const MirEnum *en = mirEnum(m, id);
    if (en) {
        uint32_t tag = 0;
        for (unsigned j = 0; j < 4; ++j) tag |= (uint32_t)bytes[j] << (8*j);
        if (tag >= en->count) return false;
        size_t offset = 4;
        const MirVariant *v = &en->variants[tag];
        for (size_t j = 0; j < v->count; ++j) {
            if (!packedFields(m, v->payloadTypes[j], bytes + offset, tail)) return false;
            offset += mirPackedWidth(m, v->payloadTypes[j]);
        }
        while (offset < width) if (bytes[offset++]) return false;
        return true;
    }
    uint64_t bits = 0;
    for (size_t i = 0; i < width; i++) bits |= (uint64_t)bytes[i] << (8 * i);
    if (t->allowed) return keysAcceptBits(t->allowed, bits, width, *t->name == 'i');
    uint64_t mask = width == 4 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
    return (bits & mask) != mask;
}

/** @brief Refuse corrupt data before any C object is constructed. */
bool mirPackedValid(MirModule *m, MirTypeId id, const unsigned char *data, size_t length) {
    size_t prefix = mirPackedWidth(m, id);
    if (!data || !prefix || prefix > length || length > UINT32_MAX) return false;
    size_t tail = length - prefix;
    return packedFields(m, id, data, &tail) && tail == 0;
}

/** @brief Decode one validated scalar or nullary tag. Keeping the target type
 * separate allows the same bits to represent distinct nominal values. */
MirConstant mirPackedScalar(MirModule *m, MirTypeId id, const unsigned char *bytes) {
    const MirType *t = mirType(m, id);
    size_t width = mirPackedWidth(m, id);
    uint64_t bits = 0;
    if (!t || !bytes || !width || width > 8 || (t->kind != MT_BUILTIN && t->kind != MT_ENUM))
        return (MirConstant){0};
    for (size_t i = 0; i < width; ++i) bits |= (uint64_t)bytes[i] << (8*i);
    if (t->kind == MT_ENUM) return (MirConstant){.kind = MC_VARIANT, .tag = bits};
    if (!strcmp(t->name, "f32")) {
        uint32_t raw = (uint32_t)bits;
        float f;
        memcpy(&f, &raw, sizeof f);
        return (MirConstant){.kind = MC_REAL, .real = f};
    }
    if (!strcmp(t->name, "f64")) {
        double f;
        memcpy(&f, &bits, sizeof f);
        return (MirConstant){.kind = MC_REAL, .real = f};
    }
    return (MirConstant){.kind = MC_BITS, .bits = bits};
}

/** @brief Check the source-independent C signature, including a by-value
 * layout promise. Inline C is the only boundary splitting a slice. */
static bool cValue(MirModule *m, Vec *seen, MirTypeId id, bool ret, bool split, bool field) {
    const MirType *t = mirType(m, id);
    if (!t) return false;
    if (t->kind == MT_REF) {
        for (size_t n = 0; t && t->kind == MT_REF; ++n) {
            if (n >= m->types.len) return false;
            id = t->element;
            t = mirType(m, id);
        }
        if (!t || t->kind != MT_FUNCTION) return true;
    }
    if (t->kind == MT_VOID) return ret;
    if (t->kind == MT_BUILTIN) return true;
    if (mirIsView(t)) return field || (!ret && split);
    if (field && t->kind == MT_ARRAY)
        return t->element < id && cValue(m, seen, t->element, false, false, true);
    if (t->kind == MT_RECORD && !field && !t->fixedLayout) return false;
    if (t->kind != MT_RECORD && t->kind != MT_FUNCTION) return field;
    for (size_t j = 0; j < seen->len; j++)
        if (*(MirTypeId *)vecAt(seen, j) == id) return true;
    *(MirTypeId *)vecPush(seen) = id;
    if (t->kind == MT_RECORD) {
        const MirRecord *r = mirRecord(m, id);
        if (!r) return false;
        for (size_t j = 0; j < r->count; j++)
            if (!cValue(m, seen, r->fields[j].type, false, false, true)) return false;
        return true;
    }
    if (!cValue(m, seen, t->element, true, false, false)) return false;
    for (size_t j = 0; j < t->argCount; j++)
        if (!cValue(m, seen, t->argIds[j], false, false, false)) return false;
    return true;
}

/** @brief Verify foreign declaration provenance before interpreting its masks. */
static bool verifyBoundary(MirModule *m, const MirDecl *d) {
    const MirBoundary *c = d->boundary;
    if (!c) return true; /* an unresolved declaration carries no proof */
    if (d->abi != MIR_ABI_C || !c->symbol || !*c->symbol || c->thread > 1 ||
        !boundaryMasksFit(c, d->parameterTypes.len) || (c->symbol[0] >= '0' && c->symbol[0] <= '9')) return false;
    for (const char *s = c->symbol; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
              (*s >= '0' && *s <= '9') || *s == '_')) return false;
    if (c->exported) {
        if (c->body || d->kind != MIR_DECL_FUNCTION || d->bodyId == SIZE_MAX) return false;
    } else if (d->bodyId != SIZE_MAX ||
               (c->body ? d->kind != MIR_DECL_FUNCTION : d->kind != MIR_DECL_EXTERN)) return false;
    Vec seen;
    vecInit(&seen, m->arena, sizeof(MirTypeId));
    if (!cValue(m, &seen, d->returnType, true, false, false)) return false;
    if (c->ends && (!c->specified || c->exported || !d->parameterTypes.len ||
                    ((c->addresses | c->contents) & 1u) ||
                    mirType(m, *(MirTypeId *)d->parameterTypes.data)->kind != MT_REF)) return false;
    if (c->ownedResult && (!c->specified || c->exported || !c->freshResult ||
                           mirType(m, d->returnType)->kind != MT_REF)) return false;
    for (size_t k = 0; k < d->parameterTypes.len; k++) {
        if (c->body && (!c->parameters || !c->parameters[k])) return false;
        if (!cValue(m, &seen, ((const MirTypeId *)d->parameterTypes.data)[k], false, c->body != NULL, false)) return false;
    }
    return true;
}

/** @brief Verify the closed target set independently of call-site overload resolution. */
static bool verifyDispatch(MirModule *m, const MirDecl *d) {
    const MirDispatch *table = d->dispatch;
    const MirType *receiver = mirType(m, table->receiver);
    const MirEnum *family = mirEnum(m, table->receiver);
    if (!family || !receiver || (receiver->kind != MT_DYNAMIC && receiver->kind != MT_ANY) ||
        table->count != family->count || !table->targets || table->targets[0] != SIZE_MAX ||
        !d->parameterTypes.len || *(MirTypeId *)d->parameterTypes.data != table->receiver ||
        d->bodyId >= m->bodies.len || d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE ||
        mirInstance(m, d->id)->receiver != table->receiver) return false;
    for (size_t k = 1; k < table->count; k++) {
        if (table->targets[k] == SIZE_MAX && receiver->kind == MT_ANY) continue;
        const MirDecl *target = mirDecl(m, table->targets[k]);
        if (!target || target->dispatch || target->parameterTypes.len != d->parameterTypes.len ||
            (receiver->kind == MT_DYNAMIC && target->returnType != d->returnType)) return false;
        const MirType *payload = mirType(m, family->variants[k].payloadTypes[0]);
        const MirType *self = mirType(m, *(MirTypeId *)target->parameterTypes.data);
        if (!self || self->kind != MT_REF || self->nullable || self->element != payload->element ||
            (self->writable && !table->writable)) return false;
        for (size_t n = 1; n < d->parameterTypes.len; n++)
            if (((const MirTypeId *)d->parameterTypes.data)[n] !=
                ((const MirTypeId *)target->parameterTypes.data)[n]) return false;
    }
    return true;
}

/** @brief Match the published targets against the executable direct edges.
 * Verify after the body so all projection inputs are known to be well formed. */
static bool verifyDispatchEdges(MirModule *m, MirBody *fn) {
    const MirDispatch *table = fn->decl->dispatch;
    const MirEnum *family = mirEnum(m, table->receiver);
    bool *seen = arenaAllocZero(m->arena, table->count * sizeof *seen);
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *block = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < block->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&block->code, k);
            if (i->opcode != MIR_CALL || !i->inputs.len) continue;
            MirInst *self = *(MirInst **)vecAt(&i->inputs, 0);
            if (self->opcode != MIR_PAYLOAD || (*(MirInst **)self->inputs.data)->typeId != table->receiver)
                continue;
            size_t tag = mirVariantIndex(family, self->name);
            const MirCallSite *site = mirCallSite(m, i);
            if (tag >= table->count || seen[tag] || !site || site->kind != MIR_CALL_DIRECT ||
                site->declId != table->targets[tag]) return false;
            seen[tag] = true;
        }
    }
    for (size_t j = 1; j < table->count; j++)
        if (seen[j] != (table->targets[j] != SIZE_MAX)) return false;
    return true;
}

/** @brief Match a resumable body's signature to its private activation
 * and to a member of the published handle family. */
static bool verifyStep(MirModule *m, const MirDecl *d) {
    const MirType *h = mirType(m, d->resumes);
    const MirType *ret = mirType(m, d->returnType);
    if (d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE || d->bodyId >= m->bodies.len ||
        d->addressed || d->yieldType || d->parameterTypes.len != 3 || !h || h->kind != MT_COROUTINE ||
        !ret || ret->kind != MT_BUILTIN || !ret->name || strcmp(ret->name, "bool")) return false;
    const MirTypeId *p = (const MirTypeId *)d->parameterTypes.data;
    const MirType *self = mirType(m, p[0]);
    if (!self || self->kind != MT_REF || self->nullable || !self->writable ||
        p[1] != h->argIds[0] || p[2] != d->returnType) return false;
    const MirRecord *env = mirRecord(m, self->element);
    if (!env || env->activation != d->id+1 || !env->count || env->fields[0].type != h->argIds[1])
        return false;
    const MirEnum *layout = mirEnum(m, d->resumes);
    for (size_t j = 1; j < layout->count; j++)
        if (layout->variants[j].payloadTypes[0] == p[0]) return true;
    return false;
}

/** @brief Closing never re-enters a suspension. Every published result
 * must be written to the active environment before the step returns. */
static bool verifySuspensions(MirModule *m, MirBody *fn) {
    const MirTypeId *params = (const MirTypeId *)fn->decl->parameterTypes.data;
    const MirRecord *env = mirRecord(m, mirType(m, params[0])->element);
    bool *seen = arenaAllocZero(m->arena, fn->blocks.len * sizeof *seen);
    MirBlock **work = arenaAlloc(m->arena, fn->blocks.len * sizeof *work);
    size_t pending = 0;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (b->term == MIR_RETURN && (!b->value || b->value->opcode != MIR_BOOL ||
            b->value->typeId != fn->decl->returnType || b->value->data.boolean)) return false;
        if (b->term != MIR_SUSPEND) continue;
        if (!b->code.len) return false;
        const MirInst *store = *(MirInst **)vecAt(&b->code, b->code.len-1);
        const MirInst *self = store->place.base;
        if (store->opcode != MIR_STORE || store->value != b->value || store->place.kind != MP_FIELD ||
            store->typeId != env->fields[0].type || !store->place.key ||
            strcmp(store->place.key, env->fields[0].name) || !self || self->opcode != MIR_LOAD ||
            self->place.kind != MP_LOCAL || self->typeId != params[0] ||
            strcmp(self->place.key, ((MirParam *)fn->params.data)[0].binding)) return false;
        if (!seen[b->no->id]) {
            seen[b->no->id] = true;
            work[pending++] = b->no;
        }
    }
    while (pending) {
        MirBlock *b = work[--pending];
        if (b->term == MIR_SUSPEND) return false;
        MirBlock *next[] = {b->yes, b->no};
        for (size_t k = 0; k < 2; k++)
            if (next[k] && !seen[next[k]->id]) {
                seen[next[k]->id] = true;
                work[pending++] = next[k];
            }
    }
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode == MIR_QUIESCE && mirGroup(fn, i->data.arenaId) &&
                i->data.cancel != seen[j]) return false;
        }
    }
    return true;
}

/** @brief Each control path that exits a structured group has passed
 * exactly one join. A merge must agree on whether work can still start. */
static bool verifyGroups(MirModule *m, MirBody *fn) {
    if (!fn->groups.len) return true;
    enum { UNSEEN, OUTSIDE, RUNNING, JOINED };
    unsigned char *state = arenaAlloc(m->arena, fn->blocks.len);
    MirBlock **queue = arenaAlloc(m->arena, fn->blocks.len * sizeof *queue);
    for (size_t j = 0; j < fn->groups.len; j++) {
        const MirGroup *g = vecAt(&fn->groups, j);
        if (!g->scope || g->scope >= fn->parents.len || g->kind == MIR_GROUP_NONE ||
            g->kind > MIR_GROUP_NURSERY || (g->kind == MIR_GROUP_NURSERY && fn->decl->resumes))
            return false;
        for (size_t n = 0; n < j; n++)
            if (((MirGroup *)vecAt(&fn->groups, n))->scope == g->scope) return false;
        memset(state, UNSEEN, fn->blocks.len);
        state[0] = OUTSIDE;
        queue[0] = *(MirBlock **)fn->blocks.data;
        size_t tail = 1;
        for (size_t head = 0; head < tail; head++) {
            MirBlock *b = queue[head];
            unsigned char active = state[b->id];
            for (size_t k = 0; k < b->code.len; k++) {
                const MirInst *i = *(MirInst **)vecAt(&b->code, k);
                const MirCallSite *call = mirCallSite(m, i);
                if (call && call->group == g->scope && active != RUNNING) return false;
                if (i->opcode == MIR_AWAIT && g->kind == MIR_GROUP_NURSERY && active == JOINED)
                    return false;
                if (i->opcode == MIR_ARENA_ENTER && i->data.arenaId == g->scope) {
                    if (active != OUTSIDE) return false;
                    active = RUNNING;
                } else if (i->opcode == MIR_QUIESCE && i->data.arenaId == g->scope) {
                    if (active != RUNNING) return false;
                    active = JOINED;
                } else if (i->opcode == MIR_ARENA_EXIT && i->data.arenaId == g->scope) {
                    if (active != JOINED) return false;
                    active = OUTSIDE;
                }
            }
            if (b->term == MIR_RETURN && active != OUTSIDE) return false;
            MirBlock *next[] = {b->yes, b->no};
            for (size_t k = 0; k < 2; k++) {
                MirBlock *p = next[k];
                if (!p || state[p->id] == active) continue;
                if (state[p->id] != UNSEEN) return false;
                state[p->id] = active;
                queue[tail++] = p;
            }
        }
    }
    return true;
}

/** @brief Check consistency of module tables, declarations, bodies, control flow and typed
 * instructions. */
bool mirVerify(MirModule *unit) {
    if (unit->types.len != unit->obligations.len) return false;
    if (unit->types.len != unit->records.len || unit->types.len != unit->enums.len) return false;
    for (size_t j = 1; j < unit->types.len; j++) {
        MirValueObligations facts = mirValueObligations(unit, j);
        if (facts.declared & ~facts.effective) return false;
        const MirType *t = mirType(unit, j);
        const MirEnum *layout = mirEnum(unit, j);
        if (!!t->nominal != !!t->scalarParent) return false;
        if (t->scalarParent) {
            const MirType *parent = mirType(unit, t->scalarParent);
            if (t->scalarParent >= j || !scalarType(t) || !scalarType(parent) ||
                (parent->nominal && (t->unaryOps & ~parent->unaryOps)) ||
                strcmp(t->name, parent->name) || (parent->hiddenRepresentation && !t->hiddenRepresentation)) return false;
        }
        if (t->kind == MT_COROUTINE && (t->argCount != 2 || !t->argIds ||
            !t->argIds[0] || !t->argIds[1] || t->argIds[0] >= j || t->argIds[1] >= j)) return false;
        if (t->kind == MT_DYNAMIC || t->kind == MT_ANY || t->kind == MT_COROUTINE) {
            if (!layout || !layout->hasRefs || !validEnum(unit, layout, false) ||
                layout->variants[0].count || strcmp(layout->variants[0].name, "$empty")) return false;
            for (size_t k = 1; k < layout->count; k++) {
                const MirVariant *v = &layout->variants[k];
                if (v->count != 1 || !v->refKeys || !v->refKeys[0]) return false;
                const MirType *p = mirType(unit, v->payloadTypes[0]);
                if (!p || p->kind != MT_REF || !p->writable || p->nullable ||
                    (mirValueObligations(unit, p->element).effective & MIR_VALUE_RESOURCE)) return false;
                if (t->kind == MT_COROUTINE) {
                    const MirRecord *env = mirRecord(unit, p->element);
                    const MirDecl *step = env && env->activation ? mirDecl(unit, env->activation-1) : NULL;
                    if (!step || step->resumes != j || !step->parameterTypes.len ||
                        *(MirTypeId *)step->parameterTypes.data != v->payloadTypes[0]) return false;
                }
                for (size_t h = 1; h < k; h++)
                    if (layout->variants[h].payloadTypes[0] == v->payloadTypes[0]) return false;
            }
        } else if (layout && (t->kind != MT_ENUM || !validEnum(unit, layout, false))) return false;
        const MirRecord *record = mirRecord(unit, j);
        if (record) {
            if (t->kind != MT_RECORD || (record->nominalWrapper && record->count != 1)) return false;
            for (size_t k = 0; k < record->count; k++)
                if (!record->fields[k].name || !mirType(unit, record->fields[k].type) ||
                    isNever(unit, record->fields[k].type)) return false;
        }
        if (t->kind <= MT_UNKNOWN || t->kind > MT_NEVER || t->element >= j) return false;
        if (isNever(unit, t->element)) return false;
        if (t->argCount && !t->argIds) return false;
        for (size_t k = 0; k < t->argCount; k++) if (t->argIds[k] >= j) return false;
    }
    for (size_t j = 0; j < unit->modules.len; j++)
        if (!*(const char **)vecAt(&unit->modules, j)) return false;
    for (size_t j = 0; j < unit->globals.len; j++) {
        const MirGlobal *g = vecAt(&unit->globals, j);
        const MirType *t = mirType(unit, g->typeId);
        if (!g->name || g->moduleId >= unit->modules.len ||
            (g->owner != SIZE_MAX && g->owner >= unit->bodies.len) ||
            (g->declaredConstant && g->writable) || !t) return false;
        if (g->runnerSource) {
            /* The placeholder has no language value yet. Its producer also
             * supplies the dependency edge that orders build-time reads. */
            if (!unit->runnerSlots || g->buildSlot || !g->writable || g->owner != SIZE_MAX ||
                g->initial.kind != MC_ZERO || g->initial.childCount ||
                g->runnerSource > unit->globals.len) return false;
            const MirGlobal *source = vecAt(&unit->globals, g->runnerSource - 1);
            if (!source->buildSlot || !source->anonymousValue || source->typeId != g->typeId) return false;
        } else if (!g->buildSlot && !verifyConstant(unit, g->typeId, &g->initial)) return false;
        if (g->buildSlot) {
            /* This slot is initialized by a job or a packed value. Its
             * empty descriptor does not construct a language zero value. */
            if (g->initial.childCount) return false;
            if (g->initial.kind != MC_ZERO || g->owner != SIZE_MAX || !mirPackedWidth(unit, g->typeId)) return false;
            if (unit->runnerSlots && (!g->writable || g->buildSlot > unit->runnerSlots || g->packedBytes)) return false;
            if (g->packedBytes && !mirPackedValid(unit, g->typeId, g->packedBytes, g->byteCount)) return false;
        } else if (g->packedBytes) return false;
        if (!g->packedBytes && g->byteCount) return false;
        if (!!g->cleanup != !!(mirValueObligations(unit, g->typeId).effective & MIR_VALUE_RELEASE)) return false;
        if (g->cleanup) {
            if (g->cleanup > unit->declarations.len || g->cleanup > unit->instances.len) return false;
            const MirDecl *d = mirDecl(unit, g->cleanup - 1);
            if (!d || !d->completeRelease || d->bodyId >= unit->bodies.len ||
                mirInstance(unit, g->cleanup - 1)->receiver != g->typeId) return false;
        }
    }
    if (unit->instances.len != unit->declarations.len) return false;
    for (size_t j = 0; j < unit->declarations.len; j++) {
        MirInstance *inst = vecAt(&unit->instances, j);
        if (inst->family > j || mirInstance(unit, inst->family)->family != inst->family ||
            !validType(unit, inst->receiver)) return false;
        for (size_t k = 0; k < inst->arguments.len; k++) {
            MirTypeId arg = *(MirTypeId *)vecAt(&inst->arguments, k);
            if (!validType(unit, arg)) return false;
            if (inst->values && inst->values[k].present) {
                const MirType *type = mirType(unit, arg);
                if (!type || type->kind != MT_BUILTIN || !type->name) return false;
                if (!strcmp(type->name, "bool")) {
                    if ((uint64_t)inst->values[k].number > 1) return false;
                } else if (strcmp(type->name, "i64")) return false;
            }
        }
        MirDecl *d = *(MirDecl **)vecAt(&unit->declarations, j);
        if (!d || d->id != j || !d->name || d->kind > MIR_DECL_BUILTIN ||
            (unsigned)d->inlinePolicy > MIR_INLINE_NEVER ||
            (d->inlinePolicy != MIR_INLINE_DEFAULT && d->kind != MIR_DECL_FUNCTION) ||
            d->abi > MIR_ABI_C || !validType(unit, d->returnType) || !validType(unit, d->yieldType)) return false;
        if (d->command && (!*d->command || !d->commandModule || !d->description ||
            d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE || d->parameterTypes.len > 1 ||
            d->bodyId >= unit->bodies.len || d->closure || d->yieldType)) return false;
        if (d->dispatch && !verifyDispatch(unit, d)) return false;
        if (d->resumes && !verifyStep(unit, d)) return false;
        if (d->yieldType) {
            const MirType *handle = mirType(unit, d->returnType);
            if (!handle || handle->kind != MT_COROUTINE || d->yieldType != handle->argIds[1]) return false;
        }
        if (d->checkedHandle) {
            if (!d->parameterTypes.len) return false;
            const MirType *h = mirType(unit, *(MirTypeId *)d->parameterTypes.data);
            if (!h || h->kind != MT_COROUTINE) return false;
        }
        if (d->closure) {
            if (d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE ||
                d->bodyId >= unit->bodies.len || !d->parameterTypes.len) return false;
            const MirType *env = mirType(unit, *(MirTypeId *)d->parameterTypes.data);
            const MirRecord *record = env && env->kind == MT_REF ? mirRecord(unit, env->element) : NULL;
            if (!record || env->nullable || env->writable != (record->mutableCaptures != NULL)) return false;
        }
        if (d->incomingBindings && (d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE ||
            d->resourceHook || d->addressed || d->bodyId >= unit->bodies.len)) return false;
        if (isNever(unit, d->returnType) &&
            (d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE || d->bodyId >= unit->bodies.len))
            return false;
        if (d->completeRelease) {
            const MirType *ret = mirType(unit, d->returnType);
            if (!d->releaseHook || !d->resourceHook || d->abi != MIR_ABI_NATIVE ||
                d->bodyId >= unit->bodies.len || d->parameterTypes.len != 1 ||
                !ret || ret->kind != MT_VOID) return false;
            const MirType *ptr = mirType(unit, *(MirTypeId *)d->parameterTypes.data);
            if (!ptr || ptr->kind != MT_REF || !ptr->writable || ptr->nullable ||
                ptr->element != inst->receiver ||
                !(mirValueObligations(unit, ptr->element).effective & MIR_VALUE_RELEASE)) return false;
        }
        if (!verifyBoundary(unit, d)) return false;
        if (d->output && (d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE ||
                          d->output > MIR_IO_ERR)) return false;
        if (d->primitive && (d->kind != MIR_DECL_BUILTIN || d->abi != MIR_ABI_UNKNOWN ||
                             (unsigned)d->primitive >= PRIM_COUNT ||
                             mirDecl(unit, inst->family)->primitive != d->primitive)) return false;
        if (d->primitive && d->primitive <= PRIM_WEAK_UPGRADE &&
            !primitiveSignature(unit, d, inst)) return false;
        if (d->primitive == PRIM_FLOAT_BITS && (d->parameterTypes.len != 1 ||
            !floatBitsSignature(unit, d->returnType, *(MirTypeId *)d->parameterTypes.data))) return false;
        if (d->primitive == PRIM_MUL_FULL64) {
            const MirTypeId *args = (const MirTypeId *)d->parameterTypes.data;
            if (d->parameterTypes.len != 2 || !productSignature(unit, d->returnType, args[0], args[1]))
                return false;
        }
        if (d->primitive == PRIM_BYTE_VIEW) {
            const MirType *r = mirType(unit, d->returnType);
            if (!r || r->kind != MT_BYTES || !r->writable || d->parameterTypes.len != 2) return false;
            const MirTypeId *types = (const MirTypeId *)d->parameterTypes.data;
            const MirType *p = mirType(unit, types[0]);
            if (!p || p->kind != MT_REF || p->nullable || p->element != r->element ||
                !mirIntegerOperand(mirType(unit, types[1]))) return false;
        }
        if (d->validateAccess && !d->invalidatedField) return false;
        if (d->invalidatedField) {
            if (!d->parameterTypes.len || d->resourceHook || d->kind != MIR_DECL_FUNCTION) return false;
            const MirType *self = mirType(unit, *(MirTypeId *)d->parameterTypes.data);
            if (!self || self->kind != MT_REF || !self->writable || self->nullable) return false;
            const MirRecord *record = mirRecord(unit, self->element);
            size_t field = mirFieldIndex(record, d->invalidatedField);
            if (field == SIZE_MAX) return false;
            const MirType *view = mirType(unit, record->fields[field].type);
            if (!mirIsView(view) || !view->writable) {
                if (!view || view->kind != MT_ARRAY || !d->validateAccess ||
                    !record->checkedArrays || !record->checkedArrays[field]) return false;
            }
        }
        if (d->kind == MIR_DECL_EXTERN && d->abi != MIR_ABI_C) return false;
        if (d->bodyId != SIZE_MAX && (d->kind != MIR_DECL_FUNCTION ||
            d->bodyId >= unit->bodies.len ||
            ((MirBody *)vecAt(&unit->bodies, d->bodyId))->decl != d)) return false;
        for (size_t k = 0; k < d->parameterTypes.len; k++) {
            MirTypeId type = *(MirTypeId *)vecAt(&d->parameterTypes, k);
            if (!validType(unit, type) || isNever(unit, type)) return false;
        }
    }
    bool *seen = arenaAllocZero(unit->arena, (1 + unit->instructionCount) * sizeof(bool));
    for (size_t j = 0; j < unit->bodies.len; j++) {
        MirBody *fn = vecAt(&unit->bodies, j);
        if (fn->id != j || !fn->blocks.len || !verify(unit, fn, seen)) return false;
        if (!verifyGroups(unit, fn)) return false;
        if (fn->decl->dispatch && !verifyDispatchEdges(unit, fn)) return false;
        if (fn->decl->resumes && !verifySuspensions(unit, fn)) return false;
    }
    return true;
}

/** @brief Advance the module revision after mutation so the analysis manager can discard stale
 * facts. */
void mirChanged(MirModule *unit) {
    unit->revision++;
}

/** @brief Identify binary operations that dereference byte views. */
bool mirReadsBytes(MirModule *m, const MirInst *i) {
    if (i->opcode != MIR_BINARY || i->inputs.len != 2 || strcmp(i->name, "==")) return false;
    MirInst *const *args = (MirInst *const *)i->inputs.data;
    return mirType(m, args[0]->typeId)->kind == MT_BYTES && mirType(m, args[1]->typeId)->kind == MT_BYTES;
}
