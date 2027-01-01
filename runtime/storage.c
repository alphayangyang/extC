/* C target storage contract. A successful acquisition is a distinct,
 * writable, stable range for the given size and alignment. The same pair
 * is returned on release, including when a task transfers its result.
 * Providers must not reenter extC while serving an allocation. */
#ifndef EXTC_RT_STORAGE
#define EXTC_RT_STORAGE
#include <stddef.h>
#include <stdint.h>

#ifdef EXTC_FREESTANDING
#define EXTC_RT_LOCAL
#else
#define EXTC_RT_LOCAL _Thread_local
#endif

#ifdef EXTC_CUSTOM_STORAGE
extern void *extc_storage_acquire(size_t bytes, size_t alignment);
extern void extc_storage_release(void *p, size_t bytes, size_t alignment);

/* Keep size only for variable-size, unsized-free callers. Slabs have a
 * statically known size and alignment and pay no prefix or padding. */
typedef union {
    size_t bytes;
    max_align_t alignment;
} ExtcStorageSize;

static inline void *extc_block_acquire(size_t alignment, size_t bytes) {
    if (!bytes || !alignment || (alignment & (alignment - 1))) return NULL;
    void *p = extc_storage_acquire(bytes, alignment);
    if (p && ((uintptr_t)p & (alignment - 1))) {
        extc_storage_release(p, bytes, alignment);
        return NULL;
    }
    return p;
}
static inline void *extc_block_alloc(size_t bytes) {
    if (bytes > SIZE_MAX - sizeof(ExtcStorageSize)) return NULL;
    size_t total = sizeof(ExtcStorageSize) + bytes;
    ExtcStorageSize *block = extc_block_acquire(_Alignof(ExtcStorageSize), total);
    if (!block) return NULL;
    block->bytes = total;
    return block + 1;
}
static inline void extc_block_free(void *p) {
    if (p) {
        ExtcStorageSize *block = (ExtcStorageSize *)p - 1;
        extc_storage_release(block, block->bytes, _Alignof(ExtcStorageSize));
    }
}
static inline void *extc_block_zero(size_t count, size_t size) {
    if (count && size > SIZE_MAX / count) return NULL;
    size_t bytes = count * size;
    unsigned char *p = extc_block_alloc(bytes);
    if (p) for (size_t i = 0; i < bytes; ++i) p[i] = 0;
    return p;
}
static inline void *extc_block_resize(void *p, size_t bytes) {
    if (!p) return extc_block_alloc(bytes);
    const ExtcStorageSize *block = (ExtcStorageSize *)p - 1;
    size_t prior = block->bytes - sizeof(*block);
    if (prior == bytes) return p;
    unsigned char *q = extc_block_alloc(bytes);
    if (!q) return NULL;
    size_t n = prior < bytes ? prior : bytes;
    for (size_t i = 0; i < n; ++i) q[i] = ((const unsigned char *)p)[i];
    extc_block_free(p);
    return q;
}
#define extc_rt_malloc extc_block_alloc
#define extc_rt_calloc extc_block_zero
#define extc_rt_realloc extc_block_resize
#define extc_rt_free extc_block_free
#define extc_rt_aligned_alloc extc_block_acquire
#define extc_rt_aligned_free extc_storage_release
#else
#define extc_rt_malloc malloc
#define extc_rt_calloc calloc
#define extc_rt_realloc realloc
#define extc_rt_free free
#ifdef _WIN32
#include <malloc.h>
#define extc_rt_aligned_alloc(alignment, bytes) _aligned_malloc((bytes), (alignment))
#define extc_rt_aligned_free(p, bytes, alignment) _aligned_free(p)
#else
#define extc_rt_aligned_alloc aligned_alloc
#define extc_rt_aligned_free(p, bytes, alignment) free(p)
#endif
#endif
#endif
