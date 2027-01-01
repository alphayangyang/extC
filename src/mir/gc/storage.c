#include "analysis_internal.h"

/* Requests for a supplied home already converge through the capability
 * fixed point. Validate selected placements, including across loops.
 * A locally owned arena is never passed back to the caller. */
static const char *planFunction(MirAnalyses *a, MirBody *fn, MirStorage *out, size_t *targets,
                                MirArenaOperands *operands) {
    MirModule *m = a->moduleIR;
    const MirConstraints *solution = mirConstraints(a, fn->id);
    const MirCapabilities *caps = mirCapabilities(a, fn->id);
    if (!solution) return "analysis limit";
    const MirBorrow *borrow = mirBorrow(a, fn->id);
    if (borrow->reason) return borrow->reason;
    const MirRegions *r = solution->regions;
    const MirFacts *f = r->facts;
    if (f->effects.unknown || (caps->unresolved & MIR_CAP_ALLOC))
        return "incomplete allocation analysis";
    MirStorageKind *scopes = arenaAllocZero(m->arena, caps->scopeCount * sizeof *scopes);
    out->scopes = scopes;
    out->scopeCount = caps->scopeCount;
    for (size_t j = 0; j < caps->scopeCount; j++)
        if (caps->abiScopes[j])
            scopes[j] = j ? MIR_STORAGE_LOCAL : MIR_STORAGE_CALLER;

    if (caps->ownerHomes) scopes[0] = MIR_STORAGE_CALLER;
    const MirType *ret = mirType(m, fn->decl->returnType);
    bool returnsRef = ret && ret->kind == MT_REF;
    if (returnsRef && !ret->nullable) {
        for (size_t j = 0; j < f->exitCount; j++)
            if (!f->exits[j].result) return "unknown reference result";
    }
    for (size_t j = 0; j < f->siteCount; j++) {
        const MirSite *site = &f->sites[j];
        const MirRegion *region = &r->sites[j];
        bool alloc = site->producer == MIR_ALLOC, call = site->producer == MIR_CALL;
        /* A by-value record result may have a proxy for field flow but
         * needs no allocation placement unless it exports fresh storage. */
        if (!alloc && (!call || !solution->sites[j].fresh)) continue;
        if (alloc && a->values[site->uid].reached) {
            if (solution->sites[j].reuse && !solution->sites[j].inferred) return "unproven overwrite lifetime";
            MirArenaArg *arg = arenaAlloc(m->arena, sizeof *arg);
            *arg = mirArenaTarget(&solution->sites[j]);
            operands[site->uid] = (MirArenaOperands){1, arg};
        }
        if (region->viaParams && (!solution->sites[j].inferred || solution->sites[j].selected != 0))
            return "retention through parameter";
        if (region->viaResult && (returnsRef || alloc || mirIsView(ret) || mirBorrowedAggregate(m, fn->decl->returnType)) &&
            solution->sites[j].selected != 0)
            return "local allocation escapes";
        if (region->useScope != SIZE_MAX &&
            !mirOutlives(fn, solution->sites[j].selected, region->useScope))
            return "use outside allocation scope";
        /* A discarded call result can still publish storage through a
         * parameter. Never substitute the block default for missing proof. */
        if (a->values[site->uid].reached && !solution->sites[j].inferred)
            return "unproven allocation lifetime";
    }
    /* Resolve each reached operand once. Emission follows the same
     * proven control edges as the provenance analysis. */
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            /* A loop can revisit the same lexical scope with a different
             * arena. Check the lifetime of the destination, not just reads. */
            const MirProvenance *v = mirProvenance(a, i->uid);
            if (!v) continue; /* unreachable after a proven non-returning call */
            if (v->bindingScope != SIZE_MAX) {
                MirSet sources = mirBindingSources(a, f, i);
                for (; sources; sources = sources->rest) {
                    size_t id = sources->id;
                    MirCode op = f->sites[id].producer;
                    /* A borrowed result already includes its backing sites.
                     * Only a real allocation needs an Arena selection. */
                    if ((op == MIR_ALLOC || (op == MIR_CALL && solution->sites[id].fresh)) &&
                        !mirOutlives(fn, solution->sites[id].selected, v->bindingScope))
                        return "reference stored outside allocation scope";
                }
            }
            if (i->opcode == MIR_CALL) {
                if (mirProviderCall(i) || mirCallSite(m, i)->output || mirForeign(m, i) || mirMemoryOp(m, i)) continue;
                const MirCallRegions *map = mirCallRegions(a, i->callId);
                if (!map) return "unknown callee";
                const MirAbiLayout *layout = mirAbiLayout(a, mirCallSite(m, i)->declId);
                if (!layout || layout->blocked) return "unsupported call ABI";
                if (layout->abi == MIR_ABI_C && !layout->firstParam) continue;
                if (layout->abi != MIR_ABI_NATIVE) return "unsupported call ABI";
                if (!layout->firstParam) continue;
                size_t count = layout->firstParam - mirCount(layout->reuse);
                if (!count) return "missing overwrite Arena";
                MirArenaArg *args = arenaAlloc(m->arena, count * sizeof *args);
                size_t n = 0;
                if (layout->home != SIZE_MAX) args[n++] = (MirArenaArg){map->home, 0};
                for (MirSet s = layout->ownerHomes; s; s = s->rest)
                    args[n++] = mirCallTarget(solution, map, s->id);
                operands[i->uid] = (MirArenaOperands){n, args};
            } else if (i->opcode != MIR_ALLOC) continue;
            MirArenaOperands row = operands[i->uid];
            if (!row.count) return "missing allocation target";
            for (size_t t = 0; t < row.count; t++) {
                MirArenaArg arg = row.args[t];
                if (arg.ownerSlot) {
                    if (!mirHas(caps->ownerHomes, arg.ownerSlot - 1)) return "missing owner Arena";
                } else if (arg.scope >= caps->scopeCount || !caps->abiScopes[arg.scope])
                    return "missing allocation target";
            }
            targets[i->uid] = row.args[0].scope;
        }
    }
    for (size_t j = 0; j < f->siteCount; j++) {
        const MirRequirement *q = &solution->sites[j];
        if (!q->holders || mirHas(f->program, j) || !q->fresh || (!q->roots && !q->storedFresh)) continue;
        if (solution->gaps || (q->roots && q->selected != MIR_CALLER_REGION) ||
            !mirOutlives(fn, q->selected, q->lexical == SIZE_MAX ? f->sites[j].originScope : q->lexical))
            return "retention through parameter";
    }
    return NULL;
}

/** @brief Solve function placement and share the instruction-indexed target and arena operand
 * tables across bodies. */
MirStorage *mirInferStorage(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    MirStorage *out = arenaAllocZero(m->arena, m->bodies.len * sizeof *out);
    MirArenaOperands *operands = arenaAllocZero(m->arena, (m->instructionCount + 1) * sizeof *operands);
    size_t *targets = arenaAlloc(m->arena, (m->instructionCount + 1) * sizeof *targets);
    for (size_t j = 0; j < m->instructionCount; j++) targets[j] = SIZE_MAX;
    for (size_t j = 0; j < m->bodies.len; j++) {
        out[j].operands = operands;
        out[j].targets = targets;
        out[j].blocked = planFunction(a, vecAt(&m->bodies, j), &out[j], targets, operands);
    }
    return out;
}
