/**
 * @file plate.h
 * @brief Emit the bounded bulk-copy helper used by the heap module.
 */
#ifndef EXTC_PLATE_H
#define EXTC_PLATE_H

#include "base.h"

/**
 * @brief Append the whole-block copy `extc_memCopy` to `out`.
 *
 * It is the second item behind the same gate: the declaration of `memmove` would clash
 * with `<string.h>` (the generated file includes it), so this is the only way out for it
 * as well. It hangs off the **plate runtime block**, not the byte-search block: that
 * block's trigger is the declaration of `extern!("extc-mem")`, and every user of
 * `std::string` declares it.
 *
 * @param a    Arena (unused here; kept to match the other emission entry points).
 * @param out  Generated C being written.
 */
void plateEmitMemCopy(Arena *a, Buf *out);

#endif
