/**
 * @file shared.h
 * @brief The `shared<T>` / `snapshot<T>` runtime: one writer publishes, many readers hold snapshots.
 */
#ifndef EXTC_BACK_SHARED_H
#define EXTC_BACK_SHARED_H

#include "base.h"

/**
 * @brief Append the snapshot runtime to the preamble of the generated unit.
 *
 * A cell is a handle: one `ExtcCell` whatever `T` is. Publishing copies the elements into
 * storage the *cell* owns, then swaps the pointer under a mutex; a reader takes the current
 * snapshot by counting itself on it, so the bytes it reads cannot be freed under it by a later
 * publish. The old snapshot goes back when the last reader releases it -- the reader count is the
 * whole point, because a snapshot is the one piece of shared state a task may hold while another
 * task replaces it.
 *
 * The element type must own everything it points at (the channel rule, R7): what is copied out
 * has to be usable by a reader that has none of the writer's frames.
 *
 * @param out  Buffer for the preamble; the text is appended, not prepended.
 */
void sharedEmitRuntime(Buf *out);

#endif
