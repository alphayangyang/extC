/**
 * @file os.h
 * @brief The platform shims of the standard library: things C's own headers already declare,
 *        or whose C structs must never enter extC.
 *
 * Four boundaries live here, and each exists for the same reason as \c memfind.h: a hand-written
 * \c extern! in a library module cannot be made to agree with the system header the generated C
 * already includes, or the platform struct is one extC must not know the layout of.
 *
 * - <tt>getenv</tt>: <stdlib.h> declares <tt>char *getenv(const char *)</tt>; an extC declaration
 *   would be <tt>uint8_t *getenv(uint8_t *)</tt> and gcc reports a conflicting type. The name also
 *   is a slice, not a NUL-terminated string, so the copy belongs on this side.
 * - <tt>poll</tt>: <tt>struct pollfd</tt> has a layout that differs between platforms, and the
 *   library's discipline is that a platform struct stays in C (the same rule as
 *   <tt>struct epoll_event</tt> and <tt>struct termios</tt>). extC only sees "readable" as 1 or 0.
 * - <tt>signal</tt>: a spawned child must restore the default SIGPIPE and the parent must ignore
 *   it, or writing into a dead child's pipe kills the whole program. \c signal's handler type is a
 *   pointer to a function type extC cannot spell.
 * - <tt>ioctl</tt>: glibc declares it variadic in <tt>&lt;sys/ioctl.h&gt;</tt>, which
 *   <tt>&lt;sys/epoll.h&gt;</tt> pulls in; a fixed-arity extC declaration would conflict in every
 *   program that uses both <tt>std::tui</tt> and <tt>std::loop</tt>. The sys layer still owns the
 *   request numbers, only the call lives here.
 *
 * Each block is emitted only when the program declares its \c extern!(\"extc-runtime\")
 * entry, the same trigger the file layer uses.
 */
#ifndef EXTC_BACK_OS_H
#define EXTC_BACK_OS_H

#include "base.h"

/**
 * @brief Append the environment lookup shim (<tt>extc_os_envGet</tt>).
 *
 * The returned pointer is the process's own environment string: it stays valid for the life of
 * the process and must not be freed. \c outLen is set to the value length (0 when the name is
 * absent, so a NUL-terminated empty variable is still distinguishable from a missing one by the
 * returned pointer being NULL).
 *
 * @param out  Buffer for the preamble; the text is appended, not prepended.
 */
void osEnvEmitRuntime(Buf *out);

/**
 * @brief Append the readiness-wait shim (<tt>extc_os_waitReadable</tt>).
 *
 * One <tt>struct pollfd</tt>, one syscall: 1 means "a read will not block", 0 means timeout or
 * error. Hang-up and error count as readable so a caller reaches the EOF/errno read instead of
 * waiting forever.
 *
 * @param out  Buffer for the preamble; the text is appended, not prepended.
 */
void osWaitEmitRuntime(Buf *out);

/**
 * @brief Append the SIGPIPE policy shim (<tt>extc_os_sigpipe</tt>).
 *
 * @param out  Buffer for the preamble; the text is appended, not prepended.
 */
void osSigpipeEmitRuntime(Buf *out);

/**
 * @brief Append the terminal-request shim (<tt>extc_os_ioctl</tt>).
 *
 * The declaration must live next to <tt>&lt;sys/ioctl.h&gt;</tt>, because that header and the
 * fixed-arity prototype the sys layer would write cannot coexist in one translation unit. The
 * request number and the opaque argument buffer stay on the extC side.
 *
 * @param out  Buffer for the preamble; the text is appended, not prepended.
 */
void osIoctlEmitRuntime(Buf *out);

#endif
