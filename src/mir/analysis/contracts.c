#include "analysis_internal.h"
#include <string.h>

typedef struct {
    MirParamContract *caller, *callee;
} Forward;

/** @brief Classify from the signature before considering any body evidence. */
static MirParamMode declaredMode(MirAnalyses *a, MirBody *fn, MirParam *p) {
    MirModule *m = a->moduleIR;
    const MirType *t = mirType(m, p->typeId);
    if (!t || fn->decl->abi != MIR_ABI_NATIVE) return MIR_PASS_UNSUPPORTED;
    if (t->kind == MT_REF || mirIsView(t)) return t->writable ? MIR_PASS_MUT : MIR_PASS_REF;
    unsigned flags = mirValueCapabilities(a, p->typeId)->obligations.effective;
    if (!(flags & MIR_VALUE_RESOURCE)) return MIR_PASS_VALUE;
    if ((flags & MIR_VALUE_DROP) || mirShape(m, p->typeId) == MIR_OPAQUE)
        return MIR_PASS_UNSUPPORTED;
    return MIR_PASS_READ;
}

/** @brief Import effects on formal roots, including projections reachable through references. */
static void seed(MirParamContract *c, const MirFacts *f, size_t n) {
    if (f->limit || n >= f->siteCount) {
        c->reasons = MIR_GAP_LIMIT;
        return;
    }
    const MirEffects *e = &f->effects;
    if (e->unknown) c->reasons |= e->reasons | MIR_GAP_NO_PROOF;
    if (mirHas(e->reads, n)) c->observed |= MIR_ACCESS_READ;
    if (mirHas(e->writes, n)) c->observed |= MIR_ACCESS_WRITE;
    if (mirHas(e->result, n) || mirHas(e->retained, n)) c->observed |= MIR_ACCESS_RETAIN;
    for (MirSet owner = f->params; owner; owner = owner->rest)
        if (mirHas(e->stores[owner->id], n)) c->observed |= MIR_ACCESS_RETAIN;
}

/** @brief Only exact direct forwarding can delegate a read obligation. */
static void forward(MirAnalyses *a, Vec *edges, MirParamContract *c, MirInst *i,
                    size_t n, MirTypeId type) {
    MirModule *m = a->moduleIR;
    if (mirMemoryOp(m, i)) {
        c->observed |= mirPrimitiveAccess(mirMemoryOp(m, i), n);
        return;
    }
    if (mirForeign(m, i)) {
        c->observed |= mirForeignAccess(m, i, n);
        return;
    }
    MirBodyId id = mirCallee(m, i);
    if (id >= m->bodies.len || mirCallSite(m, i)->abi != MIR_ABI_NATIVE) {
        c->reasons |= MIR_GAP_CALLEE;
        return;
    }
    MirBody *target = vecAt(&m->bodies, id);
    if (n >= target->params.len) { c->reasons |= MIR_GAP_PARAMETER; return; }
    MirParam *p = vecAt(&target->params, n);
    MirParamContract *next = &a->contracts[id][n];
    /* A read-only helper may borrow a read argument in place. Delegate
     * the proof, including any transitive writes or retained references. */
    const MirType *actual = mirType(m, type), *formal = mirType(m, p->typeId);
    if (next->mode == MIR_PASS_REF && actual && formal && actual->kind == MT_REF &&
        formal->kind == MT_REF && formal->element == actual->element &&
        (!actual->nullable || formal->nullable)) {
        *(Forward *)vecPush(edges) = (Forward){c, next};
        return;
    }
    if (p->typeId != type || next->mode != MIR_PASS_READ) {
        c->reasons |= MIR_GAP_PARAMETER;
        if (next->mode == MIR_PASS_MUT) c->observed |= MIR_ACCESS_WRITE;
        return;
    }
    *(Forward *)vecPush(edges) = (Forward){c, next};
}

/** @brief Follow compiler-owned enum snapshots and pattern bindings across
 * branches. User bindings require an independent construction. */
static bool aliasKey(Vec *aliases, const char *key) {
    for (size_t k = 0; k < aliases->len; k++)
        if (!strcmp(*(const char **)vecAt(aliases, k), key)) return true;
    return false;
}

/** @brief Follow read parameters through scalar loads, tag tests and borrowed
 * payloads. Revisit earlier blocks when a new internal alias becomes known. */
static void inspect(MirAnalyses *a, MirBody *fn, size_t n, Vec *edges, bool *derived) {
    MirParam *p = vecAt(&fn->params, n);
    MirParamContract *c = &a->contracts[fn->id][n];
    if (!p->binding) {
        c->reasons |= MIR_GAP_BINDING;
        return;
    }
    /* Recover writes through aliases even if their binding crosses a block.
     * Provenance augments the observations for indirect writes. */
    MirSet slots = 0;
    for (size_t b = 0; b < fn->blocks.len; b++) {
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, b);
        for (size_t k = 0; k < bb->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            if (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL && !strcmp(i->place.key, p->binding))
                mirInclude(&slots, a->values[i->uid].sources);
        }
    }
    Vec aliases;
    vecInit(&aliases, a->moduleIR->arena, sizeof(const char *));
    bool enumeration = mirEnum(a->moduleIR, p->typeId) != NULL;
    size_t before, edgeStart = edges->len;
    do {
        before = aliases.len;
        edges->len = edgeStart;
        for (size_t b = 0; b < fn->blocks.len; b++) {
            MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, b);
            for (size_t k = 0; k < bb->code.len; k++) {
                MirInst *i = *(MirInst **)vecAt(&bb->code, k);
                MirPlace place = i->place;
                bool root = place.kind == MP_LOCAL && (!strcmp(place.key, p->binding) ||
                            (!i->declaration && aliasKey(&aliases, place.key)));
                bool access = root || (place.base && derived[place.base->id]);
                if (place.base && mirOverlaps(a->values[place.base->uid].sources, slots)) access = true;
                if (i->opcode == MIR_GAP) c->reasons |= MIR_GAP_OPERATION;
                derived[k] = false;
                if (access) {
                    if (i->opcode == MIR_STORE) c->observed |= MIR_ACCESS_WRITE;
                    else if (i->opcode == MIR_ADDR || i->opcode == MIR_LOAD) {
                        const MirType *t = mirType(a->moduleIR, i->typeId);
                        derived[k] = root || i->opcode == MIR_ADDR || !t || t->kind != MT_BUILTIN;
                        if (i->opcode == MIR_LOAD) c->observed |= MIR_ACCESS_READ;
                    } else c->reasons |= MIR_GAP_OPERATION;
                }
                if (i->value && derived[i->value->id]) {
                    if (enumeration && i->declaration && place.kind == MP_LOCAL &&
                        i->uid < a->origins->uses.len &&
                        ((MirUseOrigin *)vecAt(&a->origins->uses, i->uid))->store == MIR_USE_INTERNAL) {
                        if (!aliasKey(&aliases, place.key)) *(const char **)vecPush(&aliases) = place.key;
                        continue;
                    }
                    c->observed |= MIR_ACCESS_RETAIN;
                    c->reasons |= MIR_GAP_ALIAS;
                }
                if ((i->calleeValue && derived[i->calleeValue->id]) ||
                    (place.subscript && derived[place.subscript->id])) c->reasons |= MIR_GAP_OPERATION;
                for (size_t j = 0; j < i->inputs.len; j++) {
                    MirInst *arg = i->inputs.data[j];
                    if (!derived[arg->id]) continue;
                    if (i->opcode == MIR_CALL && !mirProviderCall(i)) forward(a, edges, c, i, j, arg->typeId);
                    else if (enumeration && i->opcode == MIR_IS_VARIANT) continue;
                    else if (enumeration && i->opcode == MIR_PAYLOAD)
                        derived[k] = mirType(a->moduleIR, i->typeId)->kind == MT_RECORD;
                    else c->reasons |= MIR_GAP_OPERATION;
                }
            }
            if (bb->value && derived[bb->value->id]) {
                if (mirFinalReturn(bb)) {
                    c->observed |= MIR_ACCESS_RETAIN;
                    if (bb->value->typeId == p->typeId) c->observed |= MIR_ACCESS_CONSUME;
                } else c->reasons |= MIR_GAP_OPERATION;
            }
        }
    } while (before != aliases.len);
}

/** @brief Propagate violations to callers until even recursive components agree. */
void mirInferContracts(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    Vec edges;
    vecInit(&edges, m->arena, sizeof(Forward));
    a->contracts = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->contracts);
    size_t width = 1;
    for (size_t id = 0; id < m->bodies.len; id++) {
        MirBody *fn = vecAt(&m->bodies, id);
        if (!fn->params.len) continue;
        a->contracts[id] = arenaAllocZero(m->arena, fn->params.len * sizeof **a->contracts);
        for (size_t n = 0; n < fn->params.len; n++) {
            MirParamContract *c = &a->contracts[id][n];
            c->mode = mirReceives(m, fn->decl, n) ? MIR_PASS_TAKE : declaredMode(a, fn, vecAt(&fn->params, n));
            if (c->mode == MIR_PASS_TAKE) c->observed |= MIR_ACCESS_CONSUME;
            seed(c, &a->facts[id], n);
            if (!n && fn->decl->releaseHook) c->observed |= MIR_ACCESS_CONSUME;
        }
        for (size_t b = 0; b < fn->blocks.len; b++) {
            MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, b);
            if (width < bb->code.len) width = bb->code.len;
        }
    }
    bool *derived = arenaAlloc(m->arena, width * sizeof *derived);
    for (size_t id = 0; id < m->bodies.len; id++) {
        MirBody *fn = vecAt(&m->bodies, id);
        for (size_t n = 0; n < fn->params.len; n++)
            if (a->contracts[id][n].mode == MIR_PASS_READ) inspect(a, fn, n, &edges, derived);
    }
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < edges.len; j++) {
            Forward *edge = vecAt(&edges, j);
            MirParamContract *c = edge->caller, *next = edge->callee;
            if ((next->observed & ~c->observed) || (next->reasons & ~c->reasons)) changed = true;
            c->observed |= next->observed;
            c->reasons |= next->reasons;
        }
    } while (changed);
    for (size_t id = 0; id < m->bodies.len; id++) {
        MirBody *fn = vecAt(&m->bodies, id);
        for (size_t n = 0; n < fn->params.len; n++) {
            MirParamContract *c = &a->contracts[id][n];
            c->readProven = c->mode == MIR_PASS_READ && !c->reasons && !(c->observed & ~MIR_ACCESS_READ);
        }
    }
}

/** @brief stderr also flushes pending stdout, independently of argument types. */
unsigned mirOutputEffects(MirOutput output) {
    if (!output) return 0;
    if (output == MIR_IO_DIAGNOSTIC) return MIR_EXT_STDERR;
    if (output == MIR_IO_TRAP_PREFIX) return MIR_EXT_STDERR | MIR_EXT_STDOUT | MIR_EXT_FLUSH;
    unsigned effects = MIR_EXT_STDOUT;
    if (output == MIR_IO_FLUSH || output == MIR_IO_FLUSH_ALL)
        effects |= MIR_EXT_FLUSH;
    if (output == MIR_IO_FLUSH_ALL) effects |= MIR_EXT_FLUSH_ALL;
    return effects;
}

/** @brief A signed C call is still ordered. Thread=0 is independent of retention. */
unsigned mirForeignEffects(const MirBoundary *b) {
    return MIR_EXT_FOREIGN | (b->thread ? MIR_EXT_SHARED : 0);
}

/** @brief Apply address and content masks to the actual typed operand. A
 * writable pointer admits reads too. Absence of Ret=0 permits a returned alias. */
unsigned mirForeignAccess(MirModule *m, const MirInst *i, size_t k) {
    const MirBoundary *b = mirForeign(m, i);
    if (!b || k >= i->inputs.len) return 0;
    const MirCallSite *site = mirCallSite(m, i);
    const MirDecl *d = mirDecl(m, site->declId);
    const MirType *sig = mirType(m, site->signature);
    MirTypeId id = d ? ((const MirTypeId *)d->parameterTypes.data)[k] : sig->argIds[k];
    const MirType *type = mirType(m, id);
    if (!type || (type->kind != MT_REF && !mirIsView(type) && !mirBorrowedAggregate(m, id))) return 0;
    unsigned bits = MIR_ACCESS_READ;
    if (b->ends && !k) bits |= MIR_ACCESS_CONSUME;
    if (type->writable) bits |= MIR_ACCESS_WRITE;
    if (k >= 64 || ((b->addresses | b->contents) & (UINT64_C(1) << k)))
        bits |= MIR_ACCESS_RETAIN;
    return bits;
}

/** @brief Attribute an invalidation of a projected member to its formal owner. */
static bool endsAccess(const MirFacts *f, MirSet sites, size_t formal) {
    if (mirHas(sites, formal)) return true;
    for (MirSet s = sites; s; s = s->rest)
        if (mirHas(f->projectionSites, s->id) && f->projections[s->id].parameter == formal) return true;
    return false;
}

/** @brief Classify one intrinsic operand as read, written, consumed or unaffected. */
unsigned mirPrimitiveAccess(Primitive op, size_t k) {
    switch (op) {
    case PRIM_VIEW: case PRIM_BYTE_VIEW: return !k ? MIR_ACCESS_RETAIN : 0;
    case PRIM_COPY: return !k ? MIR_ACCESS_WRITE : k == 1 ? MIR_ACCESS_READ : 0;
    case PRIM_DROP: case PRIM_TAKE: return !k ? MIR_ACCESS_READ | MIR_ACCESS_WRITE : 0;
    case PRIM_PUT: return !k ? MIR_ACCESS_WRITE : k == 2 ? MIR_ACCESS_CONSUME : 0;
    case PRIM_WEAK_ADDR: case PRIM_WEAK_TAG: case PRIM_WEAK_GEN: return MIR_ACCESS_READ;
    default: return 0;
    }
}

/** @brief Handle authority does not imply overwriting the handle itself.
 * Only delivery of a resource retires an existing source obligation. */
unsigned mirProviderAccess(MirModule *m, const MirInst *i, size_t k) {
    const ProviderMethod *spec = providerMethod(i->data.provider);
    if (spec->hook == PH_COMPLETE) return 0; /* task permission is proven by completion */
    if (!k && spec->writesSelf) return MIR_ACCESS_READ | MIR_ACCESS_WRITE;
    if (k && spec->transfer) {
        const MirInst *arg = i->inputs.data[k];
        if (mirValueObligations(m, arg->typeId).effective & MIR_VALUE_RESOURCE)
            return MIR_ACCESS_READ | MIR_ACCESS_CONSUME;
    }
    return MIR_ACCESS_READ;
}

/** @brief Determine the dispatch form independently of its effect evidence. */
static MirTarget classifyTarget(const MirCallSite *s, const MirDecl *d) {
    if (s->output) return MIR_TARGET_OUTPUT;
    if (s->kind == MIR_CALL_INDIRECT) return MIR_TARGET_POINTER;
    if (s->kind == MIR_CALL_VIRTUAL) return MIR_TARGET_VIRTUAL;
    if (s->kind == MIR_CALL_INTRINSIC) return MIR_TARGET_PRIMITIVE;
    if (!d) return MIR_TARGET_MISSING;
    if (d->abi == MIR_ABI_C && d->bodyId == SIZE_MAX) return MIR_TARGET_FOREIGN;
    return d->bodyId == SIZE_MAX ? MIR_TARGET_MISSING : MIR_TARGET_NATIVE;
}

/** @brief Summarize a non-native operand without inferring permissions from a symbol.
 * An absent proof can coexist with a declaration of some individual effects. */
static void declaredArgument(MirModule *m, MirCallContract *call, MirCallArgument *arg, size_t k) {
    const MirType *type = mirType(m, arg->formal);
    const MirDecl *d = call->declaration;
    bool borrow = type && (type->kind == MT_REF || mirIsView(type));
    arg->passing.mode = borrow ? (type->writable ? MIR_PASS_MUT : MIR_PASS_REF) : MIR_PASS_VALUE;
    if (call->target == MIR_TARGET_OUTPUT) {
        if (borrow) {
            arg->passing.observed |= MIR_ACCESS_READ;
            call->operations |= MIR_CAP_READ;
        }
        return;
    }
    if (d && d->primitive) {
        unsigned access = mirPrimitiveAccess(d->primitive, k);
        if ((d->primitive == PRIM_VIEW || d->primitive == PRIM_BYTE_VIEW) && !k)
            arg->returned = true;
        if (mirReceives(m, d, k)) arg->passing.mode = MIR_PASS_TAKE;
        arg->passing.observed = access;
        if (access & MIR_ACCESS_READ) call->operations |= MIR_CAP_READ;
        if (access & MIR_ACCESS_WRITE) call->operations |= MIR_CAP_WRITE;
        if (access & MIR_ACCESS_RETAIN) call->operations |= MIR_CAP_RETAIN;
    }
    arg->passing.reasons = call->gaps;
}

/** @brief Join the exact callee instance, argument passing proofs, return aliases,
 * historical writes, invalidations, external effects and allocation demands. */
MirCallContract *mirResolveCall(MirAnalyses *a, const MirInst *i) {
    MirModule *m = a->moduleIR;
    const MirCallSite *site = mirCallSite(m, i);
    const MirDecl *d = mirDecl(m, site->declId);
    const MirType *sig = mirType(m, site->signature);
    MirCallContract *c = arenaAllocZero(m->arena, sizeof *c);
    c->site = site;
    c->target = classifyTarget(site, d);
    c->result = site->boxedFrame ? i->typeId : d ? d->returnType : sig ? sig->element : i->typeId;
    c->declaration = d;
    c->instance = d ? mirInstance(m, d->id) : NULL;
    c->count = i->inputs.len;
    MirCallArgument *args = arenaAllocZero(m->arena, c->count * sizeof *args);
    c->args = args;
    const MirValidity *access = NULL;
    MirBodyId target = mirCallee(m, i);
    if (target < m->bodies.len) {
        const MirFacts *f = mirFacts(a, target);
        c->body = f;
        c->control = mirControl(a, target);
        c->globals = mirGlobalEffects(a, target);
        c->capabilities = mirCapabilities(a, target);
        access = mirValidity(a, target);
        c->operations = f->effects.operations;
        c->external = f->effects.external;
        c->escapesAllocation = f->effects.escapesAllocation;
        if (f->limit) c->gaps |= MIR_GAP_LIMIT;
        if (f->effects.unknown) c->gaps |= f->effects.reasons | MIR_GAP_NO_PROOF;
        if (access->blocked) c->gaps |= MIR_GAP_ALIAS;
        if (c->count != ((MirBody *)vecAt(&m->bodies, target))->params.len) c->gaps |= MIR_GAP_ARITY;
    } else if (mirForeign(m, i)) c->external = mirForeignEffects(mirForeign(m, i));
    else if (site->output) c->external = mirOutputEffects(site->output);
    else if (mirProviderCall(i)) {
        if (mirIndependentCall(i)) c->external = MIR_EXT_SHARED;
    } else if (d && d->primitive) {
        if (d->primitive == PRIM_ALLOC) {
            c->escapesAllocation = true;
            c->operations |= MIR_CAP_ALLOC;
        }
        if (!mirMemoryOp(m, i)) c->gaps |= MIR_GAP_OPERATION;
    } else c->gaps |= MIR_GAP_CALLEE;

    /* Exit state cannot answer whether a borrow was ever published.
     * Preserve the distinction between an address and a field read from
     * it. Fresh results have no corresponding source parameter. */
    if (c->body && !c->body->limit && !(c->gaps & MIR_GAP_ARITY)) {
        const MirFacts *f = c->body;
        for (MirSet h = f->historyOwners; h && h->id != MIR_FRESH_SITE; h = h->rest) {
            size_t owner = mirHas(f->projectionSites, h->id) ? f->projections[h->id].parameter : h->id;
            for (MirSet v = f->history[h->id]; v && v->id != MIR_FRESH_SITE; v = v->rest) {
                bool leaf = mirHas(f->projectionSites, v->id);
                size_t src = leaf ? f->projections[v->id].parameter : v->id;
                mirInclude(leaf ? &args[src].contentsIn : &args[src].storedIn, mirOne(f->pool, owner));
            }
        }
    }

    for (size_t k = 0; k < c->count; k++) {
        MirCallArgument *arg = &args[k];
        arg->actual = i->inputs.data[k]->typeId;
        arg->formal = d && k < d->parameterTypes.len ? ((const MirTypeId *)d->parameterTypes.data)[k] :
                      sig && k < sig->argCount ? sig->argIds[k] : arg->actual;
        const MirFacts *f = c->body;
        if (!f) {
            const ProviderMethod *method = mirProviderCall(i) ? providerMethod(i->data.provider) : NULL;
            if (k && method && method->param == PT_ITEM) {
                const MirType *self = mirType(m, args[0].actual);
                arg->formal = mirHandleElement(m, self->element, method->role);
            }
            declaredArgument(m, c, arg, k);
            if (mirProviderCall(i)) {
                unsigned access = mirProviderAccess(m, i, k);
                arg->passing.observed = access;
                if (access & MIR_ACCESS_READ) c->operations |= MIR_CAP_READ;
                if (access & MIR_ACCESS_WRITE) c->operations |= MIR_CAP_WRITE;
                if (access & MIR_ACCESS_CONSUME) arg->passing.mode = MIR_PASS_TAKE;
                arg->returned = mirCompletesAccess(i);
                continue;
            }
            const MirBoundary *foreign = mirForeign(m, i);
            if (foreign) {
                unsigned access = mirForeignAccess(m, i, k);
                arg->passing.observed = access;
                if (access & MIR_ACCESS_READ) c->operations |= MIR_CAP_READ;
                if (access & MIR_ACCESS_WRITE) c->operations |= MIR_CAP_WRITE;
                if (access & MIR_ACCESS_RETAIN) c->operations |= MIR_CAP_RETAIN;
                const MirType *ret = mirType(m, i->typeId);
                arg->returned = access && !foreign->freshResult && ret &&
                                (ret->kind == MT_REF || mirIsView(ret) || mirBorrowedAggregate(m, i->typeId));
            }
            continue;
        }
        const MirParamContract *p = mirParamContract(a, target, k);
        if (p) arg->passing = *p;
        else arg->passing.mode = MIR_PASS_UNSUPPORTED;
        if (f->limit) continue;
        arg->returned = mirHas(f->effects.result, k);
        arg->checked = endsAccess(f, access->effects.checked, k) ||
                       endsAccess(f, access->effects.retired, k) || endsAccess(f, access->effects.embedded, k);
        arg->invalidated = arg->checked || endsAccess(f, access->effects.strict, k);
        for (MirSet h = f->params; h; h = h->rest) {
            if (mirHas(f->effects.stores[h->id], k))
                mirInclude(&arg->retainedBy, mirOne(f->pool, h->id));
        }
        if (arg->returned || arg->retainedBy) arg->passing.observed |= MIR_ACCESS_RETAIN;
    }
    return c;
}
