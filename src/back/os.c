/**
 * @file os.c
 * @brief The platform shims of the standard library: environment lookup, readiness wait, SIGPIPE
 *        policy, and the one terminal request C declares variadic.
 *
 * The three blocks are small on purpose. What they share is the reason they are here instead of in
 * a library module: each one sits on a C declaration or a C struct that must not cross into extC.
 * See \c os.h for the per-block argument.
 */

#include "os.h"

/**
 * @brief Emit the environment lookup shim.
 *
 * The name arrives as bytes plus a length (an extC slice is not NUL-terminated), so it is copied
 * into a temporary NUL-terminated C string first. The value is returned by **copying**, not by
 * handing out the environment pointer: extC cannot build a slice out of a bare pointer, and a copy
 * is what lets std::env hand back a string the arena owns. off/cap walk a value longer than the
 * caller's chunk; the return value is always the whole length (-1 = missing), so a value that grew
 * between two calls is clamped rather than read past.
 *
 * @param out  Output buffer the generated code is appended to.
 */
void osEnvEmitRuntime(Buf *out) {
    bufPuts(out,
        "\n/* ---- environment lookup (std::env) ----\n"
        " * getenv is declared by <stdlib.h>, which every generated unit includes, and its\n"
        " * argument is const char *: an extC extern! declaration would be\n"
        " * uint8_t *getenv(uint8_t *), a conflicting type. The name is an extC slice, not a C\n"
        " * string either, and extC cannot turn a bare pointer into a slice, so the copy lives\n"
        " * here: the caller walks the value in chunks and builds an extC string from them. */\n"
        "int64_t extc_os_envGet(uint8_t *name, int64_t len, int64_t off, uint8_t *out, int64_t cap) {\n"
        "    if (!name || len <= 0 || off < 0 || cap < 0) return -1;\n"
        "    if (extc_ct_mode() && !extc_ct_allowed(\"env\")) extc_ct_forbid(\"read the environment\", \"env\");\n"
        "    char *n = (char *)malloc((size_t)len + 1);\n"
        "    if (!n) return -1;\n"
        "    memcpy(n, name, (size_t)len);\n"
        "    n[len] = 0;\n"
        "    const char *v = getenv(n);\n"
        "    free(n);\n"
        "    if (!v) return -1;\n"
        "    int64_t total = (int64_t)strlen(v);\n"
        "    int64_t from = off < total ? off : total;\n"
        "    int64_t take = total - from;\n"
        "    if (take > cap) take = cap;\n"
        "    if (take > 0 && out) memcpy(out, v + from, (size_t)take);\n"
        "    return total;\n"
        "}\n");
}

/**
 * @brief Emit the readiness-wait shim.
 *
 * The platform struct never enters extC: one local <tt>struct pollfd</tt>, one <tt>poll</tt> call,
 * and the answer leaves as an integer. <tt>POLLHUP</tt> and <tt>POLLERR</tt> count as readable:
 * the caller must be able to reach <tt>read</tt> and see EOF instead of waiting on a pipe whose
 * writer is gone.
 *
 * @param out  Output buffer the generated code is appended to.
 */
void osWaitEmitRuntime(Buf *out) {
    bufPuts(out,
        "\n/* ---- readiness wait (std::io, std::tui, std::proc) ----\n"
        " * struct pollfd is a platform layout, and the standard library does not let platform\n"
        " * layouts into extC (the same rule as struct epoll_event and struct termios). The\n"
        " * answer leaves as 1 = a read will not block, 0 = timeout or error. Hang-up and error\n"
        " * count as readable so the caller reaches its read and sees EOF/errno. */\n"
        "#include <poll.h>\n"
        "int32_t extc_os_waitReadable(int32_t fd, int32_t timeoutMs) {\n"
        "    struct pollfd p;\n"
        "    p.fd = (int)fd;\n"
        "    p.events = POLLIN;\n"
        "    p.revents = 0;\n"
        "    int r = poll(&p, 1, (int)timeoutMs);\n"
        "    if (r <= 0) return 0;\n"
        "    if (p.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) return 1;\n"
        "    return 0;\n"
        "}\n");
}

/**
 * @brief Emit the SIGPIPE policy shim.
 *
 * The child restores the default before <tt>execv</tt> (so it inherits nothing from a parent that
 * decided to ignore the signal) and a parent that writes into pipes ignores it: a write into a
 * dead child's stdin must be an error return, not a dead process.
 *
 * <tt>&lt;signal.h&gt;</tt> is **not** included. On glibc it drags in <tt>&lt;unistd.h&gt;</tt>,
 * whose <tt>read</tt>/<tt>write</tt>/<tt>execv</tt> are declared with <tt>ssize_t</tt> and
 * <tt>const char *</tt>, while the unit declares them with the types <tt>std::sys</tt> spells
 * (<tt>int64_t</tt>, <tt>uint8_t *</tt>); the two declarations conflict and the generated C stops
 * compiling. The single C declaration this block needs is therefore written out: <tt>signal</tt>'s
 * type is spelled here, and the signal number arrives from extC, where the sys layer already owns
 * the platform constants.
 *
 * @param out  Output buffer the generated code is appended to.
 */
void osSigpipeEmitRuntime(Buf *out) {
    bufPuts(out,
        "\n/* ---- SIGPIPE policy (std::proc) ----\n"
        " * See os.c for why <signal.h> is not included: it pulls <unistd.h> in and the\n"
        " * prototypes conflict with the ones this unit declares for the sys layer. */\n"
        "typedef void (*extc_sighandler_t)(int);\n"
        "extern extc_sighandler_t signal(int, extc_sighandler_t);\n"
        "void extc_os_sigpipe(int32_t sig, int32_t ignore) {\n"
        "    signal((int)sig, ignore ? (extc_sighandler_t)1 : (extc_sighandler_t)0);\n"
        "}\n");
}

/**
 * @brief Emit the terminal-request shim.
 *
 * <tt>&lt;sys/ioctl.h&gt;</tt> declares <tt>ioctl</tt> variadic, and <tt>&lt;sys/epoll.h&gt;</tt>
 * (which the event loop's runtime text includes) pulls that header in. The sys layer's fixed-arity
 * "scalars and one pointer" declaration therefore cannot coexist with it in the single generated C
 * file; the call moves here, where the header is included exactly once. The header does **not**
 * pull <tt>&lt;unistd.h&gt;</tt>, so this block adds no conflict of its own (the check c signal
 * needed a different treatment for).
 *
 * @param out  Output buffer the generated code is appended to.
 */
void osIoctlEmitRuntime(Buf *out) {
    bufPuts(out,
        "\n/* ---- terminal request (std::sys::term, std::tui) ----\n"
        " * glibc declares ioctl variadic here; <sys/epoll.h> includes this header, and a\n"
        " * fixed-arity prototype in the unit would be a conflicting type. TIOCGWINSZ and\n"
        " * FIONBIO stay in the sys layer: the request numbers are platform constants extC owns,\n"
        " * the calling convention is not. */\n"
        "#include <sys/ioctl.h>\n"
        "int32_t extc_os_ioctl(int32_t fd, uint64_t req, uint8_t *arg) {\n"
        "    return (int32_t)ioctl((int)fd, (unsigned long)req, arg);\n"
        "}\n");
}

