/* A value defined by an instruction is local to its block. The persistent
 * part of a continuation consists of bindings, active regions and cleanups. */
#include "analysis_internal.h"
#include <string.h>

/** @brief Locate an already resolved local, including a repeated join definition. */
static size_t ordinal(Vec *bindings, const char *name) {
    for (size_t k = 0; k < bindings->len; k++)
        if (!strcmp(((MirField *)vecAt(bindings, k))->name, name)) return k;
    return SIZE_MAX;
}

/** @brief Solve backwards over both outgoing edges. Address-taken locals
 * keep stable storage in the frame even when their last direct use preceded
 * a yield. Step inputs themselves are supplied afresh on every invocation. */
const MirSuspension *mirSuspension(MirAnalyses *a, MirBodyId id) {
    const MirControl *control = mirControl(a, id);
    if (!control) return NULL;
    MirModule *m = a->moduleIR;
    MirBody *fn = vecAt(&m->bodies, id);
    if (!fn->decl->resumes) return NULL;
    Arena *mem = m->arena;
    if (!a->suspension) a->suspension = arenaAllocZero(mem, m->bodies.len * sizeof *a->suspension);
    if (a->suspension[id]) return a->suspension[id];
    MirSuspension *result = a->suspension[id] = arenaAllocZero(mem, sizeof *result);
    Vec bindings;
    vecInit(&bindings, mem, sizeof(MirField));
    for (size_t k = 0; k < fn->params.len; k++) {
        const MirParam *p = vecAt(&fn->params, k);
        *(MirField *)vecPush(&bindings) = (MirField){p->binding, p->typeId};
    }
    size_t count = fn->blocks.len;
    for (size_t k = 0; k < count; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        for (size_t j = 0; j < b->code.len; j++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, j);
            if (!i->declaration || ordinal(&bindings, i->place.key) != SIZE_MAX) continue;
            *(MirField *)vecPush(&bindings) = (MirField){i->place.key, i->typeId};
        }
    }
    result->bindings = (const MirField *)bindings.data;
    result->count = bindings.len;
    MirSetPool *pool = mirSetPool(mem);
    MirSet *def = arenaAllocZero(mem, count * sizeof *def);
    MirSet *in = arenaAllocZero(mem, count * sizeof *in);
    MirSet *out = arenaAllocZero(mem, count * sizeof *out);
    for (size_t k = 0; k < count; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        const MirBlockControl *edge = &control->blocks[k];
        if (!edge->reached) continue;
        for (size_t j = 0; j < b->code.len; j++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, j);
            if (i == edge->stop) break;
            const char *name = i->place.kind == MP_LOCAL ? i->place.key :
                               i->opcode == MIR_ACTIVE || i->opcode == MIR_END ? i->name : NULL;
            if (!name) continue;
            size_t n = ordinal(&bindings, name);
            if (n == SIZE_MAX || n < fn->params.len) continue;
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
            out[k] = mirUnion(b->yes ? in[b->yes->id] : NULL, b->no ? in[b->no->id] : NULL);
            changed |= mirInclude(&in[k], mirWithout(out[k], def[k]));
        }
    } while (changed);
    for (size_t k = 0; k < count; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        if (b->term == MIR_SUSPEND && control->blocks[k].reached && !control->blocks[k].stop)
            mirInclude(&result->saved, mirUnion(out[k], result->addressed));
    }
    result->across = out;
    return result;
}
