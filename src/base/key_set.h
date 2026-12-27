/** @file key_set.h
 * @brief Exact sets of ordered integer keys, including masked and sparse domains.
 *
 * NULL denotes the empty set. Equality is pointer equality within one table.
 * All nodes and operation caching belong to the compiler's arena.
 */
#ifndef EXTC_KEY_SET_H
#define EXTC_KEY_SET_H
#include "base.h"

typedef struct KeyTable KeyTable;
typedef const struct KeyNode *KeySet;

/** @brief Allocate the canonical set table for one compilation. */
KeyTable *keysNew(Arena *arena);
/** @brief Construct the closed interval of ordered keys, empty for reversed bounds. */
KeySet keysRange(KeyTable *table, uint64_t lo, uint64_t hi);
/** @brief Represent all keys for which the masked value equals the supplied bit pattern. */
KeySet keysMask(KeyTable *table, uint64_t mask, uint64_t bits);
/** @brief Unite sets interned in the same table. */
KeySet keysOr(KeyTable *table, KeySet left, KeySet right);
/** @brief Intersect sets interned in the same table. */
KeySet keysAnd(KeyTable *table, KeySet left, KeySet right);
/** @brief Keep the members of the left operand absent from the right operand. */
KeySet keysMinus(KeyTable *table, KeySet left, KeySet right);
/** @brief Test a single ordered key without allocating intermediate sets. */
bool keysContain(KeySet set, uint64_t key);
/** @brief Translate a raw scalar field to an ordered key before checking it. */
bool keysAcceptBits(KeySet set, uint64_t bits, size_t width, bool sign);
/** @brief Find the first member in [lo, hi] without allocating any nodes. */
bool keysFirst(KeySet set, uint64_t lo, uint64_t hi, uint64_t *out);
#endif
