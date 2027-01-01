/* Procedure-local semantic reuse. The serial form contains no AST addresses,
 * symbol IDs, source offsets, or generated names. Always rebuild these against
 * the current parse. The enclosing action binds the executable, target, options,
 * environment and package graph. Extensions must account for every new read
 * of external state and every persistent fact produced by the checker. */
#include "check_internal.h"
#include "plan.h"
#include "typelayer.h"
#include "sha256.h"
#include <string.h>

enum { HASH_SIZE = 32, BUCKETS = 4096, MAX_DEPTH = 256, CONV_CHECK = 0x80 };

typedef struct Entry {
    struct Entry *next;
    const char *key, *types;
    uint32_t factCount;
} Entry;

typedef enum { ENTER, LEAVE, EXPR, BIND, CALL, COMPOUND } Operation;
typedef struct {
    Operation op;
    FuncDef *expectedFunction;
    uint32_t targetFact; /* COMPOUND has an identifier as its first operand */
    union { Expr *expr; Stmt *stmt; };
} Step;

typedef struct ProcedureCache {
    Entry *buckets[BUCKETS];
    Buf syntax, results;
    Vec steps, names;
    unsigned char key[HASH_SIZE];
    Checker *checker;
    unsigned calls, callers, nominal, nominalCount;
    Type *localTypes[CONV_CHECK];
    bool transport, sdkOnly;
    unsigned sdkChecked, sdkReused;
    FuncDef *pending;
    unsigned checked, reused, recorded, instances;
    int warnings, diagnostics;
    uint32_t factCount;
} ProcedureCache;

/** @brief Choose the chain using the first two digest bytes. */
static unsigned bucket(const char *key) {
    return (((unsigned char)key[0] << 8) | (unsigned char)key[1]) % BUCKETS;
}

/** @brief Index only complete records. Validate type IDs during probing. A damaged
 * snapshot costs one normal compilation. Its bytes live in the module arena. */
void checkProceduresBegin(TypeTable *tt, const char *data, size_t length, bool sdkOnly) {
    ProcedureCache *p = arenaAllocZero(tt->arena, sizeof(*p));
    tt->procedures = p;
    p->sdkOnly = sdkOnly;
    bufInit(&p->syntax, tt->arena);
    bufInit(&p->results, tt->arena);
    vecInit(&p->steps, tt->arena, sizeof(Step));
    vecInit(&p->names, tt->arena, sizeof(const char *));
    const size_t header = HASH_SIZE + sizeof(uint32_t);
    while (length) {
        if (length < header) goto invalid;
        uint32_t n;
        memcpy(&n, data + HASH_SIZE, sizeof(n));
        if (n > length - header) goto invalid;
        unsigned slot = bucket(data);
        Entry *e = arenaAllocZero(tt->arena, sizeof(*e));
        *e = (Entry){p->buckets[slot], data, data + header, n};
        p->buckets[slot] = e;
        length -= header + n;
        data += header + n;
    }
    return;
invalid:
    memset(p->buckets, 0, sizeof(p->buckets));
}

/** @brief Summarize body work separately from whole-module cache hits. */
const Buf *checkProceduresEnd(TypeTable *tt, Buf *summary) {
    ProcedureCache *p = tt->procedures;
    bufPrintf(summary, "{\"checked\":%u,\"reused\":%u,\"recorded\":%u,\"instances_reused\":%u,\"callers_reused\":%u,\"nominal_reused\":%u",
              p->checked, p->reused, p->recorded, p->instances, p->callers, p->nominal);
    if (p->sdkOnly) {
        bufPrintf(summary, ",\"sdk_checked\":%u,\"sdk_reused\":%u",p->sdkChecked,p->sdkReused);
    }
    bufPutc(summary,'}');
    tt->procedures = NULL;
    return &p->results;
}

/** @brief Only canonical, non-nominal machine scalars have stable local IDs. */
static int scalarID(TypeTable *tt, Type *t) {
    if (!t || t->kind != TY_BUILTIN) return -1;
    if (t->scalarBase) {
        ProcedureCache *p = tt->procedures;
        for (unsigned i = 0; i < p->nominalCount; ++i)
            if (p->localTypes[i] == t) return (int)(tt->builtins.len+i);
        return -1;
    }
    Type **types = (Type **)tt->builtins.data;
    for (size_t i = 0; i < tt->builtins.len; i++)
        if (types[i] == t) return (int)i;
    return -1;
}

/** @brief Encode strings including the terminator. Source names never contain NUL. */
static void word(ProcedureCache *p, const char *s) {
    bufPutn(&p->syntax, s ? s : "", s ? strlen(s) + 1 : 1);
}

/** @brief Intern a nominal type in signature order, including its entire
 * representation chain. Only transport and declared unary forwarding reuse
 * these facts. Constructors, custom operators and domains are checked afresh. */
static int signatureType(ProcedureCache *p, Type *t) {
    TypeTable *tt = p->checker->tt;
    int id = scalarID(tt, t);
    if (id >= 0 || !t || t->kind != TY_BUILTIN || !t->scalarBase ||
        tt->builtins.len + p->nominalCount >= CONV_CHECK) return id;
    bufPutc(&p->syntax, (char)0xff);
    unsigned depth = 0;
    for (Type *n = t; n->scalarBase; n = n->scalarParent) {
        TypeDef *td = n->edef;
        if (!td || ++depth > MAX_DEPTH || td->predicate || !n->scalarParent) return -1;
        word(p, n->name);
        word(p, td->modName);
        bufPutc(&p->syntax, td->sealed);
        bufPutc(&p->syntax, td->isPrivate);
        bufPutc(&p->syntax, n->unaryOps);
    }
    bufPutc(&p->syntax, 0);
    word(p, t->scalarBase->name);
    id = (int)(tt->builtins.len + p->nominalCount);
    p->localTypes[p->nominalCount++] = t;
    return id;
}

/** @brief Decode a result in the current compilation only. */
static Type *decode(ProcedureCache *p, unsigned char byte) {
    size_t id = byte & (CONV_CHECK-1);
    Vec *v = &p->checker->tt->builtins;
    if (id < v->len) return *(Type **)vecAt(v, id);
    id -= v->len;
    return id < p->nominalCount ? p->localTypes[id] : NULL;
}

/** @brief Reject every free variable, even a currently constant global. */
static bool localName(ProcedureCache *p, const char *name) {
    const char **names = (const char **)p->names.data;
    for (size_t i = p->names.len; i; --i)
        if (!strcmp(names[i-1], name)) return true;
    return false;
}

/** @brief Record structural input and the exact order of results to restore.
 * Tree shape is prefix-coded. Each opcode has fixed arity. Literal spelling
 * matters for contextual conversions, including large and synthetic values. */
static bool expression(ProcedureCache *p, Expr *e, unsigned depth) {
    if (!e || depth > MAX_DEPTH || e->typeArg || e->stageValue || e->stageBody ||
        e->prefix != PREFIX_NONE || e->type || e->isSpawn || e->fromMethod || e->fromTarget)
        return false;
    bufPutc(&p->syntax, (char)e->kind);
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
        bufPutn(&p->syntax, (const char *)&e->u.ival, sizeof(e->u.ival));
        word(p, e->u.digits);
        break;
    case EX_BOOL:
        bufPutc(&p->syntax, e->u.bval);
        break;
    case EX_IDENT:
        if (anQualified(e) || !localName(p, e->u.ident.name)) return false;
        word(p, e->u.ident.name);
        break;
    case EX_CALL: {
        /* Resolve only unambiguous, ordinary scalar calls. Recheck the call
         * itself (including arguments) against the current scopes on replay.
         * Its implementation is not an input to the surrounding arithmetic. */
        Checker *c = p->checker;
        Expr *id = e->u.call.callee;
        if (!id || id->kind != EX_IDENT || id->typeArg || id->type ||
            !id->u.ident.name || localName(p, id->u.ident.name) || lookup(c, id->u.ident.name))
            return false;
        FuncDef *f = findFunc(c, id->u.ident.name);
        const char *home = ttExpressionModule(e, c->curFunc->modName);
        if (!f || !f->body || f->owner || f->reserved || f->isPrivate || f->isComptime ||
            f->codeProcedure || f->typeProcedure || f->typeParams.len || f->buildParams.len ||
            f->isNurseryBlock || f->isBuiltin || planIsCoro(f) || planIsParWorker(f) ||
            f->params.len != e->u.call.args.len ||
            (f->modName && !anQualified(e)) ||
            (!f->modName && home && *home)) return false;
        int result = signatureType(p, f->ret);
        if (result < 0) return false;
        word(p, f->name);
        word(p, f->modName);
        word(p, f->srcPath);
        bufPutc(&p->syntax, (char)(result+1));
        bufPutn(&p->syntax, (const char *)&f->params.len, sizeof(f->params.len));
        size_t base = p->steps.len;
        uint32_t count = p->factCount;
        for (size_t k = 0; k < f->params.len; ++k) {
            Param *a = *(Param **)vecAt(&f->params, k);
            int type = signatureType(p, a->type);
            if (type < 0 || a->receives) return false;
            bufPutc(&p->syntax, (char)(type+1));
            /* A named actual can bind to another slot of the same type.
             * Positional calls remain independent of parameter spelling. */
            Expr *arg = *(Expr **)vecAt(&e->u.call.args, k);
            word(p, arg->argLabel);
            if (arg->argLabel) word(p, a->name);
            if (!expression(p, arg, depth+1)) return false;
        }
        p->steps.len = base;
        p->factCount = count;
        ++p->calls;
        *(Step *)vecPush(&p->steps) = (Step){.op=CALL, .expr=e, .expectedFunction=f};
        return true;
    }
    case EX_CONV:
        if (e->u.conv.type || !e->u.conv.typeName || !ttIsBuiltinName(e->u.conv.typeName))
            return false;
        word(p, e->u.conv.typeName);
        if (!expression(p, e->u.conv.operand, depth+1)) return false;
        break;
    case EX_UN:
        word(p, e->u.un.op);
        if (!expression(p, e->u.un.operand, depth+1)) return false;
        break;
    case EX_BIN:
        word(p, e->u.bin.op);
        if (!expression(p, e->u.bin.left, depth+1) ||
            !expression(p, e->u.bin.right, depth+1)) return false;
        break;
    default: return false;
    }
    /* CALL steps above are checked afresh, with their labels and conversions.
     * Among cached EXPR steps only names and forwarded unary operators can
     * transport a nominal value without reconstructing its representation. */
    if (e->kind != EX_IDENT && e->kind != EX_UN) p->transport = false;
    *(Step *)vecPush(&p->steps) = (Step){.op=EXPR, .expr=e};
    return ++p->factCount != 0;
}

/** @brief Mirror lexical scope only. Do not mutate the checker during probing. */
static bool statement(ProcedureCache *p, Stmt *s, unsigned depth) {
    if (!s || depth > MAX_DEPTH || s->control || s->forStep || s->forDesugar || s->parLoop)
        return false;
    bufPutc(&p->syntax, (char)s->kind);
    switch (s->kind) {
    case ST_BLOCK: {
        size_t base = p->names.len;
        Vec *stmts = &s->u.block.stmts;
        bufPutn(&p->syntax, (const char *)&stmts->len, sizeof(stmts->len));
        if (depth) *(Step *)vecPush(&p->steps) = (Step){.op=ENTER};
        for (size_t i = 0; i < stmts->len; i++)
            if (!statement(p, *(Stmt **)vecAt(stmts, i), depth+1)) return false;
        if (depth) *(Step *)vecPush(&p->steps) = (Step){.op=LEAVE};
        p->names.len = base;
        return true;
    }
    case ST_VAR: {
        Type *a = s->u.var.ann;
        if (a && ((a->kind != TY_UNRESOLVED && a->kind != TY_BUILTIN) || a->scalarBase ||
                  !a->name || !ttIsBuiltinName(a->name) || a->mut || a->nullable ||
                  a->applicationLine || a->projection || a->targs.len)) return false;
        word(p, a ? a->name : NULL);
        if (s->u.var.overwrite || s->u.var.isGlobal ||
            !expression(p, s->u.var.init, depth+1)) return false;
        word(p, s->u.var.name);
        bufPutc(&p->syntax, s->u.var.mut);
        *(const char **)vecPush(&p->names) = s->u.var.name;
        *(Step *)vecPush(&p->steps) = (Step){.op=BIND, .stmt=s};
        return ++p->factCount != 0;
    }
    case ST_ASSIGN: {
        uint32_t target = p->factCount;
        if (s->u.assign.op) p->transport = false;
        word(p, s->u.assign.op);
        if (s->u.assign.target->kind != EX_IDENT ||
            !expression(p, s->u.assign.target, depth+1) ||
            !expression(p, s->u.assign.value, depth+1)) return false;
        if (s->u.assign.op)
            *(Step *)vecPush(&p->steps) = (Step){.op=COMPOUND, .stmt=s, .targetFact=target};
        return true;
    }
    case ST_RETURN:
        bufPutc(&p->syntax, s->u.ret.value != NULL);
        return !s->u.ret.value || expression(p, s->u.ret.value, depth+1);
    case ST_IF:
        bufPutc(&p->syntax, s->u.ifs.elseBody != NULL);
        return expression(p, s->u.ifs.cond, depth+1) &&
               statement(p, s->u.ifs.thenBody, depth+1) &&
               (!s->u.ifs.elseBody || statement(p, s->u.ifs.elseBody, depth+1));
    case ST_WHILE:
        return expression(p, s->u.whiles.cond, depth+1) &&
               statement(p, s->u.whiles.body, depth+1);
    case ST_BREAK: case ST_CONTINUE: return true;
    default: return false;
    }
}

/** @brief Compute identity after compile-time selection. No source location
 * participates. Different concrete instances can share a declaration. */
static bool probe(Checker *c, ProcedureCache *p, FuncDef *f) {
    if (c->ctx->editor || c->ctx->hasError ||
        f->owner || f->isComptime || f->isNurseryBlock || f->isBuiltin ||
        planIsCoro(f) || planIsParWorker(f) || !f->name || !f->body ||
        f->body->kind != ST_BLOCK || c->tt->builtins.len > CONV_CHECK) return false;
    p->checker = c;
    p->calls = p->nominalCount = 0;
    p->transport = true;
    p->syntax.len = p->steps.len = p->names.len = p->factCount = 0;
    int ret = signatureType(p, f->ret);
    if (ret < 0 && f->ret && f->ret->kind != TY_VOID) return false;
    word(p, f->ctx && f->ctx->sdkId ? f->ctx->sdkId : f->srcPath);
    word(p, f->modName);
    word(p, f->name);
    word(p, planInstName(f));
    bufPutc(&p->syntax, f->isUnchecked);
    bufPutc(&p->syntax, (char)(ret+1));
    for (size_t i = 0; i < f->params.len; i++) {
        Param *arg = *(Param **)vecAt(&f->params, i);
        int id = signatureType(p, arg->type);
        if (id < 0 || arg->receives || !arg->name) return false;
        bufPutc(&p->syntax, (char)(id+1));
        word(p, arg->name);
        *(const char **)vecPush(&p->names) = arg->name;
    }
    bufPutc(&p->syntax, 0);
    if (!statement(p, f->body, 0) || (p->nominalCount && !p->transport)) return false;
    /* An in-scope type parameter may shadow even a machine type name. */
    if (c->curParams && c->curParams->len) {
        for (size_t i = 0; i < p->steps.len; ++i) {
            Step *step = vecAt(&p->steps, i);
            if (step->op == BIND && step->stmt->u.var.ann) return false;
        }
    }
    Sha256 sh;
    sha256Init(&sh);
    sha256Update(&sh, p->syntax.data, p->syntax.len);
    sha256Final(&sh, p->key);
    return true;
}

/** @brief A missing compound method is a dependency. Adding an impl for
 * a machine type may turn x += y into a call without changing its source.
 * Test before entering even the first scope in the cached body. */
static bool dependenciesMatch(ProcedureCache *p, const char *types) {
    for (uint32_t i = 0; i < p->factCount; ++i)
        if (!decode(p, (unsigned char)types[i])) return false;
    for (size_t i = 0; i < p->steps.len; ++i) {
        Step *step = vecAt(&p->steps, i);
        if (step->op != COMPOUND) continue;
        Type *target = decode(p, (unsigned char)types[step->targetFact]);
        if (findMethod(target, step->stmt->u.assign.op)) return false;
    }
    return true;
}

/** @brief Reconstruct using this compilation's interner and symbol allocator.
 * No partial replay. All byte counts and indices have already been checked. */
static void restore(Checker *c, ProcedureCache *p, const char *types) {
    for (size_t i = 0; i < p->steps.len; i++) {
        Step *step = vecAt(&p->steps, i);
        switch (step->op) {
        case ENTER: pushScope(c); break;
        case LEAVE: popScope(c); break;
        case COMPOUND: break; /* no method or deferred operator on machine scalars */
        case CALL: {
            /* The call checker rebuilds visibility, uses, edges, conversions
             * and any new diagnostics. Do not share the outer scratch space. */
            c->tt->procedures = NULL;
            checkExpr(c, step->expr);
            c->tt->procedures = p;
            break;
        }
        case EXPR: {
            Expr *e = step->expr;
            unsigned char fact = (unsigned char)*types++;
            IdentBinding *binding = NULL;
            if (e->kind == EX_IDENT) {
                Sym *sym = lookup(c, e->u.ident.name);
                planSetBinding(e, sym->cname, sym->moduleSlot, sym->blockSlot);
                binding = arenaAlloc(c->arena, sizeof *binding);
                *binding = (IdentBinding){sym};
            }
            astReplayScalar(e, decode(p, fact), binding);
            if (e->kind == EX_CONV)
                planSetConvCheck(e, (fact & CONV_CHECK) != 0);
            break;
        }
        case BIND: {
            Stmt *s = step->stmt;
            astReplayLocal(s, decode(p, (unsigned char)*types++));
            Sym *sym = declare(c, s->u.var.name, s->type, s->u.var.mut,
                               !s->u.var.mut, s->line, c->scopes.len);
            planSetCName(s, sym->cname, RKIND_STMT);
            break;
        }
        }
    }
}

/** @brief Retain only results used by the new compilation. */
static void header(ProcedureCache *p) {
    bufPutn(&p->results, (const char *)p->key, HASH_SIZE);
    bufPutn(&p->results, (const char *)&p->factCount, sizeof(p->factCount));
}

/** @brief Bind proof to this declaration without mutating the shared syntax. */
static void bindSdkProof(TypeTable *tt, FuncDef *f, const void *key) {
    SdkProof *proof = arenaAlloc(tt->arena, sizeof *proof);
    proof->function = f;
    memcpy(proof->key, key, sizeof proof->key);
    proof->next = tt->sdkProofs;
    tt->sdkProofs = proof;
}

/** @brief A miss always runs the original body checker. Reentrant checking
 * abandons any outer pending capture instead of sharing its scratch buffer. */
bool ckReplayProcedure(Checker *c, FuncDef *f) {
    ProcedureCache *p = c->tt->procedures;
    p->pending = NULL;
    ++p->checked;
    if (p->sdkOnly) {
        if (!f->ctx || !f->ctx->sdkId) return false;
        ++p->sdkChecked;
        if (!f->ctx->sdkSize && !f->ctx->sdkCapture) return false;
    }
    if (!probe(c, p, f)) return false;
    for (Entry *e = p->buckets[bucket((const char *)p->key)]; e; e = e->next) {
        if (e->factCount != p->factCount || memcmp(e->key, p->key, HASH_SIZE)) continue;
        if (!dependenciesMatch(p, e->types)) break;
        restore(c, p, e->types);
        if (f->ctx && f->ctx->sdkMirSize && !p->calls && !p->nominalCount &&
            !planTemplate(f) && !planInstName(f) && !f->typeParams.len)
            bindSdkProof(c->tt, f, e->key);
        if (c->tt->lowerCache && !p->calls && !p->nominalCount)
            c->tt->lowerChecked(c->tt, f, p->key, e->types, p->factCount, true);
        if (p->sdkOnly) {
            --p->sdkChecked;
            ++p->sdkReused;
        } else {
            header(p);
            bufPutn(&p->results, e->types, p->factCount);
        }
        --p->checked;
        ++p->reused;
        if (p->calls) ++p->callers;
        if (p->nominalCount) ++p->nominal;
        if (planTemplate(f) || planInstName(f)) ++p->instances;
        return true;
    }
    if (p->sdkOnly && !f->ctx->sdkCapture) return false;
    p->pending = f;
    p->warnings = c->ctx->warnCount;
    p->diagnostics = c->ctx->diagCount;
    return false;
}

/** @brief A typed result is eligible only when no diagnostics, hooks, external
 * bindings or deferred operations were observed. Effects and MIR are always
 * recomputed over the new module. */
void ckRecordProcedure(Checker *c, FuncDef *f) {
    ProcedureCache *p = c->tt->procedures;
    if (p->pending != f) return;
    p->pending = NULL;
    if (c->ctx->hasError || c->ctx->warnCount != p->warnings ||
        c->ctx->diagCount != p->diagnostics) return;
    size_t start = p->results.len;
    header(p);
    for (size_t i = 0; i < p->steps.len; i++) {
        Step *step = vecAt(&p->steps, i);
        Type *type;
        if (step->op == EXPR) {
            Expr *e = step->expr;
            if (planCallee(e) || planNeedOp(e)) goto reject;
            if (e->kind == EX_IDENT) {
                Sym *sym = identBindOf(e);
                if (!sym || sym->moduleSlot || sym->blockSlot) goto reject;
            }
            type = e->type;
        } else if (step->op == CALL) {
            if (step->expr->kind != EX_CALL || planCallee(step->expr) != step->expectedFunction ||
                step->expr->type != step->expectedFunction->ret) goto reject;
            continue;
        } else if (step->op == BIND) {
            type = step->stmt->type;
        } else if (step->op == COMPOUND) {
            if (step->stmt->kind != ST_ASSIGN) goto reject;
            Expr *bin = step->stmt->u.assign.opExpr;
            if (!bin || planCallee(bin) || planNeedOp(bin)) goto reject;
            continue;
        } else continue;
        int id = scalarID(c->tt, type);
        if (id < 0) goto reject;
        if (step->op == EXPR && step->expr->kind == EX_CONV && planConvCheck(step->expr))
            id |= CONV_CHECK;
        bufPutc(&p->results, (char)id);
    }
    if (c->tt->lowerCache && !p->calls && !p->nominalCount)
        c->tt->lowerChecked(c->tt, f, p->key, p->results.data + p->results.len - p->factCount,
                            p->factCount, false);
    /* The SDK has no client call graph. Only closed scalar proofs travel.
     * Discard instance-specific and nominal facts even when Forge can reuse
     * them within its own target. */
    if (f->ctx && f->ctx->sdkCapture && !p->calls && !p->nominalCount &&
        !planTemplate(f) && !planInstName(f) && !f->typeParams.len) {
        bufPutn(f->ctx->sdkCapture, p->results.data + start, p->results.len - start);
        bindSdkProof(c->tt, f, p->key);
    }
    ++p->recorded;
    return;
reject:
    p->results.len = start;
}
