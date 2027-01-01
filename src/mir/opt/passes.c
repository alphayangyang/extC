#include "passes.h"
#include "analysis_internal.h"
#include <string.h>

/** @brief Keep code generation and GC planning on the same verified MIR revision. */
const char *mirOptimize(MirAnalyses *a) {
    static const MirPass passes[] = {{"fold-integers", mirFoldIntegers}};
    return mirRunPasses(a, passes, sizeof passes / sizeof *passes);
}

/** @brief Verify the input once and invalidate analyses after each mutating pass. */
const char *mirRunPasses(MirAnalyses *a, const MirPass *passes, size_t count) {
    MirModule *m = a->moduleIR;
    /* Replay knows the pre/post states of this one deterministic pass.
     * Other pass pipelines must rebuild their own facts. */
    if (a->reuse && (count != 1 || passes[0].run != mirFoldIntegers)) a->reuse = NULL;
    if (!mirVerify(m)) return "input verification";
    for (size_t j = 0; j < count; j++) {
        MirPassResult result = passes[j].run(m, a);
        if (result == MIR_UNCHANGED) continue;
        mirChanged(m);
        if (result != MIR_CHANGED || !mirVerify(m)) return passes[j].name;
    }
    return NULL;
}

/** @brief Only fold exact signed operations. Leave overflow and checked casts
 * to the target. Operands remain available to all their other users. */
static bool fold(MirModule *m, MirInst *i) {
    if (i->opcode != MIR_BINARY) return false;
    MirInst *x = i->inputs.data[0];
    MirInst *y = i->inputs.data[1];
    if (x->opcode != MIR_INT || y->opcode != MIR_INT ||
        x->typeId != i->typeId || y->typeId != i->typeId) return false;
    const MirType *t = mirType(m, i->typeId);
    if (!t || t->kind != MT_BUILTIN || !t->name) return false;
    bool small = !strcmp(t->name, "i32");
    if (!small && strcmp(t->name, "i64")) return false;
    int64_t lhs = x->data.integer, rhs = y->data.integer, v;
    if (small && (lhs < INT32_MIN || lhs > INT32_MAX || rhs < INT32_MIN || rhs > INT32_MAX))
        return false;
    if (i->math == MM_ADD) {
        if (__builtin_add_overflow(lhs, rhs, &v)) return false;
    } else if (i->math == MM_SUB) {
        if (__builtin_sub_overflow(lhs, rhs, &v)) return false;
    } else if (i->math == MM_MUL) {
        if (__builtin_mul_overflow(lhs, rhs, &v)) return false;
    } else return false;
    if (small && (v < INT32_MIN || v > INT32_MAX)) return false;
    i->opcode = MIR_INT;
    i->math = MM_NONE;
    i->data.integer = v;
    i->name = NULL;
    i->inputs.len = 0;
    return true;
}

/** @brief Apply exact integer folds in operand order across all function bodies. */
MirPassResult mirFoldIntegers(MirModule *m, MirAnalyses *a) {
    bool changed = false;
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        if (a && a->reuse && mirReplayFold(a, fn)) {
            changed |= mirFoldReplayedChange(a, j);
            continue;
        }
        size_t ordinal = 0;
        for (size_t b = 0; b < fn->blocks.len; b++) {
            MirBlock *p = *(MirBlock **)vecAt(&fn->blocks, b);
            for (size_t k = 0; k < p->code.len; k++) {
                MirInst *i = *(MirInst **)vecAt(&p->code, k);
                if (!fold(m, i)) continue;
                changed = true;
                if (a && a->reuse) mirRecordFold(a, fn, ordinal + k, i->data.integer);
            }
            ordinal += p->code.len;
        }
    }
    return changed ? MIR_CHANGED : MIR_UNCHANGED;
}
