/* Process permissions follow backing storage. Only the matching ticket
 * or its enclosing group can establish completion on an execution path. */
#include "analysis_internal.h"
#include <string.h>

typedef struct {
    MirAnalyses *a;
    MirModule *m;
    MirBody *fn;
    const MirFacts *facts;
    const MirControl *control;
    const MirValidity *validity;
    MirExecution *execution;
    bool polls; /* this caller has a conditional native completion */
    MirLoanRanges *ranges;
    MirRegionId loanGroup;
    const char **addresses;
    unsigned char *paths; /* possible successors of immutable ticket tests, zero if unreachable */
    bool *seen;
    MirBlock **queue;
    Vec carriers; /* verified wrappers, only for borrowed user records */
} Execution;

/** @brief Find the declaration scope, independent of the block that last wrote the binding. */
static MirRegionId bindingScope(MirBody *fn, const char *name) {
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t n = 0; n < b->code.len; n++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, n);
            if (i->declaration && i->place.kind == MP_LOCAL && !strcmp(name, i->place.key)) return b->scope;
        }
    }
    return 0;
}

/** @brief Validate restricted use of a nursery-local array of task tickets.
 *
 * An indexed ticket may live in a nursery-local fixed array if the array
 * is never copied or lent. Only direct spawn stores and indexed reads are
 * allowed. An indexed await cannot discharge a particular worker's loan. */
static bool ticketArray(Execution *s, MirInst *use) {
    MirInst *base = use->place.base;
    if (!base || base->opcode != MIR_ADDR || base->place.kind != MP_LOCAL) return false;
    const MirType *ref = mirType(s->m,base->typeId);
    const MirType *array = ref && ref->kind == MT_REF ? mirType(s->m,ref->element) : NULL;
    if (!array || array->kind != MT_ARRAY || array->element != use->typeId) return false;
    const char *name = base->place.key;
    MirRegionId scope = bindingScope(s->fn,name);
    MirRegionId group = mirEnclosingGroup(s->fn,scope,MIR_GROUP_NURSERY);
    if (!scope || !group) return false;
    for (size_t j = 0; j < s->fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&s->fn->blocks,j);
        for (size_t n = 0; n < b->code.len; ++n) {
            MirInst *i = *(MirInst **)vecAt(&b->code,n);
            if (i->place.kind != MP_LOCAL || strcmp(name,i->place.key)) continue;
            if (i->declaration && i->opcode == MIR_STORE && i->value->opcode == MIR_AGGREGATE &&
                !i->value->inputs.len) continue;
            if (i->opcode != MIR_ADDR || b->value == i || !mirOutlives(s->fn,scope,b->scope)) return false;
            for (size_t k = n+1; k < b->code.len; ++k) {
                MirInst *v = *(MirInst **)vecAt(&b->code,k);
                if (v->value == i || v->calleeValue == i || v->place.subscript == i) return false;
                for (size_t x = 0; x < v->inputs.len; ++x)
                    if (v->inputs.data[x] == i) return false;
                if (v->place.base != i) continue;
                if (v->place.kind != MP_INDEX || v->typeId != use->typeId) return false;
                if (v->opcode == MIR_LOAD) continue;
                if (v->opcode != MIR_STORE || v->value->opcode != MIR_CALL ||
                    mirCallSite(s->m,v->value)->group != group) return false;
            }
        }
    }
    return true;
}

/** @brief Only ordinary synchronous, statically resolved calls inherit
 * the caller's lifetime. A launch, suspended frame or opaque callback
 * cannot use a borrowed ticket as an input. */
static bool synchronous(const MirDecl *d) {
    return d->abi == MIR_ABI_NATIVE && !d->addressed && !d->yieldType && !d->resumes &&
           !d->closure && !d->command && !d->dispatch && !(d->boundary && d->boundary->exported);
}

/** @brief Resolve an immediate native call whose return may end a task loan. */
static MirBody *delegate(MirModule *m, const MirInst *i) {
    MirBodyId id = mirCallee(m, i);
    if (id >= m->bodies.len) return NULL;
    const MirCallSite *site = mirCallSite(m, i);
    MirBody *fn = vecAt(&m->bodies, id);
    if (site->group || site->partition || site->deferScope || site->boxedFrame ||
        site->abi != MIR_ABI_NATIVE || i->inputs.len != fn->params.len || !synchronous(fn->decl)) return NULL;
    return fn;
}

/* A fact applies to a single leaf of one formal during inference, or to a
 * particular registration while checking the caller. Never key by type. */
typedef struct { size_t param; const MirInst *launch; } Permission;

enum { RETURN_LOW = 1, RETURN_HIGH = 2, RETURN_ANY = 3 };

/** @brief Match a definite registration or a single borrowed input. */
static bool matchesPermission(MirAnalyses *a, MirBody *fn, const MirInst *v, size_t leaf, Permission permission) {
    if (permission.launch)
        return mirLeaseOrigin(a->moduleIR, fn, v, &leaf) == permission.launch;
    return mirLeaseParameter(a->moduleIR, fn, v, leaf) == permission.param;
}

/** @brief Instantiate only already-proven completion facts. */
static bool completedInput(MirAnalyses *a, MirBody *fn, const MirInst *call,
                           MirSet params, Permission permission) {
    size_t arity = call->inputs.len;
    if (!arity) return false;
    for (MirSet p = params; p; p = p->rest)
        if (matchesPermission(a, fn, call->inputs.data[p->id % arity], p->id / arity, permission))
            return true;
    return false;
}

/** @brief A concrete outcome can only be observed in its own arm.
 * Dynamic results remain possible in both arms. */
static unsigned possibleOutcomes(MirModule *m, const MirInst *v) {
    if (!v) return RETURN_ANY;
    if (v->opcode == MIR_BOOL)
        return v->data.boolean ? RETURN_HIGH : RETURN_LOW;
    if (v->opcode == MIR_VARIANT) {
        const MirEnum *layout = mirEnum(m, v->typeId);
        if (layout && layout->count == 2) {
            size_t tag = mirVariantIndex(layout, v->name);
            if (tag < 2) return 1u << tag;
        }
    }
    return RETURN_ANY;
}

/** @brief Bit zero is false or variant zero, bit one is true or variant one.
 * For a test, return the branches which discharge permission. For a return,
 * a constant excludes its opposite outcome even on a path without a wait.
 * No projection of user storage or second evaluation is treated as a test
 * of the original invocation. */
static unsigned outcomeProof(MirAnalyses *a, MirBody *fn, const MirInst *value,
                             Permission permission, bool returning, bool *witness) {
    MirModule *m = a->moduleIR;
    bool flip = false;
    unsigned proof = 0;
    const MirInst *v = mirStableOrigin(m, fn, value);
    if (v && v->opcode == MIR_BINARY && v->inputs.len == 2 && (v->math == MM_EQ || v->math == MM_NE)) {
        const MirInst *left = mirStableOrigin(m, fn, v->inputs.data[0]);
        const MirInst *right = mirStableOrigin(m, fn, v->inputs.data[1]);
        if (!left || !right || left->typeId != right->typeId) return 0;
        const MirInst *constant = left->opcode == MIR_BOOL ? left : right;
        if (constant->opcode != MIR_BOOL) return 0;
        flip = constant->data.boolean == (v->math == MM_NE);
        v = constant == left ? right : left;
    }
    if (v && v->opcode == MIR_UNARY && v->inputs.len == 1 && v->math == MM_NOT) {
        flip = !flip;
        v = mirStableOrigin(m, fn, v->inputs.data[0]);
    }
    if (v && v->opcode == MIR_IS_VARIANT && v->inputs.len == 1) {
        const MirInst *subject = v->inputs.data[0];
        const MirEnum *layout = mirEnum(m, subject->typeId);
        if (!layout || layout->count != 2) return 0;
        size_t tag = mirVariantIndex(layout, v->name);
        if (tag >= 2) return 0;
        flip ^= tag == 0;
        v = mirStableOrigin(m, fn, subject);
    }
    if (!v) return 0;
    if (returning) proof = RETURN_ANY & ~possibleOutcomes(m, v);
    if (mirPollsAccess(v)) {
        /* A true result certifies the end of this exact access. The
         * poll never consumes a result and cannot by itself count as a
         * guaranteed join. A false result grants no permission. */
        if (v->inputs.len && matchesPermission(a, fn, v->inputs.data[0], 0, permission)) {
            proof = RETURN_HIGH;
            if (witness) *witness = true;
        }
    } else if (v->opcode == MIR_CALL) {
        MirBody *target = delegate(m, v);
        if (!target || !a->outcomes) return 0;
        for (size_t k = 0; k < 2; k++)
            if (completedInput(a, fn, v, a->outcomes[target->id].on[k], permission))
                proof |= 1u << k;
        if (proof && witness) *witness = true;
    }
    return flip ? ((proof & RETURN_LOW) << 1) | ((proof & RETURN_HIGH) >> 1) : proof;
}

/** @brief Ignore only the successor whose exact condition proves completion.
 * Unresolved paths still meet at every subsequent control-flow merge. */
static unsigned completedBranches(MirAnalyses *a, MirBody *fn, MirBlock *b, Permission permission) {
    if (b->term != MIR_BRANCH) return 0;
    return outcomeProof(a, fn, b->value, permission, false, NULL);
}

/** @brief Intersect completion guarantees on every normal return path.
 * A path that still owes the access cannot contribute any outcome it may
 * actually return. A constant alone never proves a completion. */
static unsigned guaranteed(MirAnalyses *a, MirBody *fn, size_t param, bool *seen, MirBlock **queue) {
    const MirControl *control = mirControl(a, fn->id);
    if (control->neverReturns) return 0;
    Permission permission = {.param=param};
    unsigned result = RETURN_ANY;
    bool witness = false;
    memset(seen, 0, fn->blocks.len * sizeof *seen);
    queue[0] = *(MirBlock **)fn->blocks.data;
    seen[0] = true;
    size_t tail = 1;
    for (size_t head = 0; head < tail; head++) {
        MirBlock *b = queue[head];
        const MirBlockControl *path = &control->blocks[b->id];
        if (!path->reached || path->stop) continue;
        bool done = false;
        for (size_t k = 0; k < b->code.len && !done; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (mirCompletesAccess(i)) {
                done = matchesPermission(a, fn, i->inputs.data[0], 0, permission);
            } else if (i->opcode == MIR_CALL) {
                MirBody *target = delegate(a->moduleIR, i);
                done = target && completedInput(a, fn, i, a->completed[target->id], permission);
            }
        }
        if (done) { witness = true; continue; }
        if (mirFinalReturn(b)) {
            if (!b->value || b->value->typeId != fn->decl->returnType) return 0;
            result &= outcomeProof(a, fn, b->value, permission, true, &witness);
            if (!result) return 0;
            continue;
        }
        unsigned completed = completedBranches(a, fn, b, permission);
        if (completed) witness = true;
        MirBlock *edges[] = {b->no, b->yes};
        for (size_t k = 0; k < 2; k++) {
            MirBlock *next = edges[k];
            if (!next || seen[next->id] || (completed & (1u << k))) continue;
            seen[next->id] = true;
            queue[tail++] = next;
        }
    }
    if (!witness) return 0;
    if (result == RETURN_ANY) return result;
    /* Do not advertise a conditional contract when every reachable
     * return explicitly produces the opposite constant. */
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        const MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (!mirFinalReturn(b) || !control->blocks[j].reached || control->blocks[j].stop) continue;
        if (possibleOutcomes(a->moduleIR, b->value) & result) return result;
    }
    return 0;
}

/** @brief Discover only leaves that a direct wait, poll or known helper can
 * complete. Nested products may repeat the same type many times. Do not
 * expand the full set of possible paths just to test one projection. */
static MirSet candidates(MirAnalyses *a, MirBody *fn, MirSetPool *pool) {
    MirModule *m = a->moduleIR;
    MirSet result = NULL;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, k);
            size_t arity = i->inputs.len;
            if (i->opcode != MIR_CALL || !arity) continue;
            MirSet slots;
            if (mirCompletesAccess(i) || mirPollsAccess(i)) slots = mirOne(pool, 0);
            else {
                const MirBody *target = delegate(m, i);
                if (!target) continue;
                slots = a->completed[target->id];
                if (a->outcomes) {
                    mirInclude(&slots, a->outcomes[target->id].on[0]);
                    mirInclude(&slots, a->outcomes[target->id].on[1]);
                }
            }
            for (MirSet slot = slots; slot; slot = slot->rest) {
                const MirInst *v = i->inputs.data[slot->id % arity];
                size_t pos = mirLeaseParameter(m, fn, v, slot->id / arity);
                if (pos != SIZE_MAX) mirInclude(&result, mirOne(pool, pos));
            }
        }
    }
    return mirWithout(result, a->completed[fn->id]);
}

/** @brief Lazy least fixed point over borrowed formal leaves. Recursive
 * forwarding cannot establish a guarantee by assuming its own conclusion. */
static void inferCompletions(MirAnalyses *a) {
    if (a->completed) return;
    MirModule *m = a->moduleIR;
    Vec pending;
    vecInit(&pending, m->arena, sizeof(MirBody *));
    size_t width = 0;
    a->completed = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->completed);
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        for (size_t n = 0; n < fn->params.len; n++) {
            MirParam *p = vecAt(&fn->params, n);
            if (!mirLeaseCount(m, p->typeId)) continue;
            *(MirBody **)vecPush(&pending) = fn;
            if (width < fn->blocks.len) width = fn->blocks.len;
            break;
        }
    }
    if (!width) return;
    bool *seen = arenaAlloc(m->arena, width * sizeof *seen);
    MirBlock **queue = arenaAlloc(m->arena, width * sizeof *queue);
    MirSetPool *pool = mirSetPool(m->arena);
    bool changed;
    do {
        changed = false;
        for (size_t n = pending.len; n--;) {
            MirBody *fn = *(MirBody **)vecAt(&pending, n);
            for (MirSet p = candidates(a, fn, pool); p; p = p->rest) {
                unsigned proof = guaranteed(a, fn, p->id, seen, queue);
                if (!proof) continue;
                MirSet *dst = &a->completed[fn->id];
                if (proof != RETURN_ANY) {
                    if (!a->outcomes) a->outcomes = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->outcomes);
                    dst = &a->outcomes[fn->id].on[proof == RETURN_HIGH];
                }
                changed |= mirInclude(dst, mirOne(pool, p->id));
            }
        }
    } while (changed);
}

/** @brief Only a data product admits projections. Bare tickets are opaque. */
static bool ticketCarrier(MirModule *m, MirTypeId id) {
    return mirLeaseCount(m, id) && !mirCapabilityElement(m, id, PF_COMPLETION);
}

/** @brief The address of a carrier may exist only to read its fields. MIR
 * operands are block-local, so no projection can escape across an edge. */
static bool readProjection(MirModule *m, MirBlock *b, const MirInst *address) {
    if (address->opcode != MIR_ADDR || b->value == address ||
        (address->place.kind != MP_LOCAL && address->place.kind != MP_FIELD)) return false;
    for (size_t k = address->id + 1; k < b->code.len; ++k) {
        const MirInst *use = *(MirInst **)vecAt(&b->code, k);
        if (use->value == address || use->calleeValue == address || use->place.subscript == address)
            return false;
        for (size_t n = 0; n < use->inputs.len; ++n)
            if (use->inputs.data[n] == address) return false;
        if (use->place.base != address) continue;
        if (use->place.kind != MP_FIELD) return false;
        if (use->opcode == MIR_LOAD) continue;
        /* An intermediate address is itself checked as a projection by
         * ticket(). In particular never admit an address of scalar metadata. */
        const MirType *t = mirType(m, use->typeId);
        if (use->opcode != MIR_ADDR || !t || t->kind != MT_REF || !ticketCarrier(m, t->element))
            return false;
    }
    return true;
}

/** @brief Check one path against its actual registration or incoming formal. */
static bool confinedLeaf(Execution *s, const MirInst *i, MirRegionId dest, size_t leaf) {
    const MirInst *origin = mirLeaseOrigin(s->m, s->fn, i, &leaf);
    if (!origin) return false;
    if (origin->opcode != MIR_CALL)
        return mirLeaseParameter(s->m, s->fn, origin, leaf) != SIZE_MAX;
    const MirCallSite *site = mirCallSite(s->m, origin);
    return site && mirGroup(s->fn, site->group) == MIR_GROUP_NURSERY &&
           mirOutlives(s->fn, site->group, dest);
}

/** @brief Prove confinement compositionally, not by expanding a type DAG.
 *
 * Each aggregate must initialize every direct carrier field once, from
 * an actual ticket or a nested product independently checked in this
 * block. One representative per field witnesses its unique initializer.
 * Immutable copies and projections cannot change any nested identity.
 * A specific wait still resolves its full selected path, never a sibling. */
static bool confined(Execution *s, const MirInst *i, MirRegionId dest) {
    /* The constructor already checked every live field against its scope. */
    if (i->opcode == MIR_PAYLOAD) return confinedLeaf(s, i, dest, 0);
    if (i->opcode == MIR_AGGREGATE) {
        const MirRecord *r = mirRecord(s->m, i->typeId);
        size_t leaf = 0;
        for (size_t k = 0; r && k < r->count; ++k) {
            size_t width = mirLeaseCount(s->m, r->fields[k].type);
            if (!width) continue;
            if (!confinedLeaf(s, i, dest, leaf)) return false;
            leaf += width;
        }
        return leaf != 0;
    }
    const MirInst *root = i;
    while (root && root->place.kind == MP_FIELD) root = root->place.base;
    if (!root || root->place.kind != MP_LOCAL || !root->place.key) return false;
    MirRegionId scope = bindingScope(s->fn, root->place.key);
    if (scope && !mirOutlives(s->fn, scope, dest)) return false;
    return confinedLeaf(s, i, dest, 0);
}

/** @brief Local sums carry only the permissions in their active variant.
 * They are not unconditional products and cannot be passed to helpers or
 * stored through an alias. The projected ticket itself may be delegated. */
static bool ticketSum(MirModule *m, MirTypeId id) {
    const MirEnum *e = mirEnum(m, id);
    for (size_t j = 0; e && j < e->count; ++j) {
        const MirVariant *v = &e->variants[j];
        for (size_t k = 0; k < v->count; ++k)
            if (mirLeaseCount(m, v->payloadTypes[k])) return true;
    }
    return false;
}

/** @brief A constructor test with a unique immutable origin selects one
 * successor. Compute that choice once for the permission walks and keep
 * both edges for a dynamic test. This never counts as a completed wait. */
static void ticketPaths(Execution *s, Arena *mem) {
    size_t count = s->fn->blocks.len;
    for (size_t j = 0; j < count; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&s->fn->blocks, j);
        const MirInst *test = b->value;
        if (b->term != MIR_BRANCH || !test || test->opcode != MIR_IS_VARIANT ||
            test->inputs.len != 1 || !test->name) continue;
        const MirInst *v = test->inputs.data[0];
        if (!ticketSum(s->m, v->typeId)) continue;
        const MirInst *src = mirStableOrigin(s->m, s->fn, v);
        if (!src || src->opcode != MIR_VARIANT || !src->name) continue;
        /* An empty case supplies no ticket evidence. In particular,
         * unwrapping none must not establish an impossible wait. */
        bool carries = false;
        for (size_t k = 0; k < src->inputs.len; ++k)
            if (mirLeaseCount(s->m, src->inputs.data[k]->typeId)) { carries = true; break; }
        if (!carries) continue;
        if (!s->paths) {
            s->paths = arenaAlloc(mem, count);
            memset(s->paths, RETURN_ANY, count);
        }
        s->paths[j] = !strcmp(test->name, src->name) ? RETURN_HIGH : RETURN_LOW;
    }
    if (!s->paths) return;
    memset(s->seen, 0, count * sizeof *s->seen);
    s->seen[0] = true;
    s->queue[0] = *(MirBlock **)s->fn->blocks.data;
    size_t tail = 1;
    for (size_t head = 0; head < tail; ++head) {
        MirBlock *b = s->queue[head];
        MirBlock *edges[] = {b->no, b->yes};
        for (size_t k = 0; k < 2; ++k) {
            MirBlock *next = edges[k];
            if (!next || s->seen[next->id] || !(s->paths[b->id] & (1u << k))) continue;
            s->seen[next->id] = true;
            s->queue[tail++] = next;
        }
    }
    for (size_t j = 0; j < count; ++j)
        if (!s->seen[j]) s->paths[j] = 0;
}

/** @brief A sum must have a single by-value origin and each live ticket
 * must belong to a group enclosing the destination. Other arms never
 * provide completion evidence. No new identity is assigned to a copy. */
static bool localTicketSum(Execution *s, MirBlock *b, MirInst *i) {
    if (b->value == i) return false;
    MirRegionId dest = b->scope;
    const MirInst *v = i;
    if (i->opcode != MIR_VARIANT) {
        if (i->place.kind != MP_LOCAL || (i->opcode != MIR_LOAD && i->opcode != MIR_STORE))
            return false;
        dest = bindingScope(s->fn, i->place.key);
        if (!dest || !mirOutlives(s->fn, dest, b->scope)) return false;
        if (i->opcode == MIR_STORE) {
            if (!i->declaration || !i->value || i->value->typeId != i->typeId) return false;
            v = i->value;
        }
        v = mirStableOrigin(s->m, s->fn, v);
        if (!v || v->opcode != MIR_VARIANT) return false;
    }
    for (size_t k = 0; k < v->inputs.len; ++k) {
        const MirInst *arg = v->inputs.data[k];
        if (mirCapabilityElement(s->m, arg->typeId, PF_COMPLETION)) {
            if (!confinedLeaf(s, arg, dest, 0)) return false;
        } else if (mirLeaseCount(s->m, arg->typeId) && !confined(s, arg, dest)) return false;
    }
    return true;
}

/** @brief A ticket stays in its nursery. A helper may read a formal
 * or a stable local copy to wait or forward it, but cannot let it escape. */
static bool ticket(Execution *s, MirBlock *b, MirInst *i) {
    MirModule *m = s->m;
    for (size_t n = 0; n < i->inputs.len; n++) {
        MirInst *v = i->inputs.data[n];
        if (ticketSum(m, v->typeId) && i->opcode != MIR_IS_VARIANT && i->opcode != MIR_PAYLOAD)
            return false;
        if (i->opcode == MIR_VARIANT && ticketSum(m, i->typeId)) continue; /* checked below */
        if (mirCompletesAccess(i) || (!n && mirPollsAccess(i)) || !mirLeaseCount(m, v->typeId)) continue;
        MirBody *target = delegate(m, i);
        if (!target || n >= target->params.len ||
            ((MirParam *)vecAt(&target->params, n))->typeId != v->typeId) return false;
    }
    const MirInst *base = i->place.base;
    if (base && mirCapabilityElement(m, base->typeId, PF_COMPLETION)) return false;
    const MirType *type = mirType(m, i->typeId);
    if (ticketSum(m, i->typeId)) return localTicketSum(s, b, i);
    if (type && type->kind == MT_REF && ticketSum(m, type->element)) return false;
    if (i->opcode == MIR_PAYLOAD && mirLeaseCount(m, i->typeId))
        return b->value != i && confinedLeaf(s, i, b->scope, 0);
    if (type && type->kind == MT_REF && mirCapabilityElement(m, type->element, PF_COMPLETION)) return false;
    if (type && type->kind == MT_REF && ticketCarrier(m, type->element))
        return readProjection(m, b, i) && confined(s, i, b->scope);
    if (i->place.kind == MP_FIELD && mirLeaseCount(m, i->typeId)) {
        if (b->value == i) return false;
        if (i->opcode == MIR_LOAD) return confined(s, i, b->scope);
        if (i->opcode != MIR_STORE || !base || base->opcode != MIR_AGGREGATE ||
            !ticketCarrier(m, base->typeId)) return false;
        const MirRecord *record = mirRecord(m, base->typeId);
        size_t index = mirFieldIndex(record, i->place.key);
        return index != SIZE_MAX && record->fields[index].type == i->typeId;
    }
    if (ticketCarrier(m, i->typeId)) {
        if (b->value == i) return false;
        if (i->opcode == MIR_AGGREGATE) return confined(s, i, b->scope);
        if (i->place.kind != MP_LOCAL) return false;
        if (i->opcode == MIR_LOAD) return confined(s, i, b->scope);
        return i->opcode == MIR_STORE && i->declaration && i->value &&
               i->value->typeId == i->typeId && confined(s, i->value, b->scope);
    }
    if (!mirCapabilityElement(m, i->typeId, PF_COMPLETION)) return true;
    if (b->value == i) return false;
    if (i->opcode == MIR_CALL) return mirGroup(s->fn, mirCallSite(m, i)->group) == MIR_GROUP_NURSERY;
    if (i->place.kind == MP_INDEX) return ticketArray(s,i);
    if (i->place.kind != MP_LOCAL) return false;
    MirRegionId dest = bindingScope(s->fn, i->place.key);
    if (!dest) return mirSourceParameter(m, s->fn, i) != SIZE_MAX;
    if (!mirOutlives(s->fn, dest, b->scope)) return false;
    if (i->opcode == MIR_LOAD) return true;
    if (i->opcode != MIR_STORE || !i->value || i->value->typeId != i->typeId) return false;
    const MirInst *v = i->value;
    MirRegionId source = 0;
    if (v->opcode == MIR_CALL) source = mirCallSite(m, v)->group;
    if (v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL)
        source = mirEnclosingGroup(s->fn, bindingScope(s->fn, v->place.key), MIR_GROUP_NURSERY);
    if (i->declaration && v->opcode == MIR_PAYLOAD) return confinedLeaf(s, v, dest, 0);
    if (i->declaration && v->place.kind == MP_FIELD) return confined(s, v, dest);
    if (!source && i->declaration && mirLeaseParameter(m, s->fn, v, 0) != SIZE_MAX) return true;
    return source && mirOutlives(s->fn, source, dest);
}

/** @brief Include indirect backing storage and compatible aliases witnessed
 * by actual callers. The formal alias relation is pairwise, not transitive. */
static MirSet backing(Execution *s, const MirInst *arg, bool aliases) {
    const MirProvenance *p = mirProvenance(s->a, arg->uid);
    MirSet roots = p ? p->sources : NULL;
    MirSet todo = roots;
    while (todo) {
        MirSet added = NULL;
        for (MirSet k = todo; k; k = k->rest) mirInclude(&added, s->facts->writes[k->id]);
        todo = mirWithout(added, roots);
        mirInclude(&roots, todo);
    }
    if (!aliases) return roots;
    MirSet result = roots;
    for (MirSet k = roots; k && k->id < s->validity->formalCount; k = k->rest)
        mirInclude(&result, s->validity->aliases[k->id]);
    return result;
}

/** @brief Refine an alias only with a proof relative to this launch group. */
static bool separate(Execution *s, const MirInst *a, const MirInst *b) {
    if (!s->ranges) s->ranges = mirLoanRanges(s->m, s->fn);
    return mirLoansSeparate(s->ranges, s->loanGroup, a, b);
}

typedef struct {
    const MirInst *arg;
    MirSet held;
    bool exclusive;
    const MirInst *freshAt;
} Loan;

typedef struct { const MirInst *arg; MirLoanCarrier value; } CarrierEntry;

/** @brief Resolve a record address at most once per operand and body. */
static MirLoanCarrier loanCarrier(Execution *s, const MirInst *arg) {
    const MirType *t = mirType(s->m, arg->typeId);
    if (!t) return (MirLoanCarrier){0};
    MirTypeId type = t->kind == MT_REF ? t->element : arg->typeId;
    if (!mirRecord(s->m, type) || !mirBorrowedAggregate(s->m, type)) return (MirLoanCarrier){0};
    for (size_t k = 0; k < s->carriers.len; ++k) {
        const CarrierEntry *e = vecAt(&s->carriers, k);
        if (e->arg == arg) return e->value;
    }
    if (!s->carriers.len) vecInit(&s->carriers, s->m->arena, sizeof(CarrierEntry));
    CarrierEntry *e = vecPush(&s->carriers);
    e->arg = arg;
    e->value = mirLoanCarrier(s->a, s->fn, arg);
    return e->value;
}

/** @brief A disjoint wrapper field proves independence of the slots
 * only. Also compare the actual views, including against raw accesses.
 * Loading the descriptor itself touches the slot. Using that value as an
 * operand or indexing through it additionally touches the payload. */
static bool separateLoan(Execution *s, Loan loan, const MirInst *other, bool place) {
    MirLoanCarrier left = loanCarrier(s, loan.arg);
    if (place && other->place.kind == MP_DEREF && other->place.base->opcode == MIR_ADDR)
        other = other->place.base;
    const MirInst *field = other->place.kind == MP_INDEX ? other->place.base : other;
    bool slot = place && other->place.kind == MP_FIELD;
    bool view = field->opcode == MIR_LOAD && field->place.kind == MP_FIELD &&
                mirIsView(mirType(s->m, field->typeId));
    MirLoanCarrier right = loanCarrier(s, slot || view ? field->place.base : other);
    if (left.view && right.view) {
        if (left.slot == right.slot && (!left.field || !right.field || !strcmp(left.field, right.field)))
            return false;
        return slot || !mirOverlaps(backing(s, left.view, true), backing(s, right.view, false)) ||
               separate(s, left.view, right.view);
    }
    if (left.view) return separate(s, left.view, other);
    if (right.view) return slot ? !mirOverlaps(loan.held, right.slot) : separate(s, loan.arg, right.view);
    return separate(s, loan.arg, other);
}

/** @brief Check whether this exact loan operand is freshly allocated before registration.
 *
 * A block-local allocation dominates each execution of the registration.
 * Only this exact operand is renewed. Other aliases of the site still
 * conflict, including aliases saved by a previous loop iteration. */
static bool renewed(Execution *s, MirBlock *begin, size_t start, const MirInst *arg) {
    const MirInst *v = arg;
    if (v->opcode == MIR_ADDR && v->place.kind == MP_DEREF) v = v->place.base;
    if (v->opcode == MIR_LOAD) v = mirLocalSource(s->fn, v);
    if (!v || v->opcode != MIR_ALLOC || v->data.reuse) return false;
    for (size_t k = 0; k < start; k++)
        if (*(MirInst **)vecAt(&begin->code, k) == v) return true;
    return false;
}

/** @brief Check reads, writes and calls against a pending shared or exclusive loan. */
static bool conflicts(Execution *s, Loan loan, MirInst *i) {
    MirSet held = loan.held;
    if (i->opcode == MIR_STORE || (loan.exclusive && i->opcode == MIR_LOAD)) {
        /* Initializing a fresh allocation cannot affect loans registered by
         * prior iterations, even at the same static allocation site. */
        MirInst *base = i->place.base;
        if (base && !(base->opcode == MIR_ALLOC && !base->data.reuse) &&
            mirOverlaps(held, backing(s, base, false)) && !separateLoan(s, loan, i, true)) return true;
        if (i->place.kind == MP_LOCAL)
            for (MirSet k = held; k; k = k->rest)
                if (s->addresses[k->id] && !strcmp(s->addresses[k->id], i->place.key)) return true;
    }
    if (i->opcode == MIR_END)
        for (MirSet k = held; k; k = k->rest)
            if (s->addresses[k->id] && !strcmp(s->addresses[k->id], i->name)) return true;
    if (loan.exclusive && mirReadsBytes(s->m, i)) {
        for (size_t k = 0; k < i->inputs.len; k++) {
            MirInst *v = i->inputs.data[k];
            if (mirOverlaps(held, backing(s, v, false)) && !separateLoan(s, loan, v, false)) return true;
        }
    }
    if (i->opcode != MIR_CALL || mirCompletesAccess(i)) return false;
    const MirCallContract *c = mirCallContract(s->a, i);
    const MirCallSite *site = mirCallSite(s->m, i);
    for (size_t k = 0; k < i->inputs.len; k++) {
        const MirCallArgument *arg = c && k < c->count ? &c->args[k] : NULL;
        const MirType *t = arg ? mirType(s->m, arg->formal) : NULL;
        bool writer = site && site->group && t && t->writable;
        if (writer && t->kind == MT_REF) {
            const MirRecord *r = mirRecord(s->m, t->element);
            if (r && providerHas(r->role, PF_STATE)) writer = false;
        }
        if (!loan.exclusive && !writer && arg && !arg->invalidated &&
            !(arg->passing.observed & (MIR_ACCESS_WRITE | MIR_ACCESS_CONSUME))) continue;
        MirInst *v = i->inputs.data[k];
        if (i == loan.freshAt && v == loan.arg) continue;
        if (mirOverlaps(held, backing(s, v, false)) && !separateLoan(s, loan, v, false)) return true;
    }
    return false;
}

/** @brief Follow a bounded chain of stable ticket copies to the originating call. */
static const MirInst *registration(Execution *s, const MirInst *v, size_t leaf) {
    const MirInst *origin = mirLeaseOrigin(s->m, s->fn, v, &leaf);
    return origin && origin->opcode == MIR_CALL ? origin : NULL;
}

/** @brief Instantiate a normal-return guarantee with its exact actual
 * operand. Multiple guaranteed parameters can end at a single call. */
static void completedEdges(Execution *s, Vec *edges, MirProcessEdge edge) {
    const MirInst *i = edge.instruction;
    MirBody *target = delegate(s->m, i);
    if (!target || !i->inputs.len) return;
    for (MirSet p = s->a->completed[target->id]; p; p = p->rest) {
        const MirInst *v = i->inputs.data[p->id % i->inputs.len];
        edge.kind = MIR_PROCESS_WAIT;
        edge.origin = registration(s, v, p->id / i->inputs.len);
        edge.group = edge.origin ? mirCallSite(s->m, edge.origin)->group : 0;
        *(MirProcessEdge *)vecPush(edges) = edge;
    }
}

/** @brief Check a task loan until a proven wait for that registration or its enclosing group join.
 *
 * Explore paths from each spawn until the exact ticket is joined or its
 * group closes. A backedge reaching the same launch with outstanding work
 * invalidates the singleton proof: keep those loans to the group boundary. */
static const char *checkLoan(Execution *s, MirBlock *begin, size_t start, MirLaunch *job,
                             Loan loan, bool individual) {
    int line = mirLine(s->a->origins, job->uid);
    if (mirOverlaps(loan.held, s->facts->program) && mirGlobalEffects(s->a, s->fn->id)->mutableAccess)
        return arenaPrintf(s->m->arena, "L%d: task loan may reach mutable program state", line);
    for (MirSet p = loan.held; p; p = p->rest) {
        const MirSite *site = &s->facts->sites[p->id];
        if (site->producer == MIR_ADDR && !mirOutlives(s->fn, site->originScope, job->group))
            return arenaPrintf(s->m->arena, "L%d: borrowed %s does not live until nursery S%zu joins",
                               line, site->name, job->group);
    }
    const MirInst *launch = *(MirInst **)vecAt(&begin->code, start - 1);
    memset(s->seen, 0, s->fn->blocks.len * sizeof *s->seen);
    s->queue[0] = begin;
    size_t tail = 1;
    for (size_t head = 0; head < tail; head++) {
        MirBlock *b = s->queue[head];
        bool done = false;
        for (size_t k = head ? 0 : start; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (mirScopeDrain(i) && i->data.arenaId == job->group) { done = true; break; }
            if (individual && i->uid == job->uid)
                return checkLoan(s, begin, start, job, loan, false);
            /* A helper can access other arguments before waiting. Check the
             * entire call before applying its normal-return guarantees. */
            if (conflicts(s, loan, i)) {
                s->execution->failure = i;
                s->execution->loanOrigin = launch;
                s->execution->conflict = loan.exclusive ? "access may race an exclusive task loan" :
                                                          "write may race a read-only task loan";
                return arenaPrintf(s->m->arena, "L%d: %s from L%d until S%zu joins",
                                   mirLine(s->a->origins, i->uid), s->execution->conflict, line, job->group);
            }
            if (individual && mirHas(job->joins, i->uid)) { done = true; break; }
            if (i == s->control->blocks[b->id].stop) { done = true; break; }
        }
        if (done) continue;
        unsigned completed = individual && (s->polls || s->a->outcomes) ?
                             completedBranches(s->a, s->fn, b, (Permission){.launch=launch}) : 0;
        MirBlock *edges[] = {b->no, b->yes};
        for (size_t k = 0; k < 2; k++) {
            if (s->paths && !(s->paths[b->id] & (1u << k))) continue;
            MirBlock *p = edges[k];
            if (!p || s->seen[p->id] || (completed & (1u << k))) continue;
            s->seen[p->id] = true;
            s->queue[tail++] = p;
        }
    }
    return NULL;
}

/** @brief Test whether a resource wait is reachable without an earlier claim of this task.
 *
 * A claim is statically repeated only if every path from this registration
 * to the await crosses another claim. Ambiguous tickets keep the runtime guard. */
static bool firstClaimPossible(Execution *s, MirBlock *begin, size_t start,
                               const MirInst *spawn, const MirInst *wait) {
    memset(s->seen, 0, s->fn->blocks.len * sizeof *s->seen);
    s->queue[0] = begin;
    size_t tail = 1;
    for (size_t head = 0; head < tail; head++) {
        MirBlock *b = s->queue[head];
        bool stop = false;
        for (size_t k = head ? 0 : start; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i == wait) return true;
            if (i == spawn || (mirCompletesAccess(i) && registration(s, i->inputs.data[0], 0) == spawn)) {
                stop = true;
                break;
            }
        }
        if (stop) continue;
        MirBlock *edges[] = {b->no, b->yes};
        for (size_t k = 0; k < 2; k++) {
            if (s->paths && !(s->paths[b->id] & (1u << k))) continue;
            MirBlock *p = edges[k];
            if (!p || s->seen[p->id]) continue;
            s->seen[p->id] = true;
            s->queue[tail++] = p;
        }
    }
    return false;
}

/** @brief Record proven waits and reject repeated receipt of a resource result. */
static const char *joins(Execution *s, MirBlock *begin, size_t start, MirInst *spawn, MirLaunch *job) {
    for (size_t n = 0; n < s->execution->edgeCount; n++) {
        const MirProcessEdge *edge = &s->execution->edges[n];
        if (edge->origin != spawn || (s->paths && !s->paths[edge->block->id])) continue;
        const MirInst *i = edge->instruction;
        mirInclude(&job->joins, mirOne(s->facts->pool, i->uid));
        if (mirCompletesAccess(i) && (mirValueObligations(s->m, i->typeId).effective & MIR_VALUE_RESOURCE) &&
            !firstClaimPossible(s, begin, start, spawn, i))
            return arenaPrintf(s->m->arena, "L%d: task result already received from L%d",
                               mirLine(s->a->origins, i->uid), mirLine(s->a->origins, spawn->uid));
    }
    return NULL;
}

/** @brief Classify arguments by their declared permissions and by what
 * the selected body actually does, including transitive global access. */
static const char *launch(Execution *s, MirBlock *begin, size_t start, MirInst *i, MirLaunch *job) {
    MirModule *m = s->m;
    const MirCallSite *site = mirCallSite(m, i);
    s->loanGroup = site->group;
    *job = (MirLaunch){.uid = i->uid, .group = site->group};
    int line = mirLine(s->a->origins, i->uid);
    const MirCallContract *c = mirCallContract(s->a, i);
    const MirGlobalEffects *effects = mirGlobalEffects(s->a, mirCallee(m, i));
    if (!c || c->count != i->inputs.len || !effects || effects->unknown ||
        effects->mutableAccess || effects->threadUnsafe)
        return arenaPrintf(m->arena, "L%d: worker may access mutable globals or unsigned thread effects", line);
    const char *error = joins(s, begin, start, i, job);
    if (error) return error;
    Loan *loans = arenaAllocZero(m->arena, c->count * sizeof *loans);
    for (size_t k = 0; k < c->count; k++) {
        const MirCallArgument *arg = &c->args[k];
        const MirType *t = mirType(m, arg->formal);
        if (!t) return "unresolved worker input";
        MirTypeId root = t->kind == MT_REF ? t->element : arg->formal;
        const MirRecord *r = mirRecord(m, root);
        if (r && providerHas(r->role, PF_STATE)) {
            /* The provider serializes access to its state. A reference
             * still lends the handle slot itself to the worker. */
            if (t->kind == MT_REF) {
                if (arg->invalidated || arg->retainedBy ||
                    (arg->passing.observed & (MIR_ACCESS_WRITE | MIR_ACCESS_CONSUME)))
                    return arenaPrintf(m->arena, "L%d: worker may overwrite shared handle %zu", line, k+1);
                const MirInst *v = i->inputs.data[k];
                loans[k] = (Loan){v, backing(s, v, true), false, NULL};
                mirInclude(&job->borrowed, loans[k].held);
            }
            mirInclude(&job->shared, mirOne(s->facts->pool, k));
        } else if (t->kind == MT_REF || mirIsView(t)) {
            /* A view returned through join retains its original provenance.
             * Storage in another argument or via a foreign call has no such bound. */
            const MirInst *v = i->inputs.data[k];
            bool wrapped = t->writable && !mirPublishable(m, t->element);
            MirLoanCarrier holder = {0};
            if (wrapped && t->kind == MT_REF) holder = loanCarrier(s, v);
            if (arg->invalidated || arg->retainedBy || !c->body ||
                c->body->limit || ((arg->passing.observed & MIR_ACCESS_RETAIN) && !arg->returned) ||
                (arg->passing.observed & MIR_ACCESS_CONSUME) ||
                (!t->writable && (arg->passing.observed & MIR_ACCESS_WRITE)) ||
                (wrapped && !holder.view) || (t->writable && arg->returned))
                return arenaPrintf(m->arena, "L%d: worker argument %zu requires a bounded loan", line, k+1);
            MirSet held = holder.view ? mirUnion(holder.slot, backing(s, holder.view, true)) : backing(s, v, true);
            loans[k] = (Loan){v, held, t->writable, NULL};
            if (t->writable && !loans[k].held)
                return arenaPrintf(m->arena, "L%d: missing exclusive storage origin", line);
            mirInclude(t->writable ? &job->exclusive : &job->borrowed, loans[k].held);
        } else if (mirCapabilityElement(m, arg->formal, PF_RELEASE) &&
                   mirReceives(m, c->declaration, k)) {
            mirInclude(&job->transferred, mirOne(s->facts->pool, k));
        } else if (!mirSendable(m, arg->formal)) {
            return arenaPrintf(m->arena, "L%d: worker argument %zu has dependent storage", line, k+1);
        } else if (mirReceives(m, c->declaration, k)) {
            mirInclude(&job->transferred, mirOne(s->facts->pool, k));
        } else if (mirShape(m, arg->formal) != MIR_PLAIN || t->kind == MT_FUNCTION ||
                   (mirValueObligations(m, arg->formal).effective & MIR_VALUE_RESOURCE)) {
            return arenaPrintf(m->arena, "L%d: worker argument %zu needs explicit ownership transfer", line, k+1);
        }
    }
    for (size_t k = 0; k < c->count; k++) {
        if (!loans[k].held) continue;
        for (size_t n = 0; n < k; n++)
            if ((loans[k].exclusive || loans[n].exclusive) &&
                mirOverlaps(loans[k].held, loans[n].held) && !separateLoan(s, loans[k], loans[n].arg, false))
                return arenaPrintf(m->arena, "L%d: overlapping worker loans %zu and %zu", line, n+1, k+1);
        if (loans[k].exclusive && renewed(s, begin, start, loans[k].arg)) loans[k].freshAt = i;
        bool individual = (job->joins || s->polls || s->a->outcomes) && !c->args[k].returned;
        error = checkLoan(s, begin, start, job, loans[k], individual);
        if (error) return error;
    }
    return NULL;
}

/** @brief Associate the live control graph with activation boundaries.
 * Keep the call target, resume and close successors on their MIR nodes. */
static void processEdges(Execution *s, MirExecution *result, bool tickets) {
    Vec edges;
    vecInit(&edges, s->m->arena, sizeof(MirProcessEdge));
    for (size_t n = 0; n < s->fn->blocks.len; n++) {
        const MirBlockControl *path = &s->control->blocks[n];
        if (!path->reached) continue;
        MirBlock *b = *(MirBlock **)vecAt(&s->fn->blocks, n);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const MirCallSite *site = mirCallSite(s->m, i);
            MirProcessEdge edge = {.block=b, .instruction=i};
            if (site && !mirProviderCall(i)) {
                const MirDecl *d = mirDecl(s->m, site->declId);
                edge.group = site->group;
                if (site->group) edge.kind = mirGroup(s->fn, site->group) == MIR_GROUP_NURSERY ?
                                              MIR_PROCESS_SPAWN : MIR_PROCESS_REGISTER;
                else if (site->partition) edge.kind = MIR_PROCESS_PARTITION;
                else if (d && d->yieldType) edge.kind = MIR_PROCESS_CREATE;
                else if (d && d->resumes) edge.kind = MIR_PROCESS_RESUME;
                else {
                    if (tickets && i->inputs.len) completedEdges(s, &edges, edge);
                    goto next;
                }
            } else if (mirPollsAccess(i)) {
                s->polls = true;
                goto next;
            } else if (mirCompletesAccess(i)) {
                edge.kind = MIR_PROCESS_WAIT;
                edge.origin = registration(s, i->inputs.data[0], 0);
                if (edge.origin) edge.group = mirCallSite(s->m, edge.origin)->group;
            } else if (mirScopeDrain(i) && mirGroup(s->fn, i->data.arenaId)) {
                edge.group = i->data.arenaId;
                edge.kind = i->data.cancel ? MIR_PROCESS_CANCEL : MIR_PROCESS_JOIN;
            } else if (mirIndependentCall(i)) {
                ProviderEvent event = providerMethod(i->data.provider)->event;
                if (event == PE_PUBLISH) edge.kind = MIR_PROCESS_PUBLISH;
                else if (event == PE_READ) edge.kind = MIR_PROCESS_READ;
                else if (event == PE_HOLD) edge.kind = MIR_PROCESS_HOLD;
                else goto next;
            } else goto next;
            *(MirProcessEdge *)vecPush(&edges) = edge;
next:
            if (i == path->stop) break;
        }
        if (!path->stop && mirResumableReturn(b))
            *(MirProcessEdge *)vecPush(&edges) = (MirProcessEdge){.block=b, .kind=MIR_PROCESS_SUSPEND};
    }
    result->edgeCount = edges.len;
    result->edges = (const MirProcessEdge *)edges.data;
}

/** @brief Discover each launch once. The resulting table is independent
 * of the native thread implementation and survives no change to the MIR. */
const MirExecution *mirExecution(MirAnalyses *a, MirBodyId id) {
    const MirControl *control = mirControl(a, id);
    if (!control) return NULL;
    MirModule *m = a->moduleIR;
    MirBody *fn = vecAt(&m->bodies, id);
    Arena *mem = m->arena;
    if (!a->execution) a->execution = arenaAllocZero(mem, m->bodies.len * sizeof *a->execution);
    if (a->execution[id]) return a->execution[id];
    MirExecution *result = a->execution[id] = arenaAllocZero(mem, sizeof *result);
    Execution s = {.a=a, .m=m, .fn=fn, .control=control, .execution=result};
    bool borrowed = false;
    for (size_t n = 0; n < fn->params.len; n++) {
        const MirParam *p = vecAt(&fn->params, n);
        if (!mirLeaseCount(m, p->typeId)) continue;
        borrowed = true;
        if (!synchronous(fn->decl) || !mirLeasePublishable(m, p->typeId)) {
            result->blocked = "a borrowed task needs a synchronous native helper and an independent, copyable result";
            return result;
        }
    }
    bool nursery = false;
    for (size_t k = 0; k < fn->groups.len; k++)
        nursery |= ((MirGroup *)vecAt(&fn->groups, k))->kind == MIR_GROUP_NURSERY;
    if (borrowed || nursery) inferCompletions(a);
    if (borrowed) {
        result->completed = a->completed[id];
        if (a->outcomes) result->outcomes = &a->outcomes[id];
    }
    processEdges(&s, result, borrowed || nursery);
    /* A partition call joins before returning. The provider guards physical
     * overlap, but cannot protect globals or references retained by helpers. */
    for (size_t k = 0; k < result->edgeCount; k++) {
        if (result->edges[k].kind != MIR_PROCESS_PARTITION) continue;
        const MirInst *i = result->edges[k].instruction;
        const MirCallContract *c = mirCallContract(a, i);
        const MirGlobalEffects *g = mirGlobalEffects(a, mirCallee(m, i));
        bool safe = c && c->body && !c->body->limit && c->count == i->inputs.len &&
                    g && !g->unknown && !g->mutableAccess && !g->threadUnsafe;
        for (size_t n = 3; safe && n < c->count; n++) {
            const MirCallArgument *arg = &c->args[n];
            const MirType *t = mirType(m, arg->formal);
            if (!mirIsView(t)) continue;
            if (!mirPublishable(m, t->element)) {
                result->failure = i;
                result->blocked = arenaPrintf(mem, "L%d: parallel view %zu needs independent elements",
                                              mirLine(a->origins, i->uid), n-2);
                return result;
            }
            unsigned denied = MIR_ACCESS_RETAIN | MIR_ACCESS_CONSUME;
            if (!t->writable) denied |= MIR_ACCESS_WRITE;
            safe = !arg->invalidated && !arg->retainedBy && !(arg->passing.observed & denied);
        }
        if (!safe) {
            result->failure = i;
            result->blocked = arenaPrintf(mem, "L%d: unsafe parallel worker effects or retained storage",
                                          mirLine(a->origins, i->uid));
            return result;
        }
    }
    if (!nursery && !borrowed) {
        for (size_t j = 0; j < fn->blocks.len; j++) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
            for (size_t k = 0; k < b->code.len; k++) {
                MirInst *i = *(MirInst **)vecAt(&b->code, k);
                if (!mirLeaseCount(m, i->typeId)) continue;
                result->failure = i;
                result->blocked = arenaPrintf(mem, "L%d: task handle must stay in its nursery",
                                              mirLine(a->origins, i->uid));
                return result;
            }
        }
        return result;
    }
    const MirFacts *f = mirFacts(a, id);
    if (f->limit) { result->blocked = "missing task lifetime evidence"; return result; }
    s.facts = f;
    s.validity = mirValidity(a, id);
    s.addresses = arenaAllocZero(mem, (f->siteCount+1) * sizeof *s.addresses);
    s.seen = arenaAlloc(mem, fn->blocks.len * sizeof *s.seen);
    s.queue = arenaAlloc(mem, (fn->blocks.len+1) * sizeof *s.queue);
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode != MIR_ADDR || i->place.kind != MP_LOCAL) continue;
            const MirProvenance *p = mirProvenance(a, i->uid);
            if (p && mirSingle(p->sources)) s.addresses[p->sources->id] = i->place.key;
        }
    }
    ticketPaths(&s, mem);
    Vec jobs;
    vecInit(&jobs, mem, sizeof(MirLaunch));
    for (size_t j = 0; j < fn->blocks.len && !result->blocked; j++) {
        if (!control->blocks[j].reached || (s.paths && !s.paths[j])) continue;
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len && !result->blocked; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const MirCallSite *call = mirCallSite(m, i);
            if (!ticket(&s, b, i))
                result->blocked = arenaPrintf(mem, "L%d: task handle must stay in its nursery",
                                             mirLine(a->origins, i->uid));
            if (!result->blocked && call && call->group && mirGroup(fn, call->group) == MIR_GROUP_NURSERY) {
                MirLaunch *job = vecPush(&jobs);
                result->blocked = launch(&s, b, k+1, i, job);
            }
            if (result->blocked && !result->failure) result->failure = i;
            if (i == control->blocks[j].stop) break;
        }
    }
    result->launches = (const MirLaunch *)jobs.data;
    result->count = jobs.len;
    return result;
}
