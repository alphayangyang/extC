/* A short reader pins one cohort, validates the full generation and
 * copies without suspension. A snapshot holds a separate reference. */
#include <stdatomic.h>
#ifndef EXTC_ASYNC_RETIRE
#define EXTC_ASYNC_RETIRE 1
#endif
typedef struct {
    _Atomic size_t refs;
    int64_t count;
    size_t width;
    unsigned char data[];
} Snapshot;
typedef struct {
    Live link;
    ExtcMutex mutex;
    _Atomic(Snapshot *) current;
    _Atomic int64_t generation;
    _Atomic size_t readers[2];
    Snapshot *retired;
    unsigned cohort;
} Shared;

static inline Snapshot *snapshot_new(const void *p, int64_t n, size_t width, const char *file, int line) {
    if (n < 0 || !width || (uint64_t)n > (SIZE_MAX - sizeof(Snapshot)) / width)
        trap_text(file, line, "snapshot size overflow");
    size_t bytes = (size_t)n * width;
    Snapshot *s = extc_owned(1, sizeof *s + bytes, false);
    if (!s) trap_text(file, line, "out of memory");
    atomic_init(&s->refs, 1);
    s->count = n;
    s->width = width;
    if (bytes) memcpy(s->data, p, bytes);
    return s;
}
static inline Snapshot *snapshot_retain(Snapshot *s) {
    if (atomic_fetch_add_explicit(&s->refs, 1, memory_order_relaxed) == SIZE_MAX) abort();
    return s;
}
static inline void snapshot_release(Snapshot *s) {
    if (s && atomic_fetch_sub_explicit(&s->refs, 1, memory_order_acq_rel) == 1) extc_disown(s);
}
static void shared_discard(void *p) { extc_mutex_destroy(&((Shared *)p)->mutex); }
/* Under the writer lock, or after the last join. Drain before reusing
 * the cohort: a reader can see the new pointer before generation changes.
 * At most one old publication is retained per cell, independent of writers. */
static inline void shared_drain(Shared *c) {
    if (!c->retired) return;
    while (atomic_load(&c->readers[c->cohort])) extc_thread_yield();
    snapshot_release(c->retired);
    c->retired = NULL;
}
static inline void shared_drop(Live *link) {
    Shared *c = (Shared *)link;
    shared_drain(c);
    snapshot_release(c->current);
    shared_discard(c);
    extc_disown(c);
}
static inline uint8_t *shared_new(Arena *a, size_t width, const char *file, int line) {
    Snapshot *empty = snapshot_new(NULL, 0, width, file, line);
    Shared *c = extc_owned(1, sizeof *c, true);
    if (!c || extc_mutex_init(&c->mutex)) {
        extc_disown(c);
        snapshot_release(empty);
        trap_text(file, line, "could not initialize shared cell");
    }
    extc_on_discard(c, shared_discard);
    atomic_init(&c->current, empty);
    atomic_init(&c->generation, 0);
    atomic_init(&c->readers[0], 0);
    atomic_init(&c->readers[1], 0);
    link_live(&a->live, &c->link, shared_drop);
    return (uint8_t *)c;
}
static inline void shared_install(Shared *c, Snapshot *next, const char *file, int line) {
    if (!next) trap_text(file, line, "cannot adopt a released snapshot");
    extc_mutex_lock(&c->mutex);
    int64_t g = atomic_load(&c->generation);
    if (g == INT64_MAX) {
        extc_mutex_unlock(&c->mutex);
        snapshot_release(next);
        trap_text(file, line, "generation overflow");
    }
    shared_drain(c);
    Snapshot *old = atomic_exchange(&c->current, next);
    atomic_store(&c->generation, g + 1);
    if (EXTC_ASYNC_RETIRE && atomic_load(&c->readers[g & 1])) {
        c->cohort = (unsigned)(g & 1);
        c->retired = old;
        old = NULL;
    } else {
        while (atomic_load(&c->readers[g & 1])) extc_thread_yield();
    }
    extc_mutex_unlock(&c->mutex);
    snapshot_release(old);
}
static inline void shared_publish(Shared *c, const void *p, int64_t n, size_t width,
                                  const char *file, int line) {
    shared_install(c, snapshot_new(p, n, width, file, line), file, line);
}
static inline Snapshot *shared_begin_read(Shared *c, _Atomic size_t **held) {
    for (;;) {
        int64_t g = atomic_load(&c->generation);
        _Atomic size_t *count = &c->readers[g & 1];
        if (atomic_fetch_add(count, 1) == SIZE_MAX) abort();
        if (atomic_load(&c->generation) != g) {
            atomic_fetch_sub(count, 1);
            continue;
        }
        *held = count;
        return atomic_load(&c->current);
    }
}
static inline void snapshot_at_unchecked(Snapshot *s, int64_t k, void *out) {
    memcpy(out, s->data + (size_t)k * s->width, s->width);
}
static inline void shared_read_unchecked(Shared *c, int64_t k, void *out) {
    _Atomic size_t *held;
    Snapshot *s = shared_begin_read(c, &held);
    snapshot_at_unchecked(s, k, out);
    atomic_fetch_sub(held, 1);
}
static inline void shared_read(Shared *c, int64_t k, void *out, const char *file, int line) {
    _Atomic size_t *held;
    Snapshot *s = shared_begin_read(c, &held);
    int valid = (uint64_t)k < (uint64_t)s->count;
    if (valid) snapshot_at_unchecked(s, k, out);
    atomic_fetch_sub(held, 1);
    if (!valid) trap_text(file, line, "shared index out of range");
}
static inline Snapshot *shared_snapshot(Shared *c) {
    extc_mutex_lock(&c->mutex);
    Snapshot *s = snapshot_retain(c->current);
    extc_mutex_unlock(&c->mutex);
    return s;
}
static inline int64_t shared_generation(Shared *c) {
    extc_mutex_lock(&c->mutex);
    int64_t n = c->generation;
    extc_mutex_unlock(&c->mutex);
    return n;
}
static inline void snapshot_at(Snapshot *s, int64_t k, void *out, const char *file, int line) {
    if ((uint64_t)k >= (uint64_t)s->count) trap_text(file, line, "snapshot index out of range");
    snapshot_at_unchecked(s, k, out);
}
