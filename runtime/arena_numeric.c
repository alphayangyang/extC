/* Used only for the one to four numeric arrays at program entry.
 * Give large, simultaneously live arrays distinct backing allocations.
 * This exposes independence to C optimizers without qualifying user
 * references as restrict or assuming that later slices cannot alias. */
EXTC_ARENA_OPTIONAL static inline void *arena_numeric(Arena *a, size_t n, const char *file, int line) {
#if defined(UINTPTR_MAX)
    const size_t align = _Alignof(max_align_t), pad = 63 - 63 % align;
    if (pad && n >= 64 && n <= SIZE_MAX / 2) {
        unsigned char *p;
        if (n >= 64u * 1024u) {
            size_t capacity = (n + pad + align - 1) / align * align;
            Chunk *c = arena_chunk(a, capacity, file, line);
            c->h.used = capacity;
            p = (unsigned char *)(c + 1);
        } else {
            p = arena_new(a, n + pad, file, line);
        }
        /* Both slack and displacement are rounded down to the native
         * alignment, so shifting the payload cannot exceed the block. */
        size_t gap = (size_t)(-(uintptr_t)(void *)p) & 63u;
        return p + (gap - gap % align);
    }
#endif
    return arena_new(a, n, file, line);
}
