/**
 * @file channels.h
 * @brief The `chan<T>` runtime: a bounded queue of self-contained messages plus an eventfd.
 */
#ifndef EXTC_BACK_CHANNELS_H
#define EXTC_BACK_CHANNELS_H

#include "base.h"

/**
 * @brief Append the channel runtime to the preamble of the generated unit.
 *
 * A channel is a handle: one `ExtcChan` whatever `T` is, allocated with `malloc`, so a handle
 * copied into a struct field stays valid. Messages are self-contained values (`ckTransferable`
 * is what decides), so a send copies the bytes and a receive copies them out and frees them:
 * v1 needs no per-message arena. The eventfd lets a `coro::loop` wait on the channel with the
 * same epoll it uses for sockets.
 *
 * @param out  Buffer for the preamble; the text is appended, not prepended.
 */
void channelEmitRuntime(Buf *out);

#endif
