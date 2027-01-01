#include "analysis_internal.h"

/** @brief Record the static accesses before a terminal edge and its actual call dependencies. */
static void collect(MirAnalyses *a, MirBody *fn, MirGlobalEffects *e, unsigned char *access, Vec *callers) {
    MirModule *m = a->moduleIR;
    const MirControl *control = mirControl(a, fn->id);
    e->threadUnsafe = fn->decl->threadUnsafe;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        const MirBlockControl *c = &control->blocks[j];
        if (!c->reached) continue;
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < bb->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            if (i->place.kind == MP_GLOBAL) {
                MirGlobalId id = i->place.globalId;
                const MirGlobal *g = vecAt(&m->globals, id);
                access[id] |= i->opcode == MIR_STORE ? MIR_GLOBAL_WRITE : MIR_GLOBAL_READ;
                if (i->opcode == MIR_ADDR && mirType(m, i->typeId)->writable)
                    access[id] |= MIR_GLOBAL_WRITE;
                e->mutableAccess |= g->writable;
            } else if (i->opcode == MIR_CALL && !mirCallSite(m, i)->output) {
                MirBodyId target = mirCallee(m, i);
                if (target < m->bodies.len) *(MirBodyId *)vecPush(&callers[target]) = fn->id;
                else {
                    const MirBoundary *c = mirForeign(m, i);
                    if (c) e->threadUnsafe |= !c->specified || c->thread;
                    else if (!mirProviderCall(i) && !mirMemoryOp(m, i)) e->unknown = true;
                }
            } else if (i->opcode == MIR_GAP) e->unknown = true;
            if (i == c->stop) break;
        }
    }
}

/** @brief Propagate may effects to callers, including recursive components.
 * A slot ordinal is independent of the per-function reference site budget. */
MirGlobalEffects *mirInferGlobals(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    Arena *mem = m->arena;
    size_t count = m->bodies.len, width = m->globals.len;
    MirGlobalEffects *all = arenaAllocZero(mem, count * sizeof *all);
    unsigned char *rows = arenaAllocZero(mem, count * (width ? width : 1));
    Vec *callers = arenaAlloc(mem, count * sizeof *callers);
    bool *queued = arenaAlloc(mem, count * sizeof *queued);
    MirBodyId *work = arenaAlloc(mem, count * sizeof *work);
    for (size_t j = 0; j < count; j++) {
        vecInit(&callers[j], mem, sizeof(MirBodyId));
        work[j] = j;
        queued[j] = true;
    }
    for (size_t j = 0; j < count; j++) {
        all[j].access = rows + width * j;
        /* Closed summaries are already fixed points. Dirty callers still
         * register their incoming edges, so cached callees seed fresh rows. */
        if (a->reuse && mirReplayEffects(a, j, &all[j], rows + width * j)) continue;
        MirBody *fn = vecAt(&m->bodies, j);
        if (fn->closedScalar && !m->revision && !fn->decl->threadUnsafe) continue;
        collect(a, fn, &all[j], rows + width * j, callers);
    }
    size_t n = count;
    while (n) {
        MirBodyId id = work[--n];
        queued[id] = false;
        for (size_t k = 0; k < callers[id].len; k++) {
            MirBodyId caller = *(MirBodyId *)vecAt(&callers[id], k);
            MirGlobalEffects *dst = &all[caller];
            bool changed = (!dst->unknown && all[id].unknown) ||
                           (!dst->threadUnsafe && all[id].threadUnsafe) ||
                           (!dst->mutableAccess && all[id].mutableAccess);
            dst->unknown |= all[id].unknown;
            dst->threadUnsafe |= all[id].threadUnsafe;
            dst->mutableAccess |= all[id].mutableAccess;
            unsigned char *row = rows + width * caller;
            for (size_t j = 0; j < width; j++) {
                unsigned char bits = all[id].access[j];
                if (bits & ~row[j]) changed = true;
                row[j] |= bits;
            }
            if (!changed || queued[caller]) continue;
            queued[caller] = true;
            work[n++] = caller;
        }
    }
    if (a->reuse) mirRecordEffects(a, all);
    return all;
}
