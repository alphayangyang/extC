/** @file key_set.c
 * @brief Reduced ordered binary decision diagrams for fixed-width integer domains.
 *
 * Nodes inspect one bit, most significant first. Equal subtrees are shared.
 * Operations descend at most 64 levels. A masked equality needs no more
 * nodes than there are set bits in its mask, regardless of the range.
 */
#include "key_set.h"

struct KeyNode {
    uint64_t bit; /* exactly one bit except at the full-set terminal */
    KeySet child[2];
    KeySet next;
};
static const struct KeyNode full = {0};
typedef enum { INTERSECTION, UNION, DIFFERENCE } Apply;
typedef struct {
    KeySet left, right, result;
    Apply op;
} Cached;

struct KeyTable {
    Arena *arena;
    size_t count, buckets;
    KeySet *unique;
    Cached *memo;
};

enum { MEMO_SIZE = 2048 };

/** @brief Give an arena its own table of canonical sets and cache of binary operations. */
KeyTable *keysNew(Arena *arena) {
    KeyTable *t = arenaAllocZero(arena, sizeof *t);
    t->arena = arena;
    t->buckets = 256;
    t->unique = arenaAllocZero(arena, t->buckets * sizeof *t->unique);
    t->memo = arenaAllocZero(arena, MEMO_SIZE * sizeof *t->memo);
    return t;
}

/** @brief Mix a decision bit or operation with both canonical operands for table lookup. */
static size_t hash(uint64_t bit, KeySet left, KeySet right) {
    uint64_t n = (bit ^ (uintptr_t)left) * UINT64_C(0x9e3779b97f4a7c15);
    n ^= (uintptr_t)right * UINT64_C(0x94d049bb133111eb);
    n ^= n >> 33;
    return (size_t)(n ^ (n >> 17));
}

/** @brief Grow the uniqueness table without changing any identity. */
static void grow(KeyTable *t) {
    size_t old = t->buckets;
    KeySet *heads = t->unique;
    t->buckets *= 2;
    t->unique = arenaAllocZero(t->arena, t->buckets * sizeof *heads);
    for (size_t k = 0; k < old; ++k) {
        for (KeySet p = heads[k], next; p; p = next) {
            next = p->next;
            size_t j = hash(p->bit, p->child[0], p->child[1]) & (t->buckets - 1);
            ((struct KeyNode *)p)->next = t->unique[j];
            t->unique[j] = p;
        }
    }
}

/** @brief Eliminate a redundant test or intern the unique node for a bit and two successors. */
static KeySet node(KeyTable *t, uint64_t bit, KeySet no, KeySet yes) {
    if (no == yes) return no;
    if (t->count >= t->buckets) grow(t);
    size_t k = hash(bit, no, yes) & (t->buckets - 1);
    for (KeySet p = t->unique[k]; p; p = p->next)
        if (p->bit == bit && p->child[0] == no && p->child[1] == yes) return p;
    struct KeyNode *n = arenaAlloc(t->arena, sizeof *n);
    *n = (struct KeyNode){bit, {no, yes}, t->unique[k]};
    ++t->count;
    return t->unique[k] = n;
}

/** @brief Split at the highest differing decision level and memoize the canonical combination. */
static KeySet apply(KeyTable *t, Apply op, KeySet x, KeySet y) {
    if (op == INTERSECTION) {
        if (x == y || y == &full || !x) return x;
        if (x == &full || !y) return y;
    } else if (op == UNION) {
        if (x == y || x == &full || !y) return x;
        if (y == &full || !x) return y;
    } else {
        if (x == y || !x || y == &full) return NULL;
        if (!y) return x;
    }
    Cached *c = &t->memo[hash(op, x, y) & (MEMO_SIZE - 1)];
    if (c->op == op && c->left == x && c->right == y) return c->result;
    uint64_t bit = x->bit > y->bit ? x->bit : y->bit;
    KeySet sub[2];
    for (int k = 0; k < 2; ++k)
        sub[k] = apply(t, op, x->bit == bit ? x->child[k] : x, y->bit == bit ? y->child[k] : y);
    KeySet result = node(t, bit, sub[0], sub[1]);
    *c = (Cached){x, y, result, op};
    return result;
}

KeySet keysOr(KeyTable *t, KeySet x, KeySet y)    { return apply(t, UNION, x, y); }
KeySet keysAnd(KeyTable *t, KeySet x, KeySet y)   { return apply(t, INTERSECTION, x, y); }
KeySet keysMinus(KeyTable *t, KeySet x, KeySet y) { return apply(t, DIFFERENCE, x, y); }

/** @brief Represent all keys for which the masked value equals the supplied bit pattern. */
KeySet keysMask(KeyTable *t, uint64_t mask, uint64_t bits) {
    if (bits & ~mask) return NULL;
    KeySet set = &full;
    while (mask) {
        uint64_t bit = mask & (0 - mask);
        set = (bits & bit) ? node(t, bit, NULL, set) : node(t, bit, set, NULL);
        mask ^= bit;
    }
    return set;
}

/** @brief Construct the inclusive interval of ordered keys, returning the empty set for reversed bounds. */
KeySet keysRange(KeyTable *t, uint64_t lo, uint64_t hi) {
    if (hi < lo) return NULL;
    if (hi == lo) return keysMask(t, UINT64_MAX, lo);
    KeySet ge = &full, le = &full;
    for (uint64_t bit = 1; bit; bit <<= 1) {
        ge = (lo & bit) ? node(t, bit, NULL, ge) : node(t, bit, ge, &full);
        le = (hi & bit) ? node(t, bit, &full, le) : node(t, bit, le, NULL);
    }
    return keysAnd(t, ge, le);
}

/** @brief Test a single ordered key without allocating intermediate sets. */
bool keysContain(KeySet s, uint64_t key) {
    while (s && s->bit) s = s->child[!!(key & s->bit)];
    return s != NULL;
}

/** @brief Follow the lower bound, backing up to the nearest larger nonempty
 * subtree if needed. After leaving the bound the first path succeeds. */
static bool first(KeySet s, uint64_t bit, uint64_t lower, uint64_t prefix, uint64_t *out) {
    if (!s) return false;
    if (s == &full) {
        *out = prefix | (lower & (bit ? bit | (bit - 1) : 0));
        return true;
    }
    if (!(lower & bit)) {
        KeySet no = s->bit == bit ? s->child[0] : s;
        if (first(no, bit >> 1, lower, prefix, out)) return true;
        lower = 0;
    }
    KeySet yes = s->bit == bit ? s->child[1] : s;
    return first(yes, bit >> 1, lower, prefix | bit, out);
}

/** @brief Return the least member in the closed interval through out, leaving out unspecified on failure. */
bool keysFirst(KeySet set, uint64_t lo, uint64_t hi, uint64_t *out) {
    return lo <= hi && first(set, UINT64_C(1) << 63, lo, 0, out) && *out <= hi;
}

/** @brief Normalize a scalar of the given byte width and signedness before testing membership. */
bool keysAcceptBits(KeySet set, uint64_t value, size_t width, bool sign) {
    if (width < 1 || width > 8) return false;
    uint64_t mask = UINT64_MAX >> (64 - 8*width);
    value &= mask;
    if (sign) {
        if (value >> (8*width - 1)) value |= ~mask;
        value ^= UINT64_C(1) << 63;
    }
    return keysContain(set, value);
}
