#ifndef EXTC_SITE_SET_H
#define EXTC_SITE_SET_H
#include "base.h"

/* Canonical immutable sets. NULL is empty. Each solver revision owns its
 * pool. Ids refer to positions in a single body, with one extra symbol
 * used only in summaries. The validity of an id never depends on word size. */
#define MIR_FRESH_SITE SIZE_MAX
typedef struct MirSetPool MirSetPool;
typedef const struct MirSetNode *MirSet;
struct MirSetNode {
    size_t id, count;
    MirSet rest;
    MirSetPool *pool;
    struct MirSetNode *chain;
};

/** @brief Create the interning table shared by one analysis revision. */
MirSetPool *mirSetPool(Arena *arena);
/** @brief Get the canonical singleton for an id. */
MirSet mirOne(MirSetPool *pool, size_t id);
/** @brief Union two canonical sets in the same pool. */
MirSet mirUnion(MirSet a, MirSet b);
/** @brief Retain only common elements. */
MirSet mirIntersect(MirSet a, MirSet b);
/** @brief Remove b from a. */
MirSet mirWithout(MirSet a, MirSet b);
/** @brief Test membership without allocating a singleton. */
bool mirHas(MirSet set, size_t id);
/** @brief Test for common elements without constructing the intersection. */
bool mirOverlaps(MirSet a, MirSet b);
/** @brief Distinguish one known site from both zero and many. */
static inline bool mirSingle(MirSet set) { return set && !set->rest; }
/** @brief Test for a particular singleton. */
static inline bool mirOnly(MirSet set, size_t id) { return mirSingle(set) && set->id == id; }
/** @brief Number of distinct members. */
static inline size_t mirCount(MirSet set) { return set ? set->count : 0; }
/** @brief Join a fact and report whether the set grew. */
static inline bool mirInclude(MirSet *dst, MirSet src) {
    MirSet old = *dst;
    *dst = mirUnion(old, src);
    return *dst != old;
}
/** @brief The summary's fresh row follows the concrete sites. */
static inline size_t mirRow(size_t id, size_t count) { return id == MIR_FRESH_SITE ? count : id; }
#endif
