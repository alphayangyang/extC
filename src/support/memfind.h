/**
 * @file memfind.h
 * @brief On-demand emission entry point for the byte-search runtime (`extc_memFind` /
 * `extc_memEq`).
 *
 * Only reachable extc-mem declarations request the hosted provider.
 * The prelude selects byte search when specializing slice<u8>.find.
 * Freestanding targets have a local loop instead of a libc dependency.
 *
 * The text declares `memmem` itself: it is not ISO C, and `<string.h>` has already been
 * read by the time this block appears, so `_GNU_SOURCE` is not enabled (changing the
 * compilation mode of the whole translation unit for one function is the wrong price).
 */
#ifndef EXTC_MEMFIND_H
#define EXTC_MEMFIND_H

#include "base.h"

/**
 * @brief Append the byte-search runtime (`extc_memFind`, `extc_memEq`) to `out`.
 *
 * @param a    Arena the emitted text is copied from (unused now; kept to match the other
 *             emission entry points).
 * @param out  Generated C, written after every function body.
 */
void memfindEmitRuntime(Arena *a, Buf *out);

#endif
