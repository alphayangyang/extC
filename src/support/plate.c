/**
 * @file plate.c
 * @brief Emit the bounded bulk-copy helper used by the heap module.
 */
#include "plate.h"

/**
 * @brief Emit the bulk-copy door (`extc_memCopy`): returns the number of bytes actually
 * copied, and `n <= 0` copies nothing.
 *
 * A `memmove` declaration would clash with `<string.h>` (the generated file includes it),
 * so it too has to leave through this integer door. It lives in the **plate runtime
 * block**: that block is triggered only by the plate's own declaration, so it cannot pull
 * along the artifacts of programs that declare the byte-search door only.
 *
 * @param a    Unused: the runtime is plain text and has no state that needs an arena.
 * @param out  Output buffer the generated code is appended to.
 */
void plateEmitMemCopy(Arena *a, Buf *out) {
    (void)a;
    /* The second item behind the same door: the **bulk copy**. A `memmove` declaration would
     * clash with `<string.h>` (the generated file includes it), so it too has to leave
     * through this door. It lives in the **plate runtime block** rather than the byte-search
     * block: that block's trigger is the declaration of `extern!("extc-mem")`, and every user
     * of `std::string` declares it, so adding anything there would change a large amount of
     * unrelated output; the plate's trigger is its own declaration, so anything added here
     * leaves other programs untouched. */
    bufPuts(out,
        "/* Bulk copy (`memmove` behind a door extC can declare). Returns how many bytes it copied;\n"
        " * `n <= 0` copies nothing. The plate\'s `copyIn`/`copyOut` want a **bulk** copy: a byte loop\n"
        " * would pay one bounds check per byte, which is the thing this door exists to avoid. */\n"
        /* **Not static**: its `extern!` declaration emits a non-static prototype (`extc_memEq`
         * is the same), and gcc reports "static declaration follows non-static declaration"
         * when the two sides disagree. */
        "int64_t extc_memCopy(uint8_t *dst, uint8_t *src, int64_t n) {\n"
        "    if (n <= 0) return 0;\n"
        "    memmove((void *)dst, (const void *)src, (size_t)n);\n"
        "    return n;\n"
        "}\n\n");
}
