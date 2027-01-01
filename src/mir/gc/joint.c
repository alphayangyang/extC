#include "analysis_internal.h"
#include <string.h>

/** @brief A synchronous read-only call cannot extend the lifetime of a
 * previous issue. Require a checked leaf with no storage effects and a result with no managed edges. */
static bool noEscapeCall(MirModule *m, const GcPlan *p, const MirInst *i) {
    const GcInstruction *g = &p->instructions[i->uid];
    if (g->effect == GP_OUTPUT) return true;
    if (g->effect != GP_DIRECT || gcRootType(p, i->typeId)) return false;
    const MirCallSite *site = mirCallSite(m, i);
    if (!site || site->kind != MIR_CALL_DIRECT || site->group || site->partition ||
        site->deferScope || site->implicitCopy || site->boxedFrame) return false;
    size_t id = mirCallee(m, i);
    if (id >= m->bodies.len) return false;
    MirBody *target = vecAt(&m->bodies, id);
    if (target->decl->resumes || target->groups.len || target->decl->unchecked) return false;
    // A read of a plain record can set the aggregate RETAIN operation
    // even when no formal escapes. Check the leaf body itself: no stores,
    // derived addresses, allocation, opaque calls or suspended execution.
    for (size_t k = 0; k < target->blocks.len; ++k) {
        MirBlock *block = *(MirBlock **)vecAt(&target->blocks, k);
        for (size_t j = 0; j < block->code.len; ++j) {
            const MirInst *step = *(MirInst **)vecAt(&block->code, j);
            if (step->opcode == MIR_LOAD || mirOperation(step->opcode) == MIR_CONST ||
                mirScopeEnter(step) || mirScopeExit(step)) continue;
            if (step->opcode != MIR_CALL || p->instructions[step->uid].effect != GP_OUTPUT)
                return false;
        }
    }
    return true;
}

/** @brief Prove that a repeated root-home record dies before its next issue.
 *
 * A local alias can pass through an arbitrary number of value constructors,
 * matches and phi bindings. G8 liveness handles all of those. Reject any
 * escape channel on the reachable suffix except a reflexive field write:
 * two adjacent reads of the same variable cannot connect distinct objects.
 * The home is local, so no result can take its address to a caller.
 */
static bool diesBeforeIssue(MirModule *m, const GcPlan *p, MirBody *fn, MirBlock *start,
                            MirInst *site, MirArenaArg home, bool *seen, MirBlock **todo) {
    const GcBodyPlan *body = &p->bodies[fn->id];
    const MirType *t = mirType(m, site->typeId);
    if (home.ownerSlot || home.scope != fn->root || body->storage->scopes[fn->root] != MIR_STORAGE_LOCAL ||
        t->kind != MT_REF || !mirRecord(m, t->element) || site->inputs.len || site->data.payload ||
        fn->groups.len || fn->decl->resumes || body->pinned || p->instructions[site->uid].roots)
        return false;
    memset(seen, 0, fn->blocks.len * sizeof *seen);
    size_t n = 0;
    MirBlock *b = start;
    seen[start->id] = true;
    for (;;) {
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            switch (i->opcode) {
            case MIR_CALL:
                if (!noEscapeCall(m, p, i)) return false;
                break;
            case MIR_GAP: case MIR_ENV:
                return false;
            case MIR_CAST:
                if (i->inputs.len && gcRootType(p, (i->inputs.data[0])->typeId)) return false;
                break;
            case MIR_STORE: {
                if (i->place.kind == MP_LOCAL || !gcRootType(p, i->typeId)) break;
                const MirInst *x = i->place.base, *v = i->value;
                if (i->place.kind != MP_FIELD || !x || !v || x->id + 1 != v->id ||
                    x->opcode != MIR_LOAD || v->opcode != MIR_LOAD ||
                    x->place.kind != MP_LOCAL || v->place.kind != MP_LOCAL ||
                    strcmp(x->place.key, v->place.key)) return false;
                break;
            }
            default: break;
            }
        }
        MirBlock *edges[] = {b->yes, b->no};
        for (size_t k = 0; k < 2; ++k) {
            MirBlock *to = edges[k];
            if (!to || seen[to->id]) continue;
            seen[to->id] = true;
            todo[n++] = to;
        }
        if (!n) return true;
        b = todo[--n];
    }
}

/** @brief A local whose only address uses are synchronous finalizers has
 * no outstanding alias at a poll. The ordinary live set already includes it
 * on every path to its release (both ADDR and END read the local). Require
 * the verified temporary liveness after the call to exclude any later use
 * of the address. Other address uses keep the original whole-body pin. */
static MirSet jointPins(const GcPlan *p, MirBody *fn, const bool *poll) {
    const GcBodyPlan *body = &p->bodies[fn->id];
    MirSet all = body->pinned, cleanup = NULL, keep = NULL;
    if (!all || fn->decl->resumes || fn->groups.len) return all;
    MirModule *m = p->analysis->moduleIR;
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        for (size_t l = 0; l < b->code.len; ++l) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, l);
            if (i->opcode != MIR_ADDR && i->opcode != MIR_ACTIVE) continue;
            size_t slot = gcBinding(body, i);
            if (slot == SIZE_MAX || slot < fn->params.len || !mirHas(all, slot)) continue;
            MirSet bit = mirOne(p->pool, slot);
            if (i->opcode == MIR_ADDR && l + 2 < b->code.len && gcRootType(p, i->typeId)) {
                const MirInst *call = *(MirInst **)vecAt(&b->code, l + 1);
                const MirInst *end = *(MirInst **)vecAt(&b->code, l + 2);
                const MirCallSite *site = mirCallSite(m, call);
                const MirDecl *d = site && site->kind == MIR_CALL_DIRECT ? mirDecl(m, site->declId) : NULL;
                if (d && d->releaseHook && !site->deferScope && !site->group && !poll[call->uid] &&
                    call->inputs.len == 1 && call->inputs.data[0] == i &&
                    end->opcode == MIR_END && gcBinding(body, end) == slot &&
                    !mirHas(p->instructions[end->uid].roots, body->bindings.len + i->uid)) {
                    mirInclude(&cleanup, bit);
                    continue;
                }
            }
            mirInclude(&keep, bit);
        }
    }
    return mirWithout(all, mirWithout(cleanup, keep));
}

/** @brief A copied descriptor may be the only remaining reference to its backing
 * block. Track occupancy even without a drop hook, but only for element
 * layouts that can actually be reconstituted from external storage.
 * Read-only and writable views of the same nested layout share a C type. */
static const bool *externalRoots(MirAnalyses *a, const bool *types) {
    MirModule *m = a->moduleIR;
    if (!m->bodies.len || !mirValidity(a, 0)->external) return NULL;
    bool *slots = NULL;
    for (size_t k = 0; k < m->declarations.len; ++k) {
        const MirDecl *d = mirDecl(m, k);
        if (d->primitive != PRIM_VIEW) continue;
        MirTypeId item = mirType(m, d->returnType)->element;
        if (!types[item] || mirManagedElement(m, item) || (slots && slots[item])) continue;
        if (!slots) slots = arenaAllocZero(m->arena, m->types.len * sizeof *slots);
        slots[item] = true;
        if (mirIsView(mirType(m, item))) {
            for (size_t j = 1; j < m->types.len; ++j)
                if (mirSameViewLayout(m, item, j)) slots[j] = true;
        }
    }
    return slots;
}

/** @brief Evaluate isolation per lexical group. The registry and mutable globals
 * are roots of every collection in this unit, regardless of the entry point.
 * A partition always borrows parent storage, but has its own implicit group. */
static void planGroups(MirAnalyses *a, MirReclamation *r) {
    MirModule *m = a->moduleIR;
    const char *common = m->bodies.len && mirValidity(a, 0)->external ? "external-leases" : NULL;
    for (size_t k = 0; !common && k < m->globals.len; ++k) {
        const MirGlobal *g = vecAt(&m->globals, k);
        if ((g->writable || g->cleanup) && r->jointTypes[g->typeId]) common = "global-root";
    }
    MirJointGroup **groups = NULL;
    for (size_t k = 0; k < m->calls.len; ++k) {
        const MirCallSite *s = vecAt(&m->calls, k);
        if (s->partition) { r->jointShared = true; continue; }
        if (!s->group) continue;
        MirBody *fn = vecAt(&m->bodies, s->caller);
        if (mirGroup(fn, s->group) != MIR_GROUP_NURSERY) continue;
        if (!groups) groups = arenaAllocZero(m->arena, m->bodies.len * sizeof *groups);
        if (!groups[s->caller])
            groups[s->caller] = arenaAllocZero(m->arena, fn->parents.len * sizeof(MirJointGroup));
        MirJointGroup *g = &groups[s->caller][s->group];
        const MirDecl *d = mirDecl(m, s->declId);
        if (d && r->jointTypes[d->returnType]) r->jointResults = true;
        if (g->reason) continue;
        g->uid = s->uid;
        g->reason = common ? common : !d ? "unknown-target" : NULL;
        if (!g->reason) {
            const MirTypeId *args = (const MirTypeId *)d->parameterTypes.data;
            for (size_t j = 0; j < d->parameterTypes.len; ++j) {
                if (mirType(m, args[j])->kind == MT_FUNCTION) g->reason = "callback";
                else if (r->jointTypes[args[j]]) g->reason = "root-argument";
                if (g->reason) { g->argument = j + 1; break; }
            }
        }
        if (g->reason) r->jointShared = true;
    }
    r->jointGroups = (const MirJointGroup *const *)groups;
    for (size_t k = 0; groups && k < m->calls.len; ++k) {
        const MirCallSite *s = vecAt(&m->calls, k);
        if (!s->group || s->partition || !groups[s->caller]) continue;
        if (!groups[s->caller][s->group].reason &&
            mirGroup(vecAt(&m->bodies, s->caller), s->group) == MIR_GROUP_NURSERY) {
            r->jointPrivate = true;
            break;
        }
    }
}

/** @brief Assign one implementation to every allocation in the verified plan. */
void mirPlanJoint(MirAnalyses *a, MirReclamation *r) {
    MirModule *m = a->moduleIR;
    const GcPlan *p = r->plan;
    bool *weak = arenaAllocZero(m->arena, m->types.len * sizeof *weak);
    for (size_t j = 0; j < m->declarations.len; ++j) {
        const MirDecl *d = mirDecl(m, j);
        if (d->primitive >= PRIM_WEAK_ADDR && d->primitive <= PRIM_WEAK_GEN)
            weak[*(const MirTypeId *)mirInstance(m, j)->arguments.data] = true;
    }
    MirGcRoute *routes = arenaAllocZero(m->arena, m->instructionCount * sizeof *routes);
    r->routes = routes;
    size_t accounted = 0;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirStorage *s = p->bodies[j].storage;
        bool *seen = arenaAlloc(m->arena, fn->blocks.len * sizeof *seen);
        MirBlock **todo = arenaAlloc(m->arena, fn->blocks.len * sizeof *todo);
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                if (i->opcode != MIR_ALLOC) continue;
                const GcInstruction *g = &p->instructions[i->uid];
                const MirType *t = mirType(m, i->typeId);
                MirTypeId id = t->element;
                const MirRecord *rec = mirRecord(m, id);
                MirGcRoute route;
                if (g->allocation == GP_NO_HOME) {
                    /* Report-only MIR may still contain a rejected lifetime. */
                    r->planError = "missing allocation home in production GC plan";
                    return;
                }
                if (mirCapabilityElement(m, i->data.payload, PF_STATE)) route = MIR_ROUTE_SYNC;
                else if (i->data.upgrade || (t->kind == MT_REF && weak[id])) route = MIR_ROUTE_WEAK;
                else if (i->data.reuse || (r->privateSlots && r->privateSlots[i->uid])) route = MIR_ROUTE_REUSE;
                else if ((rec && rec->activation) || mirSlotPayload(m, id) ||
                         (mirValueObligations(m, id).effective & MIR_VALUE_RELEASE)) route = MIR_ROUTE_CLEANUP;
                else route = mirBatchRoute(a, fn, s, i, b, g->home, seen, todo);
                if (route == MIR_ROUTE_NONE && diesBeforeIssue(m, p, fn, b, i, g->home, seen, todo)) {
                    if (!r->privateSlots) r->privateSlots = arenaAllocZero(m->arena, m->instructionCount);
                    r->privateSlots[i->uid] = 1;
                    route = MIR_ROUTE_REUSE;
                }
                if (route == MIR_ROUTE_NONE) route = MIR_ROUTE_TRACE;
                routes[i->uid] = route;
                r->routeCounts[route]++;
                ++accounted;
            }
        }
    }
    if (accounted != r->sites) {
        r->planError = "incomplete production allocation routes";
        return;
    }
    r->closedGap = r->reason;
    if (!r->routeCounts[MIR_ROUTE_TRACE]) {
        bool owned = r->routeCounts[MIR_ROUTE_SYNC] || r->routeCounts[MIR_ROUTE_WEAK] ||
                     r->routeCounts[MIR_ROUTE_CLEANUP];
        r->tier = owned ? MIR_GC_OWNED : MIR_GC_IDLE;
        r->reason = owned ? "explicit-lifetimes" : "scoped-sites";
        return;
    }
    r->tier = MIR_GC_JOINT;
    r->reason = "joint-incremental";
    bool *types = arenaAllocZero(m->arena, m->types.len * sizeof *types);
    for (size_t id = 1; id < m->types.len; ++id) types[id] = gcRootType(p, id);
    r->jointTypes = types;
    r->jointSlots = externalRoots(a, types);
    planGroups(a, r);
    bool *poll = arenaAllocZero(m->arena, m->instructionCount * sizeof *poll);
    bool *calls = arenaAllocZero(m->arena, m->bodies.len * sizeof *calls);
    r->jointPoll = poll;
    /* Reachability through the concrete call graph, including recursive SCCs.
     * Foreign re-entry, indirect dispatch and cleanup can call native code. */
    bool cleanup = r->routeCounts[MIR_ROUTE_CLEANUP] || r->routeCounts[MIR_ROUTE_SYNC];
    bool *deferred = arenaAllocZero(m->arena, m->bodies.len * sizeof *deferred);
    for (size_t k = 0; k < m->calls.len; ++k) {
        const MirCallSite *site = vecAt(&m->calls, k);
        if (!site->deferScope) continue;
        cleanup = true;
        if (site->caller < m->bodies.len) deferred[site->caller] = true;
    }
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < m->bodies.len; ++j) {
            MirBody *fn = vecAt(&m->bodies, j);
            const MirStorage *storage = p->bodies[j].storage;
            for (size_t k = 0; k < fn->blocks.len; ++k) {
                MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
                for (size_t l = 0; l < b->code.len; ++l) {
                    MirInst *i = *(MirInst **)vecAt(&b->code, l);
                    const GcInstruction *g = &p->instructions[i->uid];
                    if (i->opcode == MIR_CALL) {
                        size_t to = mirCallee(m, i);
                        const MirCallSite *site = mirCallSite(m, i);
                        /* A shared launch can finish a pending round, even when
                         * the worker is allocation-free or a previous job joined. */
                        bool shared = site->group && r->jointGroups && r->jointGroups[j] &&
                                      r->jointGroups[j][site->group].reason;
                        poll[i->uid] = shared || site->partition || (to < m->bodies.len ? calls[to] :
                            g->effect != GP_OUTPUT && g->effect != GP_INTRINSIC &&
                            g->effect != GP_BULK && g->effect != GP_WEAK);
                    } else if (mirScopeEnter(i))
                        poll[i->uid] = mirGroup(fn, i->data.arenaId) == MIR_GROUP_NURSERY;
                    else if (i->opcode == MIR_ALLOC) poll[i->uid] = routes[i->uid] == MIR_ROUTE_TRACE;
                    else if (mirScopeExit(i) && g->effect != GP_HANDOFF) {
                        /* An omitted arena emits no drop. A channel in another
                         * function cannot turn that empty edge into a safepoint.
                         * Preserve group close, queued releases, resumptions and
                         * all materialized cleanup. Direct hooks are MIR_CALLs. */
                        size_t scope = i->data.arenaId;
                        poll[i->uid] = deferred[j] || (cleanup &&
                            (fn->groups.len || fn->decl->resumes || !storage ||
                             scope >= storage->scopeCount || storage->scopes[scope] != MIR_STORAGE_OMIT));
                    } else poll[i->uid] = g->effect == GP_HANDOFF;
                    if (poll[i->uid] && !calls[j]) calls[j] = changed = true;
                }
            }
        }
    } while (changed);
    MirSet *pins = arenaAlloc(m->arena, m->bodies.len * sizeof *pins);
    for (size_t j = 0; j < m->bodies.len; ++j)
        pins[j] = calls[j] ? jointPins(p, vecAt(&m->bodies, j), poll) : p->bodies[j].pinned;
    r->jointPins = pins;
}

/** @brief Address-exposed positions stay roots through accesses by aliases. */
MirSet mirJointRoots(const MirReclamation *gc, MirBodyId body, size_t uid) {
    const GcPlan *p = gc->plan;
    return mirUnion(gc->jointPins[body], p->instructions[uid].roots);
}
