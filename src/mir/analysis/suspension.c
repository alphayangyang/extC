/* A value defined by an instruction is local to its block. The persistent
 * part of a continuation consists of bindings, active regions and cleanups. */
#include "analysis_internal.h"

/** @brief Solve backwards over both outgoing edges. Address-taken locals
 * keep stable storage in the frame even when their last direct use preceded
 * a yield. Step inputs themselves are supplied afresh on every invocation. */
const MirSuspension *mirSuspension(MirAnalyses *a, MirBodyId id) {
    const MirControl *control = mirControl(a, id);
    if (!control) return NULL;
    MirModule *m = a->moduleIR;
    MirBody *fn = vecAt(&m->bodies, id);
    if (!fn->decl->resumes) return NULL;
    if (fn->localCount < fn->params.len) return NULL; /* unverified layout */
    Arena *mem = m->arena;
    if (!a->suspension) a->suspension = arenaAllocZero(mem, m->bodies.len * sizeof *a->suspension);
    if (a->suspension[id]) return a->suspension[id];
    MirSuspension *result = a->suspension[id] = arenaAllocZero(mem, sizeof *result);
    /* Use the same verified ordinals as GC and emission, including locals
     * introduced by multiple mutually exclusive join definitions. */
    MirField *bindings = arenaAllocZero(mem, fn->localCount * sizeof *bindings);
    for (size_t k = 0; k < fn->params.len; k++) {
        const MirParam *p = vecAt(&fn->params, k);
        bindings[k] = (MirField){p->binding, p->typeId};
    }
    size_t count = fn->blocks.len;
    result->bindings = bindings;
    result->count = fn->localCount;
    MirSetPool *pool = mirSetPool(mem);
    MirSet *def = arenaAllocZero(mem, count * sizeof *def);
    MirSet *in = arenaAllocZero(mem, count * sizeof *in);
    for (size_t k = 0; k < count; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        const MirBlockControl *edge = &control->blocks[k];
        if (mirResumableReturn(b) && edge->reached && !edge->stop) ++result->pointCount;
        bool reached = edge->reached;
        for (size_t j = 0; j < b->code.len; j++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, j);
            if (i == edge->stop) reached = false;
            if (!i->localId || i->localId <= fn->params.len) continue;
            size_t n = i->localId - 1;
            if (i->declaration) bindings[n] = (MirField){i->place.key, i->typeId};
            if (!reached) continue;
            MirSet local = mirOne(pool, n);
            if (i->opcode == MIR_STORE || i->opcode == MIR_RESERVE || i->opcode == MIR_END) mirInclude(&def[k], local);
            else if (!mirHas(def[k], n)) mirInclude(&in[k], local);
            if (i->opcode == MIR_ADDR) mirInclude(&result->addressed, local);
        }
    }
    bool changed;
    do {
        changed = false;
        for (size_t n = count; n; n--) {
            size_t k = n-1;
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            if (!control->blocks[k].reached || control->blocks[k].stop) continue;
            MirSet out = mirUnion(b->yes ? in[b->yes->id] : NULL, b->no ? in[b->no->id] : NULL);
            changed |= mirInclude(&in[k], mirWithout(out, def[k]));
        }
    } while (changed);
    MirContinuation *points = arenaAlloc(mem, result->pointCount * sizeof *points);
    size_t point = 0;
    for (size_t k = 0; k < count; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        if (!mirResumableReturn(b) || !control->blocks[k].reached || control->blocks[k].stop) continue;
        MirSet resume = in[b->yes->id], close = in[b->no->id];
        MirSet live = mirUnion(resume, close);
        points[point++] = (MirContinuation){b, b->yes, b->no, resume, close, live};
        mirInclude(&result->saved, live);
    }
    if (point) mirInclude(&result->saved, result->addressed);
    result->points = points;
    return result;
}

/** @brief Closing has no caller-supplied owner. Check every possible
 * cleanup, including paths reachable only on early abandonment. */
bool mirLocalClose(MirModule *m, MirBody *fn, const MirStorage *storage) {
    if (storage->blocked) return false;
    const bool *close = mirClosePaths(m, fn);
    if (!close) return false;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        if (!close[j]) continue;
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            MirArenaOperands row = storage->operands[i->uid];
            for (size_t n = 0; n < row.count; ++n)
                if (row.args[n].ownerSlot) return false;
        }
    }
    return true;
}
