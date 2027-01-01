#include "analysis_internal.h"
#include <string.h>

/* Inclusive mathematical bounds. lo > hi means the type cannot be modeled
 * in int64_t (notably u64), never an unreachable value. */
typedef struct { int64_t lo, hi; } Interval;
typedef struct { const char *key; Interval domain; bool exposed, view; } Binding;

enum { EXCLUDE_ZERO = 1, EXCLUDE_MINUS_ONE = 2 };
/* A slot holds an integer or the signed length of a by-value descriptor.
 * Bit k in equal means this slot has the same value as slot k. In less
 * it means a strict upper bound. Intersect witnesses at every merge.
 * No length or ordering fact establishes freshness of the backing data. */
typedef struct {
    Interval span;
    uint64_t equal, less;
    unsigned char excluded; /* interior values that an interval alone cannot exclude */
} Fact;

enum { MAX_BINDINGS = 64, MAX_BLOCKS = 512, MAX_CELLS = 16384, MAX_SWEEPS = 24 };

_Static_assert(MAX_BINDINGS <= 64, "one bit per tracked slot");
_Static_assert(MAX_BLOCKS <= UINT16_MAX, "block ids and postorder ranks fit uint16_t");

typedef struct {
    MirModule *m;
    bool trackLengths, checked;
    Binding local[MAX_BINDINGS];
    size_t count;
    unsigned char *slot; /* uid -> one-based binding, zero for untracked */
    size_t written[MAX_BINDINGS];
    Interval *value;     /* scratch indexed by block-local instruction id */
} Ranges;

/** @brief Test whether both mathematical endpoints fit the interval representation. */
static bool known(Interval r) { return r.lo <= r.hi; }

/** @brief Return the integer or view-length domain, using inverted bounds for unmodeled types. */
static Interval domain(const MirType *t) {
    /* Keep even negative lengths possible for opaque descriptors. Only a
     * successful constructor or an explicit branch narrows this domain. */
    if (mirIsView(t)) return (Interval){INT64_MIN, INT64_MAX};
    int w = mirIntegerWidth(t);
    if (!w || (w == 64 && t->name[0] == 'u')) return (Interval){1, 0};
    if (w == 64) return (Interval){INT64_MIN, INT64_MAX};
    if (t->name[0] == 'u') return (Interval){0, (INT64_C(1) << w) - 1};
    int64_t half = INT64_C(1) << (w - 1);
    return (Interval){-half, half - 1};
}

/** @brief Require a known interval contained entirely in the destination bounds. */
static bool fits(Interval x, Interval t) {
    return known(x) && t.lo <= x.lo && x.hi <= t.hi;
}

/** @brief Admit known nonnegative subranges when the full unsigned domain exceeds int64_t.
 *
 * For integer results only, the unmodeled domain is u64. We can still
 * keep a proved nonnegative subset, for example x & u64(255). */
static bool fitsInteger(Interval x, Interval t) {
    return known(t) ? fits(x, t) : known(x) && x.lo >= 0;
}

/** @brief Read only immutable typed integers whose value is fixed in this revision.
 * Program state can be reassigned. Build-time slots may still contain
 * placeholders before materialization. Neither can supply an initializer proof. */
bool mirFixedInteger(MirModule *m, const MirInst *i, int64_t *value) {
    if (i->opcode != MIR_INT && !(i->opcode == MIR_LOAD && i->place.kind == MP_GLOBAL)) return false;
    const MirType *t = mirType(m, i->typeId);
    int width = mirIntegerWidth(t);
    if (!width) return false;
    if (i->opcode == MIR_INT) {
        int64_t n = i->data.integer;
        if (!fitsInteger((Interval){n, n}, domain(t))) return false;
        *value = n;
        return true;
    }
    const MirGlobal *g = vecAt(&m->globals, i->place.globalId);
    if (g->writable || g->cleanup || g->runnerSource || g->buildSlot || g->typeId != i->typeId) return false;
    if (g->initial.kind != MC_BITS && g->initial.kind != MC_ZERO) return false;
    /* mcStaticData casts the raw bits to the declared width. Decode negative
     * words without overflowing on INT64_MIN or narrowing an unsigned u64. */
    uint64_t mask = UINT64_MAX >> (64 - width);
    uint64_t bits = g->initial.kind == MC_ZERO ? 0 : g->initial.bits & mask;
    if (t->name[0] == 'i' && (bits >> (width - 1))) *value = -1 - (int64_t)(mask - bits);
    else if (bits <= INT64_MAX) *value = (int64_t)bits;
    else return false;
    return true;
}

/** @brief Track a unique integer or by-value view binding within the per-function budget. */
static void bindSlot(Ranges *r, const char *name, MirTypeId type) {
    Interval t = domain(mirType(r->m, type));
    bool view = mirIsView(mirType(r->m, type));
    if ((!known(t) && !view && !mirIntegerOperand(mirType(r->m, type))) ||
        r->count == MAX_BINDINGS) return;
    for (size_t j = 0; j < r->count; ++j)
        if (!strcmp(name, r->local[j].key)) return; /* continuation */
    r->local[r->count++] = (Binding){name, t, false, view};
}

/** @brief Retrieve one operand of a verified instruction by position. */
static MirInst *arg(MirInst *i, size_t k) { return i->inputs.data[k]; }

/** @brief Identify an exact signed length read of a by-value descriptor. */
static bool readsLength(Ranges *r, MirInst *i) {
    if (i->opcode != MIR_LOAD || i->place.kind != MP_FIELD || strcmp(i->place.key, "len")) return false;
    const MirType *t = mirType(r->m, i->typeId);
    return mirIsView(mirType(r->m, i->place.base->typeId)) && mirIntegerOperand(t) && !strcmp(t->name, "i64");
}

/** @brief Find a still-current local value or descriptor length, rejecting address-exposed slots.
 *
 * A slot denotes an integer or just the length of a by-value descriptor.
 * Witnesses name current slots. Never reuse a snapshot after a rebind. */
static int snapshot(Ranges *r, MirInst *v) {
    if (r->trackLengths && readsLength(r, v)) v = v->place.base;
    if (v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL) return -1;
    int s = (int)r->slot[v->uid] - 1;
    if (s < 0 || r->local[s].exposed || r->written[s] > v->id) return -1;
    return s;
}

/** @brief Bound integer arithmetic conservatively and record only proven arithmetic guards.
 *
 * Model the emitted integer operators, including truncation after every
 * expression. A possible wrap loses the mathematical result immediately. */
static Interval binary(Ranges *r, MirInst *i, Interval t, Fact *state, MirCheckProof *safe) {
    MirInst *lhs = arg(i, 0), *rhs = arg(i, 1);
    Interval x = r->value[lhs->id], y = r->value[rhs->id], z;
    const MirType *left = mirType(r->m, lhs->typeId);
    int width = mirIntegerWidth(left);
    if (!width) return t;
    const char *op = i->name;
    if (!strcmp(op, "<<") || !strcmp(op, ">>")) {
        if (safe && known(y) && y.lo >= 0 && y.hi < width) safe[i->uid] |= MIR_PROVEN_SHIFT;
        return t;
    }
    if (!strcmp(op, "/") || !strcmp(op, "%")) {
        if (safe) {
            int slot = snapshot(r, rhs);
            unsigned excluded = slot >= 0 ? state[slot].excluded : 0;
            if ((excluded & EXCLUDE_ZERO) || (known(y) && (y.lo > 0 || y.hi < 0)))
                safe[i->uid] |= MIR_PROVEN_NONZERO;
            if (left->name[0] == 'u' || width < 64 || (known(x) && x.lo > INT64_MIN) ||
                (excluded & EXCLUDE_MINUS_ONE) || (known(y) && (y.hi < -1 || y.lo > -1)))
                safe[i->uid] |= MIR_PROVEN_DIV_FITS;
        }
        if (!known(x) || !known(y) || x.lo < 0 || y.lo <= 0) return t;
        z = *op == '%' ? (Interval){0, y.hi - 1} : (Interval){x.lo / y.hi, x.hi / y.lo};
    } else if (!known(y)) {
        return t;
    } else if (!strcmp(op, "&") && y.lo >= 0) {
        z = (Interval){0, y.hi};
    } else if (!known(x)) {
        return t;
    } else if (!strcmp(op, "+")) {
        if (__builtin_add_overflow(x.lo, y.lo, &z.lo) || __builtin_add_overflow(x.hi, y.hi, &z.hi)) return t;
    } else if (!strcmp(op, "-")) {
        if (__builtin_sub_overflow(x.lo, y.hi, &z.lo) || __builtin_sub_overflow(x.hi, y.lo, &z.hi)) return t;
    } else if (!strcmp(op, "*") && x.lo >= 0 && y.lo >= 0) {
        if (__builtin_mul_overflow(x.hi, y.hi, &z.hi)) return t;
        z.lo = x.lo * y.lo;
    } else return t;
    return fitsInteger(z, t) ? z : t;
}

/** @brief Answer a block-local bound without a persistent interval table.
 * Unknown terms contribute their full type domain. In particular the
 * numerator of a remainder need not be nonnegative: with a strictly
 * positive divisor the absolute remainder is less than the divisor. */
bool mirIntegerUpper(MirModule *m, MirBlock *b, const MirInst *value, int64_t *upper) {
    if (value->id >= MAX_BINDINGS || value->id >= b->code.len ||
        *(MirInst **)vecAt(&b->code, value->id) != value) return false;
    Interval span[MAX_BINDINGS];
    Ranges r = {.m = m, .value = span};
    for (size_t k = 0; k <= value->id; ++k) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        const MirType *t = mirType(m, i->typeId);
        span[k] = (Interval){1, 0};
        if (!mirIntegerWidth(t) || t->nominal || t->name[0] != 'i') continue;
        span[k] = domain(t);
        int64_t n;
        if (mirFixedInteger(m, i, &n)) span[k] = (Interval){n, n};
        else if (i->opcode == MIR_BINARY) {
            Interval x = span[arg(i, 0)->id], y = span[arg(i, 1)->id];
            if (!known(x) || !known(y)) continue;
            if (!strcmp(i->name, "%") && y.lo > 0 && x.lo < 0) {
                Interval z = {1 - y.hi, y.hi - 1};
                if (fits(z, span[k])) span[k] = z;
            } else span[k] = binary(&r, i, span[k], NULL, NULL);
        }
    }
    if (!known(span[value->id]) || span[value->id].hi == INT64_MAX) return false;
    *upper = span[value->id].hi;
    return true;
}

/** @brief Invalidate old slot relations and retain facts supported by the new definition.
 *
 * Record exact copies, including the checked count of a successful
 * allocation. There is no identity fact about the contents or epochs. */
static void assign(Ranges *r, Fact *state, int s, MirInst *i) {
    Binding *slot = &r->local[s];
    uint64_t bit = UINT64_C(1) << s;
    Fact next = {.span = slot->domain};
    int src = -1;
    if (i->opcode == MIR_STORE) {
        MirInst *v = i->value;
        if (slot->view) {
            if (mirIsView(mirType(r->m, v->typeId))) {
                next.span = r->value[v->id];
                src = snapshot(r, v->opcode == MIR_ALLOC ? arg(v, 0) : v);
            }
        } else if (fitsInteger(r->value[v->id], next.span)) {
            next.span = r->value[v->id];
            src = snapshot(r, v);
        }
    }
    if (src >= 0) next.excluded = state[src].excluded;
    r->written[s] = i->id;
    /* Scalar-only bodies need no relation matrix updates on local writes. */
    if (!r->trackLengths) {
        state[s] = next;
        return;
    }
    if (src >= 0) {
        next.equal = state[src].equal;
        next.less = state[src].less;
    }
    next.equal |= bit;
    for (size_t j = 0; j < r->count; ++j) {
        state[j].equal &= ~bit;
        state[j].less &= ~bit;
        if (next.equal & (UINT64_C(1) << j)) state[j].equal |= bit;
    }
    next.less &= ~bit;
    state[s] = next;
}

/** @brief Include current copies of the descriptor length, such as a tested local count. */
static Interval viewSpan(Ranges *r, Fact *state, int slot) {
    Interval n = state[slot].span;
    uint64_t aliases = state[slot].equal & ~(UINT64_C(1) << slot);
    for (size_t j = 0; aliases && j < r->count; ++j, aliases >>= 1) {
        if (!(aliases & 1) || !known(state[j].span)) continue;
        if (state[j].span.lo > n.lo) n.lo = state[j].span.lo;
        if (state[j].span.hi < n.hi) n.hi = state[j].span.hi;
    }
    return known(n) ? n : r->local[slot].domain;
}

/** @brief Require a nonnegative subscript below a fixed length or a proven view bound. */
static bool checkedIndex(Ranges *r, MirPlace *p, Fact *state) {
    Interval index = r->value[p->subscript->id];
    if (!known(index) || index.lo < 0 || !mirIntegerOperand(mirType(r->m, p->subscript->typeId))) return false;
    const MirType *base = mirType(r->m, p->base->typeId);
    if (mirIsView(base)) {
        Interval length = r->value[p->base->id];
        if (known(length) && index.hi < length.lo) return true;
        int n = snapshot(r, p->base), j = snapshot(r, p->subscript);
        return n >= 0 && j >= 0 && (state[j].less & state[n].equal);
    }
    if (base && base->kind == MT_REF) base = mirType(r->m, base->element);
    return base && base->kind == MT_ARRAY && index.hi < base->length;
}

/** @brief Compute the resulting length separately from proof that slicing cannot fail.
 * With an explicit end, both endpoints can be known even when the base is
 * opaque. Its upper-bound guard must run before the length can be used. */
static Interval sliceLength(Ranges *r, MirInst *i, Interval unknown, MirCheckProof *safe) {
    MirInst *source = arg(i, 0);
    const MirType *base = mirType(r->m, source->typeId);
    Interval n = r->value[source->id];
    if (base->kind == MT_REF) {
        int64_t length = i->data.singleton ? 1 : mirType(r->m, base->element)->length;
        n = (Interval){length, length};
    }
    bool explicitEnd = i->inputs.len == 3;
    if (!mirIntegerOperand(mirType(r->m, arg(i, 1)->typeId)) ||
        (explicitEnd && !mirIntegerOperand(mirType(r->m, arg(i, 2)->typeId)))) return unknown;
    Interval lo = r->value[arg(i, 1)->id], hi = explicitEnd ? r->value[arg(i, 2)->id] : n;
    if (!known(lo) || !known(hi) || lo.lo < 0 || lo.hi > hi.lo) return unknown;
    if (safe && (!explicitEnd || (known(n) && hi.hi <= n.lo))) safe[i->uid] |= MIR_PROVEN_BOUNDS;
    return (Interval){hi.lo - lo.hi, hi.hi - lo.lo};
}

/** @brief The successful construction of v[..k] also proves v[k..].
 *
 * Only reuse the bounds, never the descriptor's freshness. Both reads
 * must still refer to the same unexposed slots in this block. Requiring
 * a literal zero and a signed cut avoids mixed-width unsigned comparisons.
 */
static bool followsCut(Ranges *r, MirInst *prefix, MirInst *suffix) {
    if (!prefix || prefix->inputs.len != 3 || !r->checked) return false;
    MirInst *base = arg(suffix, 0), *cut = arg(suffix, 1);
    int v = snapshot(r, base), k = snapshot(r, cut);
    if (v < 0 || k < 0 || snapshot(r, arg(prefix, 0)) != v ||
        snapshot(r, arg(prefix, 2)) != k || !mirIsView(mirType(r->m, base->typeId))) return false;
    int64_t zero;
    const MirType *t = mirType(r->m, cut->typeId);
    const MirType *start = mirType(r->m, arg(prefix, 1)->typeId);
    if (!mirIntegerOperand(t) || t->name[0] != 'i' ||
        !mirIntegerOperand(start) || start->name[0] != 'i' ||
        !mirFixedInteger(r->m, arg(prefix, 1), &zero) || zero != 0) return false;
    if (suffix->inputs.len == 2) return true;
    MirInst *end = arg(suffix, 2);
    if (readsLength(r, end) && snapshot(r, end) == v) return true;
    Interval n = r->value[base->id], hi = r->value[end->id];
    return n.lo == n.hi && hi.lo == hi.hi && hi.lo == n.lo && mirIntegerOperand(mirType(r->m, end->typeId));
}

/** @brief Simulate a block in instruction order and optionally record proven guards. */
static void transfer(Ranges *r, MirBlock *b, Fact *state, MirCheckProof *safe) {
    memset(r->written, 0, r->count * sizeof *r->written);
    MirInst *lastView = NULL;
    for (size_t j = 0; j < b->code.len; ++j) {
        MirInst *i = *(MirInst **)vecAt(&b->code, j);
        if (safe && i->place.kind == MP_INDEX && checkedIndex(r, &i->place, state))
            safe[i->uid] |= MIR_PROVEN_BOUNDS;
        const MirType *type = mirType(r->m, i->typeId);
        Interval t = domain(type);
        int slot = (int)r->slot[i->uid] - 1;
        if (slot >= 0 && !r->local[slot].exposed) {
            if (i->opcode == MIR_STORE || i->opcode == MIR_RESERVE) assign(r, state, slot, i);
            else if (i->opcode == MIR_LOAD && r->local[slot].view && mirIsView(type))
                t = viewSpan(r, state, slot);
            else if (i->opcode == MIR_LOAD && !r->local[slot].view &&
                     fitsInteger(state[slot].span, t)) t = state[slot].span;
        }
        if (i->opcode == MIR_VIEW) {
            t = sliceLength(r, i, t, safe);
            if (safe && followsCut(r, lastView, i)) safe[i->uid] |= MIR_PROVEN_BOUNDS;
            lastView = i;
        } else if (i->opcode == MIR_ALLOC && mirIsView(type)) {
            Interval count = r->value[arg(i, 0)->id];
            /* Checked allocation always tests the count before publishing
             * the descriptor. Opaque unsigned counts can exceed INT64_MAX. */
            if (known(count) && count.lo >= 0) t = count;
            else if (r->checked) t = (Interval){0, known(count) && count.hi >= 0 ? count.hi : INT64_MAX};
        } else if (mirIntegerOperand(type)) {
            int64_t n;
            if (mirFixedInteger(r->m, i, &n)) {
                t = (Interval){n, n};
            } else if (readsLength(r, i)) {
                t = r->value[i->place.base->id];
            } else if (i->opcode == MIR_CAST && mirIntegerOperand(mirType(r->m, arg(i, 0)->typeId))) {
                Interval x = r->value[arg(i, 0)->id];
                if (fitsInteger(x, t)) {
                    if (safe && i->data.checkedCast) safe[i->uid] |= MIR_PROVEN_CAST;
                    t = x;
                }
            } else if (i->opcode == MIR_BINARY) t = binary(r, i, t, state, safe);
        }
        r->value[j] = t;
    }
}

/** @brief Narrow endpoints directly and preserve the two interior exceptions
 * relevant to division. A stale snapshot cannot narrow the current slot. */
static bool refineEquality(Fact *state, int slot, Interval x, Interval y, bool equal) {
    if (!known(y) || y.lo != y.hi) return true;
    int64_t n = y.lo;
    if (known(x) && (n < x.lo || n > x.hi)) return !equal;
    if (known(x) && x.lo == x.hi) return equal;
    if (slot >= 0) {
        unsigned bit = n == 0 ? EXCLUDE_ZERO : n == -1 ? EXCLUDE_MINUS_ONE : 0;
        if (equal) {
            if (state[slot].excluded & bit) return false;
            state[slot].span = y;
        } else {
            state[slot].excluded |= bit;
            if (known(x) && x.lo == n) state[slot].span.lo = n + 1;
            else if (known(x) && x.hi == n) state[slot].span.hi = n - 1;
        }
    }
    return true;
}

/** @brief Narrow a branch successor only where operand order survives integer promotion.
 *
 * Canonicalize order tests to x < y or x <= y. C promotions preserve order
 * across signs only when both operands are nonnegative. */
static bool refine(Ranges *r, MirBlock *b, Fact *state, bool yes) {
    MirInst *test = b->value;
    if (b->term != MIR_BRANCH || test->opcode != MIR_BINARY) return true;
    const char *op = test->name;
    bool eq = !strcmp(op, "==") || !strcmp(op, "!=");
    if (!eq && strcmp(op, "<") && strcmp(op, ">") && strcmp(op, "<=") && strcmp(op, ">=")) return true;
    bool reverse = (*op == '>') == yes;
    MirInst *a = arg(test, reverse), *c = arg(test, !reverse);
    Interval x = r->value[a->id], y = r->value[c->id];
    const MirType *lhs = mirType(r->m, a->typeId), *rhs = mirType(r->m, c->typeId);
    if (!mirIntegerOperand(lhs) || !mirIntegerOperand(rhs)) return true;
    if (lhs->name[0] != rhs->name[0] && ((known(x) && x.lo < 0) || (known(y) && y.lo < 0)))
        return true;
    int l = snapshot(r, a), h = snapshot(r, c);
    if (eq) {
        bool equal = (op[0] == '=') == yes;
        return known(y) && y.lo == y.hi ? refineEquality(state, l, x, y, equal) :
                                          refineEquality(state, h, y, x, equal);
    }
    if (!known(y)) return true;
    int strict = (op[1] == 0) == yes;
    if (!known(x)) {
        /* Only a u64 can be an unmodeled integer. A finite upper bound
         * admits it to the interval domain on this edge. */
        if (y.hi < strict) return false;
        if (l >= 0 && !r->local[l].view) state[l].span = (Interval){0, y.hi - strict};
        return true;
    }
    if (x.lo > y.hi || (strict && x.lo == y.hi)) return false;
    if (r->trackLengths && strict && l >= 0 && h >= 0) state[l].less |= state[h].equal;
    if (l >= 0 && state[l].span.hi > y.hi - strict)
        state[l].span.hi = y.hi - strict;
    if (h >= 0 && state[h].span.lo < x.lo + strict)
        state[h].span.lo = x.lo + strict;
    return true;
}

/** @brief Join incoming intervals and intersect witnesses, widening growing bounds on backedges.
 *
 * Widen growing endpoints only at backward edges. A forward edge must
 * retain the precise bound learned from the loop test. */
static bool merge(Ranges *r, Fact *dst, Fact *src, bool back) {
    bool changed = false;
    for (size_t j = 0; j < r->count; ++j) {
        if ((dst[j].less & ~src[j].less) || (dst[j].equal & ~src[j].equal) ||
            (dst[j].excluded & ~src[j].excluded)) {
            dst[j].less &= src[j].less;
            dst[j].equal &= src[j].equal;
            dst[j].excluded &= src[j].excluded;
            changed = true;
        }
        /* lo > hi denotes top. It absorbs both endpoints together, including
         * when widening a bounded u64 around a loop. */
        if (!known(dst[j].span)) continue;
        if (!known(src[j].span) || (back && !known(r->local[j].domain) &&
                                   !fits(src[j].span, dst[j].span))) {
            dst[j].span = r->local[j].domain;
            changed = true;
            continue;
        }
        if (src[j].span.lo < dst[j].span.lo) {
            dst[j].span.lo = back ? r->local[j].domain.lo : src[j].span.lo;
            changed = true;
        }
        if (src[j].span.hi > dst[j].span.hi) {
            dst[j].span.hi = back ? r->local[j].domain.hi : src[j].span.hi;
            changed = true;
        }
    }
    return changed;
}

/** @brief Rank reachable blocks to identify backedges before widening.
 * Lowering may emit a counted loop's increment block before its body.
 * A decreasing block number is then a forward edge, where widening
 * would lose i < len and make the following i+1 look like a wrap.
 * In reverse postorder only edges to active DFS ancestors go backwards.
 * Keep the traversal iterative and subject to the same block budget. */
static size_t reversePostorder(MirBody *fn, uint16_t *order, uint16_t *rank) {
    unsigned char processed[MAX_BLOCKS] = {0};
    uint16_t stack[MAX_BLOCKS] = {0};
    size_t depth = 1, start = fn->blocks.len;
    while (depth) {
        uint16_t id = stack[depth - 1];
        if (processed[id] == 2) {
            --depth;
            rank[id] = --start;
            order[start] = id;
            continue;
        }
        const MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, id);
        const MirBlock *next = processed[id]++ ? b->no : b->yes;
        if (next && !processed[next->id]) stack[depth++] = next->id;
    }
    return start;
}

/** @brief Publish check proofs only after the bounded control-flow iteration converges. */
static void solve(Ranges *r, MirBody *fn, Fact *in, MirCheckProof *safe) {
    if (!fn->blocks.len) return;
    uint16_t order[MAX_BLOCKS], rank[MAX_BLOCKS];
    size_t first = reversePostorder(fn, order, rank);
    bool reached[MAX_BLOCKS] = {true};
    Fact out[MAX_BINDINGS], edge[MAX_BINDINGS];
    size_t bytes = r->count * sizeof *out;
    for (size_t j = 0; j < r->count; ++j)
        in[j] = (Fact){.span = r->local[j].domain, .equal = UINT64_C(1) << j};
    for (size_t n = 0; n < MAX_SWEEPS; ++n) {
        bool changed = false;
        for (size_t p = first; p < fn->blocks.len; ++p) {
            size_t j = order[p];
            if (!reached[j]) continue;
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
            memcpy(out, in + j * r->count, bytes);
            transfer(r, b, out, NULL);
            MirBlock *next[] = {b->yes, b->no};
            for (size_t s = 0; s < 2; ++s) {
                if (!next[s]) continue;
                memcpy(edge, out, bytes);
                if (!refine(r, b, edge, !s)) continue;
                size_t id = next[s]->id;
                Fact *dst = in + id * r->count;
                if (!reached[id]) {
                    reached[id] = changed = true;
                    memcpy(dst, edge, bytes);
                } else changed |= merge(r, dst, edge, rank[id] <= p);
            }
        }
        if (changed) continue;
        /* No partial proof escapes if the analysis budget was exhausted. */
        for (size_t j = 0; j < fn->blocks.len; ++j) {
            if (!reached[j]) continue;
            memcpy(out, in + j * r->count, bytes);
            transfer(r, *(MirBlock **)vecAt(&fn->blocks, j), out, safe);
        }
        break;
    }
}

/** @brief Prove integer guards on a verified revision, independently of calls
 * and alias analysis. Only unaddressed integers and view descriptors carry facts. */
void mirProveRanges(MirAnalyses *a, MirCheckProof *safe, Arena *temp) {
    MirModule *m = a->moduleIR;
    Ranges r = {.m = m, .slot = arenaAllocZero(temp, m->instructionCount + 1)};
    Vec scratch, values;
    vecInit(&scratch, temp, sizeof(Fact));
    vecInit(&values, temp, sizeof(Interval));
    for (size_t f = 0; f < m->bodies.len; ++f) {
        MirBody *fn = vecAt(&m->bodies, f);
        if (a->reuse && mirReplayRanges(a, fn, safe)) continue;
        if (fn->blocks.len > MAX_BLOCKS || fn->decl->resumes || fn->decl->yieldType) continue;
        r.count = 0;
        r.trackLengths = false;
        r.checked = !fn->decl->unchecked;
        bool useful = false;
        size_t width = 1;
        for (size_t j = 0; j < fn->params.len; ++j) {
            MirParam *p = vecAt(&fn->params, j);
            bindSlot(&r, p->binding, p->typeId);
        }
        for (size_t j = 0; j < fn->blocks.len; ++j) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
            if (b->code.len > width) width = b->code.len;
            for (size_t k = 0; k < b->code.len; ++k) {
                MirInst *i = *(MirInst **)vecAt(&b->code, k);
                if ((i->place.kind == MP_INDEX && mirIsView(mirType(m, i->place.base->typeId))) ||
                    (i->opcode == MIR_VIEW && mirIsView(mirType(m, arg(i, 0)->typeId))))
                    r.trackLengths = true;
                if (i->declaration) bindSlot(&r, i->place.key, i->typeId);
                if (i->place.kind == MP_INDEX || i->opcode == MIR_VIEW || (i->opcode == MIR_CAST && i->data.checkedCast) ||
                    (i->opcode == MIR_BINARY && strchr("/%<>", i->name[0]) && i->typeId &&
                     mirIntegerOperand(mirType(m, i->typeId)))) useful = true;
            }
        }
        size_t cells = fn->blocks.len * r.count;
        if (!useful || cells + width > MAX_CELLS) continue;
        for (size_t j = 0; j < fn->blocks.len; ++j) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
            for (size_t k = 0; k < b->code.len; ++k) {
                MirInst *i = *(MirInst **)vecAt(&b->code, k);
                if (i->place.kind != MP_LOCAL) continue;
                for (size_t n = 0; n < r.count; ++n) {
                    if (strcmp(r.local[n].key, i->place.key)) continue;
                    if (i->opcode == MIR_ADDR) r.local[n].exposed = true;
                    r.slot[i->uid] = n + 1;
                    break;
                }
            }
        }
        while (scratch.len < cells + 1) vecPush(&scratch);
        while (values.len < width) vecPush(&values);
        r.value = (Interval *)values.data;
        solve(&r, fn, (Fact *)scratch.data, safe);
    }
}
