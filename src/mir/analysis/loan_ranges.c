/* Disjointness for ordinary local storage. These are proof terms in the
 * compiler only. No expressions are replayed and no pointers are compared
 * in the generated program. */
#include "analysis_internal.h"
#include <string.h>

typedef struct {
    const MirInst *source;
    MirRegionId scope;
    bool changed;
} Slot;

struct MirLoanRanges {
    MirModule *m;
    MirBody *fn;
    Slot *slots;
};

/** @brief Index stable bindings once, on the first potential conflict.
 *
 * MIR local ids already distinguish shadowing. An address use, replacement,
 * multiple reaching definitions or uninitialized reservation kills the proof.
 */
MirLoanRanges *mirLoanRanges(MirModule *m, MirBody *fn) {
    MirLoanRanges *r = arenaAllocZero(m->arena, sizeof *r);
    r->m = m;
    r->fn = fn;
    r->slots = arenaAllocZero(m->arena, (fn->localCount + 1) * sizeof *r->slots);
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind != MP_LOCAL || i->opcode == MIR_LOAD || !i->localId) continue;
            Slot *slot = &r->slots[i->localId];
            if (i->opcode != MIR_STORE || !i->declaration || slot->source || !i->value) {
                slot->changed = true;
                continue;
            }
            slot->source = i->value;
            slot->scope = b->scope;
        }
    }
    return r;
}

/** @brief A symbolic endpoint is one immutable value plus an offset.
 * The offset is in elements. Zero denotes an absolute constant when known. */
typedef struct {
    uint32_t symbol;
    int64_t offset;
    bool known;
} Bound;

typedef struct {
    const MirInst *base;
    Bound lo, hi;
    Bound outerLo, outerHi;
} Range;

/** @brief Follow a unique initializer to its source. Fresh executions of
 * an allocation still have the same coordinate system, starting at zero. */
static const Slot *stable(const MirLoanRanges *r, const MirInst *i) {
    if (i->opcode != MIR_LOAD || i->place.kind != MP_LOCAL || !i->localId) return NULL;
    const Slot *slot = &r->slots[i->localId];
    if (slot->changed || (!slot->source && i->localId > r->fn->params.len)) return NULL;
    return slot;
}

/** @brief Look through exact copies, but never equate separate calls, casts,
 * arithmetic expressions or reads through memory merely because they look alike. */
static Bound endpoint(const MirLoanRanges *r, MirRegionId group, const MirInst *i) {
    Bound bound = {0};
    for (size_t n = 0; n <= r->fn->localCount; ++n) {
        int64_t value;
        if (mirFixedInteger(r->m, i, &value))
            return (Bound){.offset=value, .known=value >= 0};
        if (r->fn->decl->unchecked || !mirIntegerOperand(mirType(r->m, i->typeId))) break;
        const Slot *slot = stable(r, i);
        /* Two evaluations of a loop-local initializer may differ while
         * the same group is open. Only a group-stable cut is symbolic. */
        if (!slot || !mirOutlives(r->fn, slot->scope, group)) break;
        bound = (Bound){.symbol=i->localId, .known=true};
        if (!slot->source || slot->source->typeId != i->typeId) break;
        i = slot->source;
    }
    return bound;
}

/** @brief Do not infer a machine addition is exact. This sums only offsets
 * along a path of successfully checked views, using mathematical endpoints. */
static Bound plus(Bound a, Bound b) {
    if (!a.known || !b.known || (a.symbol && b.symbol) || a.offset > INT64_MAX - b.offset)
        return (Bound){0};
    return (Bound){a.symbol ? a.symbol : b.symbol, a.offset + b.offset, true};
}

/** @brief Compare only coordinates that share a symbolic origin. */
static bool atMost(Bound x, Bound y) {
    return x.known && y.known && x.symbol == y.symbol && x.offset <= y.offset;
}

/** @brief A checked inner access also belongs to the outer view. For
 * a[..k][0], both 1 and k are valid upper bounds on the accessed range. */
static bool before(Range x, Range y) {
    return atMost(x.hi, y.lo) || atMost(x.outerHi, y.lo) ||
           atMost(x.hi, y.outerLo) || atMost(x.outerHi, y.outerLo);
}

/** @brief Walk outward from an element or slice to the original storage.
 *
 * If a nested offset cannot be expressed, its checked parent is still a
 * safe enclosure. No such containment is assumed for unchecked indexing.
 * Singleton views of arbitrary references do not give an array origin.
 */
static Range interval(const MirLoanRanges *r, MirRegionId group, const MirInst *i) {
    Range x = {0};
    bool projected = false;
    if (i->place.kind == MP_INDEX) {
        x.lo = endpoint(r, group, i->place.subscript);
        x.hi = plus(x.lo, (Bound){.offset=1, .known=true});
        i = i->place.base;
        projected = true;
    }
    for (size_t n = 0; n <= r->m->instructionCount; ++n) {
        if (i->opcode == MIR_VIEW && !i->data.singleton) {
            Bound lo = endpoint(r, group, i->inputs.data[1]);
            Bound hi = i->inputs.len == 3 ? endpoint(r, group, i->inputs.data[2]) : (Bound){0};
            x.outerLo = lo;
            x.outerHi = hi;
            if (projected) {
                if (r->fn->decl->unchecked) return (Range){0};
                Bound lower = plus(lo, x.lo), upper = plus(lo, x.hi);
                if (lower.known) lo = lower;
                if (upper.known) hi = upper;
            }
            x.lo = lo;
            x.hi = hi;
            projected = true;
            i = i->inputs.data[0];
            continue;
        }
        const Slot *slot = stable(r, i);
        if (slot && slot->source) {
            const MirType *from = mirType(r->m, slot->source->typeId);
            const MirType *to = mirType(r->m, i->typeId);
            if (!mirIsView(from) || !mirIsView(to) || from->element != to->element) return (Range){0};
            i = slot->source;
            continue;
        }
        if (!projected) return (Range){0};
        if (slot || (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL && i->localId) ||
            (i->opcode == MIR_ALLOC && !i->data.reuse)) x.base = i;
        return x;
    }
    return (Range){0};
}

/** @brief Equal offsets are meaningful only relative to the same base.
 * Distinct parameters may alias at shifted offsets. */
static bool sameBase(const MirInst *a, const MirInst *b) {
    return a && b && a->opcode == b->opcode && a->typeId == b->typeId &&
           (a == b || (a->localId && a->localId == b->localId));
}

/** @brief Refine an apparent conflict only for independent inline storage. */
bool mirLoansSeparate(const MirLoanRanges *r, MirRegionId group, const MirInst *a, const MirInst *b) {
    if (b->place.kind == MP_DEREF && b->place.base->opcode == MIR_ADDR) b = b->place.base;
    if (a->place.kind == MP_FIELD && b->place.kind == MP_FIELD &&
        a->place.base->opcode == MIR_ADDR && a->place.base->place.kind == MP_LOCAL &&
        sameBase(a->place.base, b->place.base)) {
        const MirType *t = mirType(r->m, a->place.base->typeId);
        if (t && t->kind == MT_REF && mirRecord(r->m, t->element) && mirPublishable(r->m, t->element))
            return strcmp(a->place.key, b->place.key) != 0;
    }
    Range x = interval(r, group, a);
    if (!x.base) return false;
    const MirType *t = mirType(r->m, x.base->typeId);
    if (t && t->kind == MT_REF) t = mirType(r->m, t->element);
    if (!t || (t->kind != MT_ARRAY && !mirIsView(t)) || !mirPublishable(r->m, t->element)) return false;
    /* Reading a local descriptor's length cannot touch the loaned elements. */
    if (b->opcode == MIR_LOAD && b->place.kind == MP_FIELD && !strcmp(b->place.key, "len") &&
        b->place.base->opcode == MIR_LOAD && b->place.base->place.kind == MP_LOCAL &&
        mirIsView(mirType(r->m, b->place.base->typeId))) return true;
    Range y = interval(r, group, b);
    return sameBase(x.base, y.base) && (before(x, y) || before(y, x));
}
