/**
 * @file coroutine.h
 * @brief On-demand DNS and file adapters for generated C programs.
 */
#ifndef EXTC_COROUTINE_H
#define EXTC_COROUTINE_H

#include "base.h"

/**
 * @brief Append the file-layer shim.
 *
 * `struct stat`, `off_t`, and NUL termination of paths all stay on the C side; extC only
 * sees scalars.
 *
 * @param a    Arena (unused here; kept to match the other emission entry points).
 * @param out  Generated C being written.
 */
void fileLayerEmitRuntime(Arena *a, Buf *out);

/**
 * @brief Append the small DNS block (synchronous `getaddrinfo`).
 *
 * Programs can resolve names without instantiating an event loop.
 *
 * @param a    Arena (unused here; kept to match the other emission entry points).
 * @param out  Generated C being written.
 */
void dnsEmitRuntime(Arena *a, Buf *out);

#endif
