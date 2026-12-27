#include "site_set.h"
#include <assert.h>

/* Sites are typically empty, singletons, or sparse projections. Interning
 * sorted tails gives constant-time equality, even across fixed-point passes.
 * Scratch belongs to the pool and is never referenced by a returned set. */
struct MirSetPool {
    Arena *arena;
    struct MirSetNode **buckets;
    size_t capacity, used;
    Vec scratch;
};

/** @brief Place a sorted prefix by its first id and canonical tail. */
static size_t bucket(size_t id, MirSet tail, size_t capacity) {
    size_t pair = id * 2654435761u + ((uintptr_t)tail >> 3);
    return (pair ^ (pair >> 13)) & (capacity - 1);
}

/** @brief Rehash without changing the identity of any existing set. */
static void resizePool(MirSetPool *pool) {
    size_t old = pool->capacity;
    size_t n = old ? old * 2 : 128;
    struct MirSetNode **table = arenaAllocZero(pool->arena, n * sizeof *table);
    for (size_t k = 0; k < old; k++) {
        struct MirSetNode *entry = pool->buckets[k];
        while (entry) {
            struct MirSetNode *next = entry->chain;
            size_t j = bucket(entry->id, entry->rest, n);
            entry->chain = table[j];
            table[j] = entry;
            entry = next;
        }
    }
    pool->buckets = table;
    pool->capacity = n;
}

/** @brief Allocate the revision-local set interner. */
MirSetPool *mirSetPool(Arena *arena) {
    MirSetPool *pool = arenaAllocZero(arena, sizeof *pool);
    pool->arena = arena;
    vecInit(&pool->scratch, arena, sizeof(size_t));
    resizePool(pool);
    return pool;
}

/** @brief Return the unique list starting with id and ending in tail. */
static MirSet prepend(MirSetPool *pool, size_t id, MirSet tail) {
    assert(!tail || (tail->pool == pool && id < tail->id));
    if (pool->used >= pool->capacity) resizePool(pool);
    size_t k = bucket(id, tail, pool->capacity);
    for (MirSet p = pool->buckets[k]; p; p = p->chain)
        if (p->id == id && p->rest == tail) return p;
    struct MirSetNode *node = arenaAlloc(pool->arena, sizeof *node);
    *node = (struct MirSetNode){id, 1 + mirCount(tail), tail, pool, pool->buckets[k]};
    pool->buckets[k] = node;
    pool->used++;
    return node;
}

/** @brief Represent one site, including the distinct exported allocation symbol. */
MirSet mirOne(MirSetPool *pool, size_t id) { return prepend(pool, id, NULL); }

enum { LEFT = 1, RIGHT = 2, BOTH = 4 };

/** @brief Iterative merge. Stop when the remainder can be shared. */
static MirSet combine(MirSet a, MirSet b, unsigned keep) {
    MirSetPool *pool = a ? a->pool : NULL;
    assert(!a || !b || b->pool == pool);
    while (a && b && a != b) {
        size_t id = a->id < b->id ? a->id : b->id;
        unsigned which = a->id == b->id ? BOTH : a->id == id ? LEFT : RIGHT;
        if (which & keep) *(size_t *)vecPush(&pool->scratch) = id;
        if (which != RIGHT) a = a->rest;
        if (which != LEFT) b = b->rest;
    }
    MirSet result = a == b ? ((keep & BOTH) ? a : NULL) :
                    a ? ((keep & LEFT) ? a : NULL) : (keep & RIGHT) ? b : NULL;
    if (pool) {
        Vec *tmp = &pool->scratch;
        while (tmp->len) {
            result = prepend(pool, *(size_t *)vecAt(tmp, tmp->len - 1), result);
            tmp->len--;
        }
    }
    return result;
}

/** @brief Join facts without changing either input. */
MirSet mirUnion(MirSet a, MirSet b) {
    return !a || a == b ? b : !b ? a : combine(a, b, LEFT | BOTH | RIGHT);
}
/** @brief Restrict a fact to known members of another set. */
MirSet mirIntersect(MirSet a, MirSet b) {
    return !a || !b ? NULL : a == b ? a : combine(a, b, BOTH);
}
/** @brief Remove only the given elements. */
MirSet mirWithout(MirSet a, MirSet b) {
    return !a || a == b ? NULL : !b ? a : combine(a, b, LEFT);
}
/** @brief Use ascending order to stop at the first possible match. */
bool mirHas(MirSet set, size_t id) {
    while (set && set->id < id) set = set->rest;
    return set && set->id == id;
}
/** @brief Scan the two ordered sequences without allocating. */
bool mirOverlaps(MirSet a, MirSet b) {
    while (a && b) {
        if (a->id == b->id) return true;
        if (a->id < b->id) a = a->rest;
        else b = b->rest;
    }
    return false;
}
