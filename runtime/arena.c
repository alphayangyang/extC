/* Included after the feature-specific Arena and trap declarations. The
 * cache belongs to one synchronous invocation, never to another thread. */
#include <stddef.h>
#ifndef EXTC_FREESTANDING
#include <stdlib.h>
#include <string.h>
#endif

#ifndef EXTC_ARENA_SPARE_MAX
#define EXTC_ARENA_SPARE_MAX (1u << 20)
#endif

union Chunk {
    max_align_t alignment;
    struct {
        Chunk *prev;
        size_t capacity, used;
        bool fresh;
    } h;
};

/* A collector can own every allocation. An unconditional trap can also
 * leave the activation without a normal Arena exit. */
#if defined(__GNUC__) || defined(__clang__)
#define EXTC_ARENA_OPTIONAL __attribute__((unused))
#else
#define EXTC_ARENA_OPTIONAL
#endif
/* A fresh block is tracked by both this Arena and the invocation's
 * cleanup list. capacity is aligned and includes the entire payload. */
static inline Chunk *arena_chunk(Arena *a, size_t capacity, const char *file, int line) {
    if (capacity > SIZE_MAX - sizeof(Chunk))
        trap_text(file, line, "invalid allocation size");
    Chunk *c = extc_owned(1, sizeof(Chunk) + capacity, true);
    if (!c) trap_text(file, line, "out of memory");
    c->h.prev = a->head;
    c->h.capacity = capacity;
    c->h.fresh = true;
    a->head = c;
    return c;
}

EXTC_ARENA_OPTIONAL static inline void *arena_new(Arena *a, size_t size, const char *file, int line) {
    const size_t align = _Alignof(max_align_t);
    if (size > SIZE_MAX - sizeof(Chunk) - align)
        trap_text(file, line, "invalid allocation size");
    if (!size) size = 1;
    size_t n = (size + align - 1) / align * align;
    Chunk *c = a->head;
    if (!c && a->cache && *a->cache && (*a->cache)->h.capacity >= n) {
        c = a->head = *a->cache;
        *a->cache = NULL;
        /* Every issued allocation consumes at least one aligned slot.
         * Only a complete zero restoration can return an empty chunk. */
        c->h.fresh = c->h.used == 0;
        c->h.used = 0;
    }
    if (!c || c->h.capacity - c->h.used < n) {
        size_t cap = n < 64 ? 64 : n;
        if (c && c->h.capacity < (1u << 20) && cap < c->h.capacity * 2)
            cap = c->h.capacity * 2;
        c = arena_chunk(a, cap, file, line);
    }
    /* Check the byte range before clearing reused storage. This also makes
     * the extent visible to GCC when it inlines several different sizes. */
    if (!c->h.fresh && (c->h.used > c->h.capacity || size > c->h.capacity - c->h.used))
        trap_text(file, line, "invalid arena extent");
    unsigned char *p = (unsigned char *)(c + 1) + c->h.used;
    c->h.used += n;
    if (!c->h.fresh) memset(p, 0, size);
    return p;
}

/* The compiler has an exact list of writes to a dead array and restores
 * those bytes immediately after this succeeds, without any intervening
 * call or check. Only one allocation may occupy the chunk. The unused
 * tail (including padding) must be pristine as well: a later request may
 * be larger or have a different element type. */
EXTC_ARENA_OPTIONAL static inline bool arena_restore(Arena *a, const void *base, size_t bytes) {
    Chunk *c = a->head;
    if (!c || c->h.capacity > EXTC_ARENA_SPARE_MAX || base != (void *)(c + 1) ||
        bytes > c->h.used || c->h.used - bytes >= _Alignof(max_align_t) ||
        (!c->h.fresh && bytes != c->h.capacity)) return false;
    c->h.used = 0;
    return true;
}

/* The caller has already drained frames, releases and weak holds. Keep at
 * most one bounded chunk, preferring the largest eligible block. */
static inline void arena_release_chunks(Arena *a) {
    while (a->head) {
        Chunk *c = a->head;
        a->head = c->h.prev;
        if (a->cache && c->h.capacity <= EXTC_ARENA_SPARE_MAX &&
            (!*a->cache || c->h.capacity > (*a->cache)->h.capacity)) {
            extc_disown(*a->cache);
            c->h.prev = NULL;
            *a->cache = c;
        } else extc_disown(c);
    }
}
