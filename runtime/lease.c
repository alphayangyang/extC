#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
/* Only the token survives the allocation. Reuse the record, never the stamp.
 * The storage descriptor and its logical contents have different versions. */
typedef struct Lease Lease;
struct Lease {
    Lease *next;
    const void *base;
    uint64_t storage, contents;
    size_t type, width, length, high;
    unsigned char *active;
    void (*drop)(void *);
};
typedef struct {
    atomic_flag lock;
    Lease *retired, *buckets[1024];
} LeaseTable;

static LeaseTable lease_default = {.lock = ATOMIC_FLAG_INIT};
static _Thread_local LeaseTable *leases = &lease_default;

/* After the final join only metadata is ours. Foreign payloads have
 * separate owners and must never be freed by the generation registry. */
static inline __attribute__((unused)) void lease_destroy(LeaseTable *table) {
    for (size_t i = 0; i <= 1024; ++i) {
        Lease *l = i == 1024 ? table->retired : table->buckets[i];
        while (l) {
            Lease *next = l->next;
            free(l->active);
            free(l);
            l = next;
        }
    }
}

static inline Lease **lease_find(const void *p) {
    while (atomic_flag_test_and_set_explicit(&leases->lock, memory_order_acquire)) {}
    uintptr_t key = (uintptr_t)p;
    Lease **q = &leases->buckets[((key >> 4) ^ (key >> 16) ^ (key >> 25)) & 1023u];
    while (*q && (*q)->base != p) q = &(*q)->next;
    return q;
}
static inline void lease_unlock(void) {
    atomic_flag_clear_explicit(&leases->lock, memory_order_release);
}
static inline void lease_begin(const void *p) {
    if (!p) return;
    Lease **q = lease_find(p);
    if (*q) abort(); /* the provider promised an independent allocation */
    Lease *l = leases->retired;
    if (l) leases->retired = l->next;
    else l = calloc(1, sizeof *l);
    if (!l) abort();
    l->next = NULL;
    l->base = p;
    *q = l;
    lease_unlock();
}
static inline uint64_t *lease_epoch(const void *p, bool typed) {
    if (!p) return NULL;
    Lease *l = *lease_find(p);
    uint64_t *version = l ? (typed ? &l->contents : &l->storage) : NULL;
    lease_unlock();
    return version;
}
/* Install one typed layout for the allocation. Only occupied slots may
 * be read or retired, even if the payload is reused without zeroing. */
static inline __attribute__((unused)) Lease *lease_slots(void *base, size_t n, size_t width, size_t type, void (*drop)(void *)) {
    if (!base) return NULL;
    Lease *l = *lease_find(base);
    lease_unlock();
    if (!l || (l->width && (l->type != type || l->width != width))) return NULL;
    if (l->length < n) {
        size_t old = l->length / 8 + !!(l->length % 8);
        size_t bytes = n / 8 + !!(n % 8);
        unsigned char *p = realloc(l->active, bytes);
        if (!p) abort();
        if (bytes != old) memset(p + old, 0, bytes - old);
        l->active = p;
        l->length = n;
    }
    l->type = type;
    l->width = width;
    l->drop = drop;
    return l;
}
static inline bool slot_test(Lease *l, size_t k) {
    return k < l->high && (l->active[k / 8] & (1u << (k % 8)));
}
static inline size_t slot_index(Lease *l, const void *p) {
    if (!l || !l->width) abort();
    uintptr_t off = (uintptr_t)p - (uintptr_t)l->base;
    size_t k = off / l->width;
    if (off % l->width || k >= l->length) abort();
    return k;
}
static inline __attribute__((unused)) bool slot_live(Lease *l, const void *p) {
    return l && slot_test(l, slot_index(l, p));
}
static inline __attribute__((unused)) void slot_activate(Lease *l, const void *p) {
    size_t k = slot_index(l, p);
    l->active[k / 8] |= 1u << (k % 8);
    if (l->high <= k) l->high = k + 1;
}
static inline void slot_end(Lease *l, size_t k, bool retire) {
    if (!slot_test(l, k)) return;
    l->active[k / 8] &= ~(1u << (k % 8));
    while (l->high && !slot_test(l, l->high - 1)) --l->high;
    if (retire && l->drop) l->drop((unsigned char *)l->base + k * l->width);
}
static inline __attribute__((unused)) void slot_clear(Lease *l, const void *p, uint64_t lo, uint64_t hi, uint64_t length) {
    if (hi > length) hi = length;
    if (!l || lo >= hi) return;
    size_t off = slot_index(l, p);
    size_t end = off + (size_t)hi;
    if (end > l->high) end = l->high;
    while (end > off + lo) slot_end(l, --end, true);
}
static inline void lease_end(const void *p) {
    if (!p) return;
    Lease **q = lease_find(p);
    Lease *l = *q;
    if (l) {
        *q = l->next;
        if (l->storage == UINT64_MAX || l->contents == UINT64_MAX) abort();
        ++l->storage;
        ++l->contents;
        lease_unlock();
        /* Run user cleanup with no registry lock held. It can retire
         * other allocations and may re-enter the same provider. */
        while (l->high) slot_end(l, l->high - 1, true);
        free(l->active);
        l->active = NULL;
        l->length = l->width = 0;
        l->base = NULL;
        while (atomic_flag_test_and_set_explicit(&leases->lock, memory_order_acquire)) {}
        l->next = leases->retired;
        leases->retired = l;
    }
    lease_unlock();
}
