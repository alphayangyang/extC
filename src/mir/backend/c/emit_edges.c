#include "emit_internal.h"

/** @brief An omitted Arena is not enough to prove an edge empty. A group can
 * still own pending work, and a hoisted reference can keep a graph alive. */
bool mcEdgeEffects(const McEdges *e, const MirBlock *b, MirScopeEdge edge) {
    /* With no other action on this edge, returning discards plain stack
     * bindings before another poll. A keeper or a suspended frame outlives
     * that return, and counted exits must still decrement their references. */
    bool discard = mirFinalReturn(b) && e->stackLocals && e->gc->tier == MIR_GC_SWEEP;
    for (size_t k = 0; k < edge.count; ++k) {
        const MirInst *i = edge.events[k];
        size_t s = i->data.arenaId;
        if (e->storage->scopes[s] != MIR_STORAGE_OMIT || i->inputs.len ||
            (e->fn->groups.len && mirGroup(e->fn, s)) || (e->queues && e->queues[s]) ||
            (e->gc->jointTypes && e->gc->jointPoll[i->uid]) ||
            (e->gc->ops && !discard && !mirScopeEnter(i) && s != e->fn->root &&
             mcClearExitedRoots(NULL, e->gc, e->locals, e->fn, s, false)))
            return true;
    }
    return false;
}

/** @brief Only thread forward jumps. A reverse walk gives the final target in
 * one lookup and leaves an actual label on every cycle. The checked CFG
 * itself is immutable: reachability, value ids and root maps stay valid. */
const size_t *mcForwardEdges(const McEdges *e, const MirControl *control) {
    size_t *next = NULL, n = e->fn->blocks.len;
    for (size_t j = n; j-- > 0;) {
        if (next) next[j] = j;
        const MirBlock *b = *(MirBlock **)vecAt(&e->fn->blocks, j);
        if (!control->blocks[j].reached || control->blocks[j].stop ||
            b->term != MIR_JUMP || b->value || b->yes->id <= j) continue;
        MirScopeEdge edge = mirScopeEdge(b);
        if (edge.codeLen || mcEdgeEffects(e, b, edge)) continue;
        if (!next) {
            next = arenaAlloc(e->m->arena, n * sizeof *next);
            for (size_t k = j + 1; k < n; ++k) next[k] = k;
        }
        next[j] = next[b->yes->id];
    }
    return next;
}

/** @brief Run after evaluating the terminator's inputs and before the transfer.
 * Ordered drain events, user destructors and cancellation remain in the executable
 * prefix, which can itself branch or diverge before reaching this edge. */
void mcEmitEdge(Buf *out, const McEdges *e, MirBlock *b, MirScopeEdge edge,
                const OperandPlan *plan, const char *clear) {
    const MirReclamation *gc = e->gc;
    for (size_t k = 0; k < edge.count; ++k) {
        MirInst *i = edge.events[k];
        size_t s = i->data.arenaId;
        bool local = e->storage->scopes[s] == MIR_STORAGE_LOCAL;
        bool joint = gc->jointTypes && mcJointPush(out, e->m, gc, e->fn, b, i, e->locals, plan, NULL);
        if (mirScopeEnter(i)) {
            /* Domain policy operands are evaluated before the transition. */
            if (!e->fn->decl->unchecked && e->access->guard[i->uid])
                for (size_t j = 0; j < i->inputs.len; ++j)
                    mcGuardOperand(out, e->m, e->access, mcInput(i, j), e->path, mirLine(e->origins, i->uid));
            if (mirGroup(e->fn, s) == MIR_GROUP_NURSERY)
                bufPrintf(out, "    nursery_open(&%sgroup%zu);\n", e->fn->decl->resumes ? "state->" : "", s);
            if (local) bufPrintf(out, "    a%zu = (Arena){%s};\n", s, e->cache);
        } else {
            if (e->queues && e->queues[s]) {
                if (e->slots && local) bufPrintf(out, "    retire_live(&a%zu);\n", s);
                bufPrintf(out, "    while (q%zu) { struct Pending *p = q%zu; q%zu = p->next; p->run(p); %sextc_disown(p); }\n",
                          s, s, s, gc->jointTypes ? "j_leave(&p->roots); " : "");
            } else if (e->restore && local) {
                if (clear) bufPuts(out, clear);
                else mcRestoreArray(out, e->m, b, i, e->storage, plan, gc->countedExit);
            }
            if (local) bufPrintf(out, "    arena_drop(&a%zu);\n", s);
        }
        if (joint) bufPrintf(out, "    j_stack = jf%zu.prev;\n", i->uid);
        if (gc->ops && !mirScopeEnter(i) && s != e->fn->root)
            mcClearExitedRoots(out, gc, e->locals, e->fn, s, local);
    }
}
