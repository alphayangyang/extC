/**
 * @file threads.h
 * @brief Emission entry point for the task runtime behind `nursery { }` and `spawn f(..)`.
 *
 * The runtime is the storage half of the ownership rules in the concurrency design page: a task
 * owns an arena, a channel owns its ring, and neither is shared by reference. What the checker
 * proves statically -- no mutable borrow crosses a thread, no module variable is touched, a task
 * handle does not outlive its nursery -- the runtime only has to make true at run time.
 */
#ifndef EXTC_BACK_THREADS_H
#define EXTC_BACK_THREADS_H

#include "base.h"

/**
 * @brief Append the task runtime (task struct, nursery, spawn/join, arena hand-over) to the unit.
 *
 * Emitted once per unit, ahead of every function body, and only when the unit starts a task.
 * @param a         Allocator for the runtime text.
 * @param out       The unit text the runtime is appended to (the preamble, before the bodies).
 * @param needCout    Whether the buffered console output is emitted: a task flushes its own share
 *                    of it before the thread ends, and the prototype has to be in view for that.
 * @param stackFloor  Whether the unit recurses. A task then records where its own stack ends, so
 *                    the probe a recursive function emits can tell when that stack is about to run
 *                    out; without recursion nothing is emitted.
 */
void threadEmitRuntime(Arena *a, Buf *out, int needCout, int stackFloor);

#endif
