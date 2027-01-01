/**
 * @file coroutine.c
 * @brief Emit the optional DNS and file adapters selected by the MIR backend.
 */
#include "coroutine.h"

/**
 * @brief Append the small DNS block (synchronous `getaddrinfo`).
 *
 * Programs can resolve names without instantiating an event loop.
 *
 * @param a    Arena (unused here; kept to match the other emission entry points).
 * @param out  Generated C being written.
 */
void dnsEmitRuntime(Arena *a, Buf *out) {
    (void)a;
    bufPuts(out,
        "#include <netdb.h>\n"
        "#include <arpa/inet.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n\n"
        "/* Hostname -> first IPv4 dotted string (written into the caller's `out`). `sockaddr_in`/`getaddrinfo` all stay on this side,\n"
        " * extC only gets the length and the string. Returns the length, -1 on failure.\n"
        " * Synchronous and blocking: this library layer does no async resolution (an API like QQBot resolves a few times per process, which is enough). */\n"
        "int64_t extc_dns_lookup(uint8_t *host, int64_t hostlen, uint8_t *out, int64_t outcap) {\n"
        "    char name[256];\n"
        "    if (hostlen <= 0 || hostlen >= (int64_t)sizeof name) return -1;\n"
        "    memcpy(name, host, (size_t)hostlen);\n"
        "    name[hostlen] = 0;\n"
        "    struct addrinfo hints;\n"
        "    memset(&hints, 0, sizeof hints);\n"
        "    hints.ai_family = AF_INET;\n"
        "    hints.ai_socktype = SOCK_STREAM;\n"
        "    struct addrinfo *res = NULL;\n"
        "    if (getaddrinfo(name, NULL, &hints, &res) != 0 || !res) return -1;\n"
        "    char ip[INET_ADDRSTRLEN];\n"
        "    struct sockaddr_in *sa = (struct sockaddr_in *)res->ai_addr;\n"
        "    if (!inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof ip)) { freeaddrinfo(res); return -1; }\n"
        "    freeaddrinfo(res);\n"
        "    int64_t n = (int64_t)strlen(ip);\n"
        "    if (n >= outcap) return -1;\n"
        "    memcpy(out, ip, (size_t)n);\n"
        "    return n;\n"
        "}\n\n");
}

/**
 * @brief Append the file-layer shim.
 *
 * `struct stat`, `off_t`, and NUL termination of paths all stay on the C side; extC only
 * sees scalars.
 *
 * @param a    Arena (unused here; kept to match the other emission entry points).
 * @param out  Generated C being written.
 */
void fileLayerEmitRuntime(Arena *a, Buf *out) {
    (void)a;
    /* One `bufPuts` string may not exceed the 4095 bytes C99 guarantees, so it is split. */
    bufPuts(out,
        "/* ---- File layer (the few things a minimal HTTP server needs): `struct stat`, `off_t`, NUL termination of paths\n"
        " * all stay on the C side -- extC only gets scalars. The reason is a lesson from a test: mirroring `struct rusage` as its first 5 fields\n"
        " * made `getrusage` write past the stack, giving SIGSEGV; `struct stat` is larger and more platform-dependent than that, so authors should not have to declare its layout. */\n"
        "#include <sys/stat.h>\n"
        "/* Do not include <unistd.h>: it collides with the program's own declarations of `read`/`write` (the long-standing `extern!` friction).\n"
        " * Declaring `close` ourselves in one line is enough. */\n"
        "extern int close(int);\n"
        "/* <sys/sendfile.h> is not included either: musl's copy pulls in <unistd.h>, which collides\n"
        " * with the program's own read/write declarations -- the very reason <unistd.h> is avoided.\n"
        " * <sys/types.h> is enough for the types, and this prototype matches glibc and musl. */\n"
        "#include <sys/types.h>\n"
        "extern ssize_t sendfile(int, int, off_t *, size_t);\n"
        "#include <fcntl.h>\n"
                "#include <time.h>\n"
        "int64_t extc_file_open(uint8_t *path, int64_t len, int64_t *out_size, int64_t *out_mtime,\n"
        "                       int64_t *out_isdir) {\n"
        "    char p[4096];   /* not PATH_MAX: it is not visible under `-std=c11` (needs POSIX feature macros), so define our own */\n"
        "    if (len <= 0 || len >= (int64_t)sizeof p || memchr(path, 0, (size_t)len)) return -1;\n"
        "    memcpy(p, path, (size_t)len);\n"
        "    p[len] = 0;\n"
        "    int fd = open(p, O_RDONLY);\n"
        "    if (fd < 0) { extc_ct_noteOpen(p, 0); return -1; }\n"
        "    extc_ct_checkOpen(p, 0);\n"
        "    struct stat st;\n"
        "    if (fstat(fd, &st) != 0) { close(fd); return -1; }\n"
        "    *out_size  = (int64_t)st.st_size;\n"
        "    *out_mtime = (int64_t)st.st_mtime;\n"
        "    *out_isdir = S_ISDIR(st.st_mode) ? 1 : 0;\n"
        "    return (int64_t)fd;\n"
        "}\n\n");
    bufPuts(out,
        "/* sendfile on a non-blocking socket: return how much **this call** sent (may be less than n, so the caller tops it up).\n"
        " * The offset comes from the caller, so Range and partial writes can resume. */\n"
        "int64_t extc_sendfile(int64_t out_fd, int64_t in_fd, int64_t off, int64_t n) {\n"
        "    off_t o = (off_t)off;\n"
        "    ssize_t r = sendfile((int)out_fd, (int)in_fd, &o, (size_t)n);\n"
        "    return (int64_t)r;\n"
        "}\n\n"
        "/* HTTP date: correctness is left to libc (`strftime`/`strptime` are battle-tested), extC only gets the length and the seconds. */\n"
        "int64_t extc_http_date(int64_t epoch, uint8_t *out) {\n"
        "    time_t t = (time_t)epoch;\n"
        "    struct tm tm;\n"
        "    if (!gmtime_r(&t, &tm)) return -1;\n"
        "    return (int64_t)strftime((char *)out, 64, \"%a, %d %b %Y %H:%M:%S GMT\", &tm);\n"
        "}\n\n"
        "int64_t extc_http_parse_date(uint8_t *s, int64_t len) {\n"
        "    char buf[64];\n"
        "    if (len <= 0 || len >= (int64_t)sizeof buf) return -1;\n"
        "    memcpy(buf, s, (size_t)len);\n"
        "    buf[len] = 0;\n"
        "    struct tm tm;\n"
        "    memset(&tm, 0, sizeof tm);\n"
        "    if (!strptime(buf, \"%a, %d %b %Y %H:%M:%S GMT\", &tm)) return -1;\n"
        "    return (int64_t)timegm(&tm);\n"
        "}\n\n"
        "int64_t extc_file_close(int64_t fd) { return (int64_t)close((int)fd); }\n"
        "/* Open with caller-chosen flags: `std::fs` needs O_WRONLY/O_CREAT/O_TRUNC/O_APPEND and a mode.\n"
        " * The path is copied and NUL-terminated here, so `open` is called from C code that already\n"
        " * includes <fcntl.h> and no extC-side prototype of `open` has to exist (glibc declares it\n"
        " * variadic, which a fixed-arity prototype would contradict). */\n"
        "int64_t extc_file_open_at(uint8_t *path, int64_t len, int64_t flags, int64_t mode) {\n"
        "    char p[4096];\n"
        "    if (len <= 0 || len >= (int64_t)sizeof p || memchr(path, 0, (size_t)len)) return -1;\n"
        "    memcpy(p, path, (size_t)len);\n"
        "    p[len] = 0;\n"
        "    extc_ct_checkOpen(p, (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0);\n"
        "    int64_t fd = (int64_t)open(p, (int)flags, (mode_t)mode);\n"
        "    if (fd < 0) extc_ct_noteOpen(p, (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0);\n"
        "    return fd;\n"
        "}\n"
        "/* The same for a NUL-terminated path: `strlen` stays on the C side, where a pointer is\n"
        " * a pointer and no extC view has to be built just to measure a string. */\n"
        "int64_t extc_file_open_cstr(uint8_t *path, int64_t flags, int64_t mode) {\n"
        "    extc_ct_checkOpen((const char *)path, (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0);\n"
        "    int64_t fd = (int64_t)open((const char *)path, (int)flags, (mode_t)mode);\n"
        "    if (fd < 0) extc_ct_noteOpen((const char *)path, (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0);\n"
        "    return fd;\n"
        "}\n");
}
