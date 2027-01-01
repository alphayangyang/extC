#include "analysis_internal.h"
#include <string.h>

/* The work list never needs the Cartesian product of all local states.
 * For each binding we follow both incoming states separately. A compiler
 * generated active test on that binding prunes exactly one successor. */
typedef struct {
    MirBlock *block;
    unsigned state;
    const MirInst *move;
} Edge;

enum { UNBORN, ACTIVE, ENDED };

typedef struct {
    MirAnalyses *a;
    MirBody *fn;
    const MirBlockControl *control;
    MirIncoming *incoming; /* built lazily for an ambiguous joined view */
    const MirFacts *facts;
    const char **bindings;
    uint8_t *seen, *pending, *tests;
    bool guarded;
    MirBlock **queue;
    Edge *edges;
    const MirInst *current, *moved, *failedMove;
    size_t tail;
} Walk;

/** @brief Add each incoming state once, including loop backedges. */
static void schedule(Walk *w, MirBlock *b, unsigned state) {
    if (!b || !w->control[b->id].reached) return;
    unsigned mask = 1u << state;
    if (w->seen[b->id] & mask) return;
    w->seen[b->id] |= mask;
    w->edges[w->tail++] = (Edge){b, state, state == ENDED ? w->moved : NULL};
}

/** @brief An address can leave its original block by way of another binding. */
static bool aliases(Walk *w, MirSet roots, MirInst *v) {
    if (!v || !roots) return false;
    const MirProvenance *p = mirProvenance(w->a, v->uid);
    if (!p) return false;
    if (mirOverlaps(roots, p->sources)) return true;
    for (MirSet s = p->sources; s; s = s->rest)
        if (mirOverlaps(roots, w->facts->writes[s->id])) return true;
    return false;
}

/** @brief Only direct stores can change these bindings. Refuse to
 * refine a value when its address can be passed to another operation. */
static bool unaddressed(Walk *w, const char *key) {
    for (size_t j = 0; j < w->fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&w->fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *op = *(MirInst **)vecAt(&b->code, k);
            if (op->place.kind == MP_LOCAL && !strcmp(op->place.key, key) &&
                op->opcode != MIR_LOAD && op->opcode != MIR_STORE) return false;
        }
    }
    return true;
}

/** @brief Refine a joined view only when all incoming edges on which
 * the owner has ended supply an independent value. Never chase addresses
 * or mutable storage, and leave cycles and larger joins conservative. */
static bool independentView(Walk *w, MirSet roots, MirBlock *block, size_t before,
                            const char *owner, const char *view, bool crossedEnd, unsigned *budget) {
    if (!*budget) return false;
    --*budget;
    for (size_t n = before; n; --n) {
        MirInst *i = *(MirInst **)vecAt(&block->code, n - 1);
        if (i->opcode == MIR_END && !strcmp(i->name, owner)) {
            /* A replacement view can be installed before the move. Beyond
             * that move a store to the owner cannot rule out this edge. */
            crossedEnd = true;
            if (!view) return false;
        }
        if (i->opcode != MIR_STORE || i->place.kind != MP_LOCAL) continue;
        /* An active definition with no intervening end cannot have fed
         * this path of the activity walk. */
        if (!strcmp(i->place.key, owner)) return !crossedEnd;
        if (!view || strcmp(i->place.key, view)) continue;
        MirInst *v = i->value;
        if (v && v->opcode == MIR_STRING) return true;
        /* The merged local may also be fed by an unrelated slice on
         * this edge. Check the original value before its sources join.
         * Missing or partial provenance is not evidence of independence. */
        const MirProvenance *p = v ? mirProvenance(w->a, v->uid) : NULL;
        if (p && p->reached && !p->opaque && !p->gaps && !aliases(w, roots, v))
            return true;
        /* A value loaded earlier must be traced from its definition,
         * not from the point at which the copy was installed. */
        if (v && v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL &&
            mirIsView(mirType(w->a->moduleIR, v->typeId))) {
            if (unaddressed(w, v->place.key)) {
                for (size_t k = n - 1; k; --k) {
                    MirInst *def = *(MirInst **)vecAt(&block->code, k - 1);
                    if (def == v) return independentView(w, roots, block, k - 1, owner, v->place.key, crossedEnd, budget);
                    if (def->opcode == MIR_END && !strcmp(def->name, owner)) return false;
                }
            }
        }
        /* The stored value may depend on the owner. Only a proof that
         * this edge is active (not ended) can exclude it now. */
        view = NULL;
    }
    MirIncoming *p = &w->incoming[block->id];
    if (!p->count || p->count > 2) return false;
    return independentView(w, roots, p->first, p->first->code.len, owner, view, crossedEnd, budget) &&
           (p->count == 1 || independentView(w, roots, p->second, p->second->code.len, owner, view, crossedEnd, budget));
}

/** @brief A joined slice may borrow on the active edge and contain a
 * separate value on the consumed edge. Require a complete proof for this use,
 * including that the SSA load did not precede the transfer. */
static bool readsValue(Walk *w, MirSet roots, MirInst *v, const char *owner,
                       MirBlock *block, size_t use) {
    if (!aliases(w, roots, v)) return false;
    if (!w->moved || v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL ||
        !mirIsView(mirType(w->a->moduleIR, v->typeId)) ||
        !unaddressed(w, v->place.key)) return true;
    for (size_t n = use + 1; n; --n) {
        MirInst *op = *(MirInst **)vecAt(&block->code, n - 1);
        if (op->opcode == MIR_END && !strcmp(op->name, owner)) return true;
        if (op != v) continue;
        if (!w->incoming) w->incoming = mirPredecessors(w->a->moduleIR->arena, w->fn);
        unsigned budget = 64;
        return !independentView(w, roots, block, n - 1, owner, v->place.key, false, &budget);
    }
    return true;
}

/** @brief Check uses in the caller, including a reference evaluated before a later argument. */
static bool readsAlias(Walk *w, MirSet roots, MirInst *i, const char *key, MirBlock *block, size_t k) {
    if (!roots) return false;
    if (readsValue(w, roots, i->place.base, key, block, k) ||
        readsValue(w, roots, i->value, key, block, k)) return true;
    if (i->opcode == MIR_LOAD && readsValue(w, roots, i, key, block, k)) return true;
    for (size_t n = 0; n < i->inputs.len; n++)
        if (readsValue(w, roots, i->inputs.data[n], key, block, k)) return true;
    return false;
}

/** @brief An explicit end can retire one concrete activation before
 * the enclosing Arena. Require a single origin for the closed handle. */
static bool closesFrame(Walk *w, MirBlock *b, size_t k, size_t site) {
    if (k < 2) return false;
    const MirInst *end = *(MirInst **)vecAt(&b->code, k);
    if (end->opcode != MIR_END) return false;
    const MirInst *call = *(MirInst **)vecAt(&b->code, k-1);
    if (call->opcode != MIR_CALL || call->inputs.len != 1) return false;
    const MirInst *handle = call->inputs.data[0];
    const MirType *t = mirType(w->a->moduleIR, handle->typeId);
    if (!t || t->kind != MT_COROUTINE || handle->opcode != MIR_LOAD ||
        handle->place.kind != MP_LOCAL || strcmp(handle->place.key, end->name)) return false;
    const MirProvenance *p = mirProvenance(w->a, handle->uid);
    return p && !p->opaque && mirOnly(p->sources, site);
}

/** @brief Queued snapshots run after ordinary releases. Suspended
 * activations close before those releases or at a proven explicit close. */
static bool endsBeforeDrain(Walk *w, const char *key, MirBlock *begin, size_t start, MirRegionId scope,
                            size_t activation) {
    memset(w->pending, 0, w->fn->blocks.len);
    size_t tail = 1;
    w->queue[0] = begin;
    for (size_t head = 0; head < tail; head++) {
        MirBlock *b = w->queue[head];
        bool stop = false;
        for (size_t k = head ? 0 : start; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i == w->control[b->id].stop ||
                (mirScopeExit(i) && i->data.arenaId == scope)) {
                stop = true;
                break;
            }
            if (activation != SIZE_MAX &&
                ((mirScopeDrain(i) && i->data.arenaId == scope) ||
                 closesFrame(w, b, k, activation))) {
                stop = true;
                break;
            }
            if (i->opcode == MIR_END && !strcmp(i->name, key)) return true;
        }
        if (stop) continue;
        MirBlock *next[] = {b->yes, b->no};
        for (size_t k = 0; k < 2; k++) {
            MirBlock *p = next[k];
            if (!p || w->pending[p->id]) continue;
            w->pending[p->id] = 1;
            w->queue[tail++] = p;
        }
    }
    return false;
}

/** @brief A live resource can keep an address into another owner, as a
 * pin guard does. Moving the whole owner would leave the guard attached
 * to its empty replacement. Views into independent storage are separate
 * sites and still carry their runtime access witness. */
static const char *pinnedTransfer(Walk *w, MirSet held, MirInst *i) {
    if (!held) return NULL;
    /* An explicit end is a transfer out of the slot even when @empty
     * immediately reactivates it. A guard still names the old owner. */
    if (i->opcode == MIR_END) {
        for (MirSet s = held; s; s = s->rest) {
            const char *binding = w->bindings[s->id];
            if (binding && !strcmp(binding, i->name)) return binding;
        }
        return NULL;
    }
    if (i->uid >= w->a->origins->uses.len) return NULL;
    MirUseOrigin *use = vecAt(&w->a->origins->uses, i->uid);
    if (!use->swapPosition && use->form != MIR_FROM_TAKE && use->form != MIR_FROM_SWAP &&
        !(i->opcode == MIR_STORE && use->store == MIR_USE_UPDATE)) return NULL;
    MirTypeId type = i->typeId;
    if (use->swapPosition)
        type = mirType(w->a->moduleIR, type)->element;
    if (!(mirValueObligations(w->a->moduleIR, type).effective & MIR_VALUE_RESOURCE)) return NULL;
    const MirInst *owner = i;
    if (i->opcode == MIR_CALL && i->inputs.len) owner = i->inputs.data[0];
    if (owner->place.kind != MP_LOCAL) return NULL;
    for (MirSet s = held; s; s = s->rest) {
        const char *binding = w->bindings[s->id];
        if (binding && !strcmp(binding, owner->place.key))
            return owner->place.key;
    }
    return NULL;
}

/** @brief Resolve a generated payload's source spelling on errors only. */
static const char *ownerName(Walk *w, const char *key) {
    Vec *bindings = &w->a->origins->bindings;
    for (size_t j = 0; j < bindings->len; j++) {
        MirBindingOrigin *b = vecAt(bindings, j);
        if (b->body == w->fn->id && !strcmp(key, b->key)) return b->spelling;
    }
    return key;
}

/** @brief A synchronous call may read or mutate the owner, but must not
 * publish its address, even temporarily through another argument. */
static bool temporaryBorrow(MirAnalyses *a, MirInst *call, size_t arg) {
    if (call->opcode != MIR_CALL || mirProviderCall(call)) return false;
    const MirCallContract *c = mirCallContract(a, call);
    if (!c || c->target != MIR_TARGET_NATIVE || c->gaps || arg >= c->count ||
        !c->body || c->body->effects.activates || c->site->kind != MIR_CALL_DIRECT ||
        c->site->group || c->site->deferScope || c->site->boxedFrame) return false;
    const MirCallArgument *p = &c->args[arg];
    /* Resizing an owning buffer can end checked views. This is not
     * publication of the owner. Every address use (including a call
     * actually returning a view) must still pass the confinement test. */
    if (p->invalidated) {
        const MirType *t = mirType(a->moduleIR, p->formal);
        const MirRecord *r = t && t->kind == MT_REF ? mirRecord(a->moduleIR, t->element) : NULL;
        if (!p->checked || !r || !r->ownsStorage) return false;
    }
    return (p->passing.mode == MIR_PASS_REF || p->passing.mode == MIR_PASS_MUT) &&
           !p->passing.reasons && !(p->passing.observed & (MIR_ACCESS_RETAIN | MIR_ACCESS_CONSUME)) &&
           !p->returned && !p->retainedBy && !p->storedIn && !p->contentsIn;
}

/** @brief Match the address of the whole binding, never a projection. */
static bool ownerAddress(const MirInst *v, const char *key) {
    return v && v->opcode == MIR_ADDR && v->place.kind == MP_LOCAL && !strcmp(v->place.key, key);
}

/** @brief MIR operands are block-local. Accept one direct consumer per
 * address, with no spill, projection or intervening end. Check the whole
 * body, including loop backedges and paths that reinitialize the owner.
 * Cleanup calls consume the old value immediately before its matching end. */
static const MirInst *unprovenBorrow(MirAnalyses *a, MirBody *fn, const MirInst *move) {
    const char *key = move->name;
    bool proven = false;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        MirInst *pending = NULL;
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (ownerAddress(i, key)) {
                if (pending) return pending;
                pending = i;
                continue;
            }
            if (pending && i->opcode == MIR_END && !strcmp(i->name, key)) return pending;
            if (i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL && !strcmp(i->place.key, key)) {
                if (i->uid >= a->origins->uses.len) return i;
                MirSourceForm form = ((MirUseOrigin *)vecAt(&a->origins->uses, i->uid))->form;
                /* Replacement snapshots are compiler-owned values, not user loans. */
                if (form != MIR_FROM_MOVE && form != MIR_FROM_RESULT) return i;
            }
            if (ownerAddress(i->value, key)) return i->value;
            if (ownerAddress(i->place.base, key) ||
                ownerAddress(i->place.subscript, key) || ownerAddress(i->calleeValue, key)) return i;
            for (size_t n = 0; n < i->inputs.len; ++n) {
                MirInst *addr = i->inputs.data[n];
                if (!ownerAddress(addr, key)) continue;
                if (pending != addr) return addr;
                pending = NULL;
                if (temporaryBorrow(a, i, n)) {
                    proven = true;
                    continue;
                }
                if (i->opcode != MIR_CALL || i->inputs.len != 1 || k + 1 >= b->code.len) return addr;
                const MirDecl *d = mirDecl(a->moduleIR, mirCallSite(a->moduleIR, i)->declId);
                MirInst *end = *(MirInst **)vecAt(&b->code, k + 1);
                if (!d || !d->releaseHook || end->opcode != MIR_END || strcmp(end->name, key) ||
                    end->uid >= a->origins->uses.len ||
                    ((MirUseOrigin *)vecAt(&a->origins->uses, end->uid))->form == MIR_FROM_MOVE) return addr;
            }
        }
        if (pending || ownerAddress(b->value, key)) return pending ? pending : b->value;
    }
    return proven ? NULL : move;
}

/** @brief Discover the unique owner and check every reachable transition for that name. */
static const char *checkOwner(Walk *w, const char *key) {
    MirModule *m = w->a->moduleIR;
    MirRegionId scope = SIZE_MAX;
    const MirDecl *d = w->fn->decl;
    bool incoming = false, handle = false, resource = false, release = false;
    const MirInst *move = NULL;
    for (size_t k = 0; d->incomingBindings && k < d->parameterTypes.len; k++)
        if (d->incomingBindings[k] && !strcmp(d->incomingBindings[k], key)) incoming = true;
    MirSet roots = NULL;
    for (size_t j = 0; j < w->fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&w->fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            w->current = i;
            if (i->opcode == MIR_END && !strcmp(i->name, key) &&
                i->uid < w->a->origins->uses.len &&
                ((MirUseOrigin *)vecAt(&w->a->origins->uses, i->uid))->form == MIR_FROM_MOVE)
                move = i;
            if (i->place.kind != MP_LOCAL || strcmp(i->place.key, key)) continue;
            if (i->declaration) {
                const MirType *type = mirType(m, i->typeId);
                handle = type && type->kind == MT_COROUTINE;
                unsigned flags = mirValueObligations(m, i->typeId).effective;
                resource = (flags & MIR_VALUE_RESOURCE) != 0;
                release = (flags & MIR_VALUE_RELEASE) != 0;
                if (scope != SIZE_MAX)
                    return arenaPrintf(m->arena, "invalid resource owner %s", key);
                scope = b->scope;
            }
            if (i->opcode == MIR_ADDR) {
                const MirProvenance *p = mirProvenance(w->a, i->uid);
                if (p) mirInclude(&roots, p->sources);
            }
        }
    }
    if (scope == SIZE_MAX) return arenaPrintf(m->arena, "missing resource owner %s", key);
    if (!resource && !handle && !move) return arenaPrintf(m->arena, "invalid resource owner %s", key);
    MirSet held = NULL;
    for (MirSet s = roots; s; s = s->rest) mirInclude(&held, w->facts->writes[s->id]);
    memset(w->seen, 0, w->fn->blocks.len);
    w->tail = 0;
    schedule(w, *(MirBlock **)w->fn->blocks.data, UNBORN);
    for (size_t head = 0; head < w->tail; head++) {
        MirBlock *b = w->edges[head].block;
        unsigned state = w->edges[head].state;
        w->moved = w->edges[head].move;
        const MirInst *stop = w->control[b->id].stop;
        MirInst *test = NULL;
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            w->current = i;
            bool local = i->place.kind == MP_LOCAL && !strcmp(i->place.key, key);
            bool end = i->opcode == MIR_END && !strcmp(i->name, key);
            if (local && i->opcode == MIR_RESERVE) {
                if (state == ACTIVE) return arenaPrintf(m->arena, "re-entered active owner %s", key);
                state = UNBORN;
                continue;
            }
            bool use = local && i->opcode != MIR_STORE;
            if (state == UNBORN && (end || use))
                return arenaPrintf(m->arena, "L%d: use before initialization of %s",
                                   mirLine(w->a->origins, i->uid), ownerName(w, key));
            if ((state != ACTIVE && (end || use)) || (state == ENDED && readsAlias(w, roots, i, key, b, k))) {
                w->failedMove = w->moved;
                return arenaPrintf(m->arena, incoming ? "L%d: take parameter %s was already delivered or dropped" :
                                   w->moved ? "L%d: use after move of %s; assign a whole value first" :
                                   "L%d: use after drop of %s; assign a whole value first",
                                   mirLine(w->a->origins, i->uid), ownerName(w, key));
            }
            const char *pinned = state == ACTIVE ? pinnedTransfer(w, held, i) : NULL;
            if (pinned && strcmp(key, pinned))
                return arenaPrintf(m->arena, "L%d: cannot transfer %s while resource %s holds its address",
                                   mirLine(w->a->origins, i->uid), pinned, key);
            const MirCallSite *call = mirCallSite(m, i);
            if (call && call->deferScope && aliases(w, roots, i->inputs.data[0]) &&
                endsBeforeDrain(w, key, b, k + 1, call->deferScope, SIZE_MAX))
                return arenaPrintf(m->arena, "L%d: deferred release outlives resource %s",
                                   mirLine(w->a->origins, i->uid), key);
            if (roots && call) {
                size_t body = mirCallee(m, i);
                const MirFacts *child = body == SIZE_MAX ? NULL : mirFacts(w->a, body);
                if (child && child->effects.activates) {
                    const MirConstraints *c = mirConstraints(w->a, w->fn->id);
                    const MirProvenance *p = mirProvenance(w->a, i->uid);
                    for (MirSet s = p ? p->sources : NULL; s && c; s = s->rest) {
                        const MirSite *site = &w->facts->sites[s->id];
                        if (site->uid != i->uid || !mirOverlaps(w->facts->writes[s->id], roots)) continue;
                        if (endsBeforeDrain(w, key, b, k + 1, c->sites[s->id].selected, s->id))
                            return arenaPrintf(m->arena, "L%d: suspended call may outlive resource %s",
                                               mirLine(w->a->origins, i->uid), key);
                    }
                }
            }
            /* Live dynamic slots drain at arena exit. The address of an
             * owned local must therefore outlive the activation running that
             * drain, just as for an explicitly queued old value. */
            if (roots && (i->opcode == MIR_ALLOC || i->opcode == MIR_CALL)) {
                const MirType *t = mirType(m, i->typeId);
                if (t && (t->kind == MT_REF || mirIsView(t)) &&
                    (mirValueObligations(m, t->element).effective & MIR_VALUE_RELEASE)) {
                    const MirConstraints *c = mirConstraints(w->a, w->fn->id);
                    const MirProvenance *p = mirProvenance(w->a, i->uid);
                    for (MirSet s = p ? p->sources : NULL; s && c; s = s->rest) {
                        const MirSite *site = &w->facts->sites[s->id];
                        if ((site->producer != MIR_ALLOC && site->producer != MIR_CALL) ||
                            !mirOverlaps(w->facts->writes[s->id], roots)) continue;
                        size_t home = c->sites[s->id].selected;
                        if (endsBeforeDrain(w, key, b, k + 1, home, SIZE_MAX))
                            return arenaPrintf(m->arena, "L%d: Arena cleanup outlives resource %s",
                                               mirLine(w->a->origins, i->uid), key);
                    }
                }
            }
            if (i->opcode == MIR_ACTIVE && !strcmp(i->name, key)) {
                test = i;
                w->tests[b->id] |= state == ACTIVE ? MIR_LIVE : MIR_INACTIVE;
                if (w->tests[b->id] == MIR_MAYBE_LIVE) w->guarded = true;
            }
            if (end || (local && i->opcode == MIR_STORE)) {
                if (test) return "owner changed after activity test";
                if (state == ACTIVE && i->declaration) return arenaPrintf(m->arena, "re-entered active owner %s", key);
                state = end ? ENDED : ACTIVE;
                w->moved = end && move && i->uid < w->a->origins->uses.len &&
                    ((MirUseOrigin *)vecAt(&w->a->origins->uses, i->uid))->form == MIR_FROM_MOVE ? i : NULL;
            }
            if (state == ACTIVE && mirScopeExit(i) && i->data.arenaId == scope) {
                /* A handle is copyable. Its activation belongs to the owning
                 * Arena, and can survive the binding that was reassigned. */
                if (!handle && (release || !move))
                    return arenaPrintf(m->arena, "L%d: missing end for %s", mirLine(w->a->origins, i->uid), key);
                state = UNBORN;
            }
            if (i == stop) break;
        }
        if (stop) continue;
        if (!test || state == ACTIVE) schedule(w, b->yes, state);
        if (!test || state != ACTIVE) schedule(w, b->no, state);
    }
    return NULL;
}

/** @brief Keep ordinary locals free of state bits and of per-owner flow analysis. */
MirActivity *mirInferActivity(MirAnalyses *a, MirBody *fn) {
    Arena *mem = a->moduleIR->arena;
    MirActivity *out = arenaAllocZero(mem, sizeof *out);
    if (fn->closedScalar && !a->moduleIR->revision) return out;
    Vec names, guarded;
    vecInit(&names, mem, sizeof(const char *));
    vecInit(&guarded, mem, sizeof(const char *));
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const char *name = i->name;
            if (i->opcode == MIR_ALLOC || i->opcode == MIR_RESERVE) {
                if (!mirCheckInitialization(a, fn, b, i, out)) return out;
                if (i->opcode == MIR_ALLOC ||
                    !(mirValueObligations(a->moduleIR, i->typeId).effective & MIR_VALUE_RELEASE)) continue;
                name = i->place.key;
            } else if (i->opcode != MIR_ACTIVE && i->opcode != MIR_END) continue;
            /* Owner replay caches activity, not the current callees' retention
             * contracts. Recheck these rare moves even on an activity hit. */
            if (i->opcode == MIR_END && i->uid < a->origins->uses.len &&
                ((MirUseOrigin *)vecAt(&a->origins->uses, i->uid))->checkBorrow) {
                const MirInst *bad = unprovenBorrow(a, fn, i);
                if (bad) {
                    out->failure = i;
                    if (bad != i) out->borrow = bad;
                    const char *label = ownerName(&(Walk){.a = a, .fn = fn}, name);
                    out->blocked = arenaPrintf(mem, "cannot move `%s` after its address was taken", label);
                    return out;
                }
            }
            size_t n = 0;
            while (n < names.len && strcmp(*(const char **)vecAt(&names, n), name)) n++;
            if (n == names.len) *(const char **)vecPush(&names) = name;
        }
    }
    if (!names.len) return out;
    Buf key = {0};
    if (a->reuse && mirReplayOwners(a, fn, &names, out, &key)) return out;
    Walk w = {.a = a, .fn = fn, .control = mirControl(a, fn->id)->blocks, .facts = mirFacts(a, fn->id),
              .tests = arenaAllocZero(mem, fn->blocks.len),
              .seen = arenaAlloc(mem, fn->blocks.len),
              .pending = arenaAlloc(mem, fn->blocks.len),
              .queue = arenaAlloc(mem, (fn->blocks.len + 1) * sizeof(MirBlock *)),
              .edges = arenaAlloc(mem, 3 * fn->blocks.len * sizeof(Edge))};
    w.bindings = arenaAllocZero(mem, (1 + w.facts->siteCount) * sizeof *w.bindings);
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode != MIR_ADDR || i->place.kind != MP_LOCAL) continue;
            const MirProvenance *p = mirProvenance(a, i->uid);
            if (p && mirSingle(p->sources)) w.bindings[p->sources->id] = i->place.key;
        }
    }
    for (size_t k = 0; k < names.len && !out->blocked; k++) {
        const char *name = *(const char **)vecAt(&names, k);
        w.guarded = false;
        w.current = NULL;
        out->blocked = checkOwner(&w, name);
        if (out->blocked) {
            out->failure = w.current;
            out->moved = w.failedMove;
        }
        if (w.guarded) *(const char **)vecPush(&guarded) = name;
    }
    out->tests = w.tests;
    out->names = (const char *const *)guarded.data;
    out->count = guarded.len;
    if (key.len && !out->blocked) mirRecordOwners(a, fn, &names, out, &key);
    return out;
}
