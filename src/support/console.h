#ifndef EXTC_CONSOLE_H
#define EXTC_CONSOLE_H
#include "base.h"

/* Legacy emitter only. MIR embeds stdlib/std/sys/console.h. */
static void emitConsoleRuntime(Buf *out) {
    bufPuts(out,
        "/* Buffered console output (ruling 90). The buffer lives in the runtime rather than\n"
        " * in the library so that the flush has a home the generator can call; the library\n"
        " * formats and calls `extc_cout_put`, which the C compiler inlines into it (same\n"
        " * translation unit, small body). */\n"
        "/* Thread-local, both of them: a task prints into its own buffer, and the thread\n"
        " * runtime flushes it before the thread ends; a shared buffer would interleave one\n"
        " * task's bytes with another's. */\n"
        "static _Thread_local uint8_t extc_cout_buf[1 << 18];\n"
        "static _Thread_local int64_t extc_cout_len = 0;\n"
        /* Prototypes ahead of the definitions: these two have external linkage on purpose (the
         * library reaches them through `extern!`, so they cannot be `static`), and clang asks for a
         * declaration in view before the definition (`-Wmissing-prototypes`). */
        "void extc_cout_flush(void);\n"
        "void extc_cout_put(uint8_t *p, int64_t n);\n"
        "void extc_cout_f64(double v);\n"
        "void extc_cout_flush(void) {\n"
        "    if (extc_cout_len <= 0) return;\n"
        "    /* Through stdio: `unistd.h` cannot be included here (the library declares\n"
        "     * `read`/`write` with its own prototypes, and the two clash). stdio also keeps\n"
        "     * the order with the deprecated print path and flushes at exit by itself. */\n"
        "    fwrite(extc_cout_buf, 1, (size_t)extc_cout_len, stdout);\n"
        "    /* `fwrite` alone only fills stdio's own buffer, which stays invisible while stdout is\n"
        "     * a file or a pipe (fully buffered) until the process exits: a program that prints,\n"
        "     * calls `io::flushCout` and then keeps running would show nothing to a reader. */\n"
        "    fflush(stdout);\n"
        "    extc_cout_len = 0;\n"
        "}\n"
        "void extc_cout_put(uint8_t *p, int64_t n) {\n"
        "    if (n <= 0) return;\n"
        "    /* A single write **larger than the whole buffer** goes straight out, after the buffer\n"
        "     * is drained so the order is kept. Without this the memcpy below runs past the end of\n"
        "     * `extc_cout_buf`: `io::cout << <300 KB slice>` aborts with glibc's\n"
        "     * \"buffer overflow detected\" (ASan reports a global-buffer-overflow WRITE of the\n"
        "     * whole length). Flushing only when the buffer is *nearly* full does nothing for a\n"
        "     * write bigger than the buffer itself; this branch takes a single write of a whole\n"
        "     * buffer (256 KiB) or more. */\n"
        "    if (n >= (int64_t)sizeof extc_cout_buf) {\n"
        "        extc_cout_flush();\n"
        "        fwrite(p, 1, (size_t)n, stdout);\n"
        "        fflush(stdout);\n"
        "        return;\n"
        "    }\n"
        "    if (extc_cout_len + n > (int64_t)sizeof extc_cout_buf) extc_cout_flush();\n"
        "    memcpy(extc_cout_buf + extc_cout_len, p, (size_t)n);\n"
        "    extc_cout_len += n;\n"
        "}\n"
        /* A `printf` stand-in: it **appends the formatted result to the same cout buffer**, so built-in
         * `print`/`println`, descriptor printing and `io::cout` have one output path and one buffer, and
         * mixed writes are ordered by construction (no `fflush` needed). extC itself has no variadics,
         * but the generated C can: this is purely an internal detail of the compiler. */
        "void extc_printf(const char *fmt, ...) {\n"
        "    char b[256];\n"
        "    va_list ap;\n"
        "    int n;\n"
        "    va_start(ap, fmt);\n"
        "    n = vsnprintf(b, sizeof b, fmt, ap);\n"
        "    va_end(ap);\n"
        "    if (n <= 0) return;\n"
        "    if ((size_t)n > sizeof b - 1) n = (int)(sizeof b - 1);\n"
        "    extc_cout_put((uint8_t *)b, (int64_t)n);\n"
        "}\n");
}
#endif
