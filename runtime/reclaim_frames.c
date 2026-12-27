/* Roots are addresses in live MIR activations, shared by both collectors. */
struct GcFrame {
    GcFrame *prev;
    GcRoots roots;
};

#if defined(__GNUC__) || defined(__clang__)
#define GC_OPTIONAL __attribute__((unused))
#else
#define GC_OPTIONAL
#endif

#ifdef EXTC_MIR_RETAIN_ROOTS
/* Keep at most one idle block per serial invocation. A pending scan
 * pins its block and makes it ineligible for reuse on return. */
static inline void *gc_keeper_new(size_t bytes) {
#ifdef EXTC_MIR_ROOT_CACHE
    if (extc_storage && extc_storage->rootSpare && extc_storage->rootBytes == bytes) {
        void *p = extc_storage->rootSpare;
        extc_storage->rootSpare = NULL;
        return memset(p, 0, bytes);
    }
#endif
    void *block = extc_owned(1, bytes, false);
    if (!block) trap_text("<mir-gc>", 0, "root storage allocation failed");
    return memset(block, 0, bytes);
}

static inline void gc_keeper_return(size_t *refs, size_t bytes) {
#ifdef EXTC_MIR_ROOT_CACHE
    if (*refs == 1 && extc_storage && !extc_storage->rootSpare) {
        extc_storage->rootSpare = refs;
        extc_storage->rootBytes = bytes;
        return;
    }
#else
    (void)bytes;
#endif
    if (!--*refs) extc_disown(refs);
}

/* refs is the first member of the generated allocation. */
static inline void gc_keeper_drop(size_t *refs) {
    if (refs && !--*refs) extc_disown(refs);
}
#endif
#ifdef EXTC_MIR_FRAME_TAILS
typedef struct GcTail {
    struct GcTail *next;
    size_t index, count, offset;
#ifdef EXTC_MIR_RETAIN_ROOTS
    size_t *keeper;
#endif
    GcRoot slots[];
} GcTail;

static inline void gc_tail_drop(GcTail **head) {
    GcTail *t = *head;
    *head = t->next;
#ifdef EXTC_MIR_RETAIN_ROOTS
    gc_keeper_drop(t->keeper);
#endif
    extc_disown(t);
}
#endif

/* Each nonempty table is a distinct live C array. Aliased Arena
 * arguments at this call see that same table already on top. */
static inline GC_OPTIONAL void gc_push(Arena **homes, GcFrame *frames, size_t n, GcRoots roots) {
    /* An empty frame still identifies a forwarded Arena for scheduling. */
    for (size_t k = 0; k < n; ++k) {
        GcFrame *prev = homes[k]->caller;
        if (prev && prev->roots.slots == roots.slots) continue;
        frames[k] = (GcFrame){prev, roots};
        homes[k]->caller = &frames[k];
    }
}

#ifdef EXTC_MIR_FRAME_SEEDS
static void gc_leave_frame(Arena *home, GcFrame *frame);
#endif
static inline GC_OPTIONAL void gc_pop(Arena **homes, GcFrame *frames, size_t n) {
    while (n) {
        --n;
        if (homes[n]->caller != &frames[n]) continue;
#ifdef EXTC_MIR_FRAME_SEEDS
        gc_leave_frame(homes[n], &frames[n]);
#endif
        homes[n]->caller = frames[n].prev;
    }
}
