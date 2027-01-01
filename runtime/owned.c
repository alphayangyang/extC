/* Physical allocations can outlive the stack frame that created them on a
 * trap. Link the allocation itself, never a stack Arena or a user hook.
 * Workers share the list because a result can change owners at join. */
#ifndef EXTC_RT_STORAGE
#include "storage.c"
#endif
#include <stddef.h>
#include <stdatomic.h>
typedef union ExtcBlock ExtcBlock;
union ExtcBlock {
    max_align_t alignment;
    struct {
        ExtcBlock *next, **back;
        void (*dispose)(void *);
    } h;
};
typedef struct {
    ExtcBlock *head;
#ifdef EXTC_MIR_HANDLE_CACHE
    void *gcSpare;
#endif
#ifdef EXTC_MIR_ROOT_CACHE
    void *rootSpare;
    size_t rootBytes;
#endif
    struct ExtcMapping *mappings;
#ifdef EXTC_STORAGE_EVENTS
    struct ExtcEndpoint *endpoints[257];
#endif
    _Atomic(int64_t) payloads;
    atomic_flag guard;
} ExtcStorage;
#ifdef EXTC_STORAGE_EVENTS
static ExtcStorage extc_library_storage = {.guard = ATOMIC_FLAG_INIT};
static EXTC_RT_LOCAL ExtcStorage *extc_storage = &extc_library_storage;
#else
static EXTC_RT_LOCAL ExtcStorage *extc_storage;
#endif

static inline void extc_lock_storage(void) {
#ifdef EXTC_STORAGE_THREADS
    while (atomic_flag_test_and_set_explicit(&extc_storage->guard, memory_order_acquire)) { }
#endif
}
static inline void extc_unlock_storage(void) {
#ifdef EXTC_STORAGE_THREADS
    atomic_flag_clear_explicit(&extc_storage->guard, memory_order_release);
#endif
}

static inline void *extc_owned(size_t count, size_t size, bool zero) {
    if (count && size > (SIZE_MAX - sizeof(ExtcBlock)) / count) return NULL;
    size_t bytes = sizeof(ExtcBlock) + count * size;
    ExtcBlock *b = zero ? extc_rt_calloc(1, bytes) : extc_rt_malloc(bytes);
    if (!b) return NULL;
    b->h.dispose = NULL;
    b->h.back = NULL;
    if (extc_storage) {
        extc_lock_storage();
        b->h.back = &extc_storage->head;
        b->h.next = extc_storage->head;
        if (b->h.next) b->h.next->h.back = &b->h.next;
        extc_storage->head = b;
        extc_unlock_storage();
    }
    return b + 1;
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static inline void extc_on_discard(void *p, void (*dispose)(void *)) {
    ((ExtcBlock *)p - 1)->h.dispose = dispose;
}
static inline void extc_disown(void *p) {
    if (!p) return;
    ExtcBlock *b = (ExtcBlock *)p - 1;
    if (extc_storage) {
        extc_lock_storage();
        if (b->h.back) {
            *b->h.back = b->h.next;
            if (b->h.next) b->h.next->h.back = b->h.back;
        }
        extc_unlock_storage();
    }
    extc_rt_free(b);
}

/* All nurseries are joined. Only runtime-native finalizers are safe here. */
static inline void extc_discard(ExtcStorage *storage) {
#ifdef EXTC_MIR_HANDLE_CACHE
    storage->gcSpare = NULL;
#endif
#ifdef EXTC_MIR_ROOT_CACHE
    storage->rootSpare = NULL;
#endif
    while (storage->head) {
        ExtcBlock *b = storage->head;
        storage->head = b->h.next;
        if (b->h.dispose) b->h.dispose(b + 1);
        extc_rt_free(b);
    }
}
