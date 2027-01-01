
/* ---- buffer substrate (std::data::buf) [rt:buf] ----
 *
 * A buffer keeps ONE reservation of address space, 2 MiB aligned, inside a shared arena of
 * buddy-allocated 2 MiB quanta. Commit a block when the pool hands it out. Growing inside the
 * reservation therefore costs one first-touch fault per page written and copies nothing; a kind
 * that runs out of its reservation asks for a bigger one and moves once.
 *
 * Why these three entry points belong to the compiler and not to extC: aligning a range up to
 * 2 MiB, requesting large pages, and folding an interior address back to its page need
 * pointer arithmetic and integer-to-pointer conversion, both of which the language refuses.
 * Every policy question -- how much to reserve, when to grow, when to move, how long the buffer
 * is -- stays in stdlib/std/data/buf.extc.
 */
#ifndef EXTC_BUF_HUGE
#define EXTC_BUF_HUGE ((size_t)2097152)   /* the alignment, and the huge-page quantum madvise promotes */
#endif
#ifndef EXTC_BUF_QSHIFT
#define EXTC_BUF_QSHIFT 21                 /* 2 MiB quanta: every carved range is aligned for huge pages */
#endif
#ifndef EXTC_BUF_ORD
#define EXTC_BUF_ORD 15                    /* 32768 quanta = 64 GiB of address space per arena */
#endif
#ifndef EXTC_BUF_ARENAS
#define EXTC_BUF_ARENAS 8                  /* 512 GiB in total, created lazily one arena at a time */
#endif
#ifndef EXTC_BUF_HUGE_MIN
#define EXTC_BUF_HUGE_MIN ((size_t)4194304) /* only a range this large is advised huge: below it the tail page wastes RSS for too little gain (on the reclamation side, advising every range costs 5.7 -> 7.4 MB of RSS) */
#endif
#ifndef EXTC_BUF_MAG_KEEP
#define EXTC_BUF_MAG_KEEP 32                /* order-0 blocks kept warm for a churn of small buffers: 32 x 2 MiB of address space, and no page is resident in a block nobody writes */
#endif

#ifndef EXTC_BUF_SMALL_MAX
#define EXTC_BUF_SMALL_MAX ((size_t)65536)   /* a payload this small is served as a slot, not as a range: it is dense when many are alive */
#endif
#define EXTC_BUF_SMALL_LG0 4               /* smallest slot class: 16 bytes */
#define EXTC_BUF_SMALL_NLG 13              /* classes 16 B .. 64 KiB, one power of two each */
#define EXTC_BUF_SMALL_HDR ((size_t)64)    /* the header a quantum carved for slots keeps for itself */

#ifndef EXTC_BUF_MT
#define EXTC_BUF_MT 1                    /* 1 when the unit can start threads (par): the emitter defines it, so a single-threaded program pays no atomic on reserve/release */
#endif
#include <stdlib.h>
#include <stdint.h>
/* Also embedded by Legacy and included directly by standalone probes. */
#ifndef EXTC_RT_STORAGE
#define extc_rt_malloc malloc
#define extc_rt_calloc calloc
#define extc_rt_free free
#endif
#ifndef EXTC_VM_H
#include "platform/memory.h"
#endif

typedef struct ExtcBufArena {
    char *mapping, *base;
    int32_t  fl[EXTC_BUF_ORD + 1];   /* free list per order: the quantum index of the head */
    int32_t *nextQ;                  /* next block in the same free list, per quantum */
    int32_t *prevQ;                  /* previous block in the same free list; -1 at the head */
    uint8_t *startQ;                 /* per quantum: 1 = this quantum begins a block, interior stays 0 */
    uint8_t *ordQ;                   /* per block start: bit 7 = free, low bits = the order */
    int32_t  mag0;                   /* recycled order-0 blocks, linked through nextQ: a churn of small buffers must not pay a 15-level split and merge per buffer */
    uint8_t *smlq;                   /* per quantum: the slot class it is subdivided into (log2), 0 when it is an ordinary range */
    int32_t  smlHead[EXTC_BUF_SMALL_NLG];   /* per class: the quantum that still has a free slot, linked through the header next field */
    char    *smlWarm[EXTC_BUF_SMALL_NLG];   /* per class: one empty quantum kept warm, so a churn of small buffers reuses its first pages instead of carving, formatting and merging a quantum per object */
} ExtcBufArena;
/* Keep the original base for release, even on platforms that cannot
 * unmap the prefix before a manually aligned address. */
typedef struct ExtcDirect {
    struct ExtcDirect *next;
    void *mapping, *data;
    size_t bytes;
} ExtcDirect;

typedef struct {
    ExtcBufArena arenas[EXTC_BUF_ARENAS];
    ExtcDirect *direct;
    int count, warm;
#if EXTC_BUF_MT
    int lock;
#else
    uint8_t *last;
    long long lastSpan;
#endif
    long long live, calls, fails;
    size_t page;
} ExtcBufPool;

static ExtcBufPool extc_buf_default;
static _Thread_local ExtcBufPool *extc_pool = &extc_buf_default;

EXTC_VM_INLINE void extc_pool_destroy(ExtcBufPool *pool) {
    size_t q = (size_t)1 << EXTC_BUF_QSHIFT;
    while (pool->direct) {
        ExtcDirect *d = pool->direct;
        pool->direct = d->next;
        extc_vm_release(d->mapping, d->bytes + q);
        extc_rt_free(d);
    }
    while (pool->count) {
        ExtcBufArena *a = &pool->arenas[--pool->count];
        extc_vm_release(a->mapping, (q << EXTC_BUF_ORD) + q);
        extc_rt_free(a->nextQ);
        extc_rt_free(a->prevQ);
        extc_rt_free(a->startQ);
        extc_rt_free(a->ordQ);
        extc_rt_free(a->smlq);
    }
    *pool = (ExtcBufPool){0};
}

__attribute__((unused)) static void extc_buf_lockAcq(void) {
#if EXTC_BUF_MT
    while (__atomic_exchange_n(&extc_pool->lock, 1, __ATOMIC_ACQUIRE)) { }
#endif
}
__attribute__((unused)) static void extc_buf_lockRel(void) {
#if EXTC_BUF_MT
    __atomic_store_n(&extc_pool->lock, 0, __ATOMIC_RELEASE);
#endif
}

/* The free lists are doubly linked, and a block start is one bit in `startQ`, so both halves of
 * an allocation are O(1) in the size of the arena: the twin leaves its list by a pointer splice,
 * and a split writes two marks instead of marking every quantum of the block as interior. The
 * first version scanned the list and painted the interior, which cost 0.76 s for the 100k
 * short-lived buffers of a streaming workload -- three orders of magnitude over the 7 ns a carve was
 * accounted for, and invisible on any workload whose buffers grow instead of churning. */
__attribute__((unused)) static void extc_buf_flPush(ExtcBufArena *a, int32_t b, int k) {
    a->nextQ[b] = a->fl[k];
    a->prevQ[b] = -1;
    if (a->fl[k] >= 0) a->prevQ[a->fl[k]] = b;
    a->fl[k] = b;
}
__attribute__((unused)) static void extc_buf_flPop(ExtcBufArena *a, int32_t b, int k) {
    int32_t prv = a->prevQ[b], nxt = a->nextQ[b];
    if (prv < 0) a->fl[k] = nxt; else a->nextQ[prv] = nxt;
    if (nxt >= 0) a->prevQ[nxt] = prv;
    a->prevQ[b] = -1;
    a->nextQ[b] = -1;
}

__attribute__((unused)) static int extc_buf_arenaNew(void) {
    size_t q = (size_t)1 << EXTC_BUF_QSHIFT;
    size_t span = ((size_t)1 << EXTC_BUF_ORD) << EXTC_BUF_QSHIFT;
    uint8_t *raw;
    char *base;
    ExtcBufArena *a;
    if (extc_pool->count >= EXTC_BUF_ARENAS) return 0;
    if (!extc_pool->page) extc_pool->page = extc_page_size();
    if (!extc_pool->page || q % extc_pool->page) return 0;
    raw = extc_vm_pool_reserve(span + q);
    if (!raw) return 0;
    base = (char *)(((uintptr_t)raw + (q - 1)) & ~(uintptr_t)(q - 1));   /* at most 2 MiB of head stays mapped: harmless, and it is the only way without MAP_FIXED */
    a = &extc_pool->arenas[extc_pool->count];
    a->nextQ = (int32_t *)extc_rt_calloc((size_t)1 << EXTC_BUF_ORD, sizeof(int32_t));
    a->prevQ = (int32_t *)extc_rt_calloc((size_t)1 << EXTC_BUF_ORD, sizeof(int32_t));
    a->startQ = (uint8_t *)extc_rt_calloc((size_t)1 << EXTC_BUF_ORD, sizeof(uint8_t));
    a->ordQ = (uint8_t *)extc_rt_calloc((size_t)1 << EXTC_BUF_ORD, sizeof(uint8_t));
    a->smlq = (uint8_t *)extc_rt_calloc((size_t)1 << EXTC_BUF_ORD, sizeof(uint8_t));
    if (!a->nextQ || !a->prevQ || !a->startQ || !a->ordQ || !a->smlq) {
        extc_vm_release(raw, span + q);
        extc_rt_free(a->nextQ);
        extc_rt_free(a->prevQ);
        extc_rt_free(a->startQ);
        extc_rt_free(a->ordQ);
        extc_rt_free(a->smlq);
        a->nextQ = (int32_t *)0;
        a->prevQ = (int32_t *)0;
        a->startQ = (uint8_t *)0;
        a->ordQ = (uint8_t *)0;
        a->smlq = (uint8_t *)0;
        return 0;
    }
    a->mapping = (char *)raw;
    a->base = base;
    for (int i = 0; i <= EXTC_BUF_ORD; i++) a->fl[i] = -1;
    a->fl[EXTC_BUF_ORD] = 0;
    a->nextQ[0] = a->prevQ[0] = -1;  /* singleton, no adjacent free-list links */
    a->mag0 = -1;
    for (int i = 0; i < EXTC_BUF_SMALL_NLG; i++) { a->smlHead[i] = -1; a->smlWarm[i] = (char *)0; }
    a->startQ[0] = 1;
    a->ordQ[0] = (uint8_t)(EXTC_BUF_ORD | 0x80);
    extc_pool->count++;
    return 1;
}

/* Carve a range of at least need bytes; the range is a power of two of 2 MiB quanta, so its size
 * can exceed need by up to almost 2x. 0 means "no arena could serve it". */
__attribute__((unused)) static char *extc_buf_carve(size_t need) {
    size_t q = (size_t)1 << EXTC_BUF_QSHIFT;
    size_t nq = (need + q - 1) >> EXTC_BUF_QSHIFT;
    int ord = 0;
    extc_pool->calls++;
    if (nq == 0) nq = 1;
    if (nq > ((size_t)1 << EXTC_BUF_ORD)) { extc_pool->fails++; return (char *)0; }
    while ((((size_t)1 << ord) < nq) && ord < EXTC_BUF_ORD) ord++;
    for (int attempt = 0; attempt < 2; attempt++) {
        for (int i = 0; i < extc_pool->count; i++) {
            ExtcBufArena *a = &extc_pool->arenas[i];
            int k = ord;
            int32_t b;
            if (ord == 0 && a->mag0 >= 0) {   /* a recycled quantum: no split, no lock held longer than the pop */
                b = a->mag0;
                a->mag0 = a->nextQ[b];
                a->ordQ[b] = 0;
                a->nextQ[b] = -1;
                a->prevQ[b] = -1;
                extc_pool->warm--;
                extc_pool->live += (long long)q;
#if !EXTC_BUF_MT
                extc_pool->last = (uint8_t *)(a->base + ((size_t)b << EXTC_BUF_QSHIFT));
                extc_pool->lastSpan = (long long)q;
#endif
                return a->base + ((size_t)b << EXTC_BUF_QSHIFT);
            }
            while (k <= EXTC_BUF_ORD && a->fl[k] < 0) k++;
            if (k > EXTC_BUF_ORD) continue;
            b = a->fl[k];
            /* Commit before touching the free lists. Failure changes no ownership. */
            size_t bytes = q << ord;
            char *data = a->base + ((size_t)b << EXTC_BUF_QSHIFT);
            if (!extc_vm_pool_commit(data, bytes)) { extc_pool->fails++; return NULL; }
            extc_buf_flPop(a, b, k);
            while (k > ord) {   /* split down to the requested order: the upper half stays free */
                int32_t half;
                k--;
                half = b + ((int32_t)1 << k);
                a->startQ[half] = 1;
                a->ordQ[half] = (uint8_t)(k | 0x80);
                extc_buf_flPush(a, half, k);
            }
            a->startQ[b] = 1;
            a->ordQ[b] = (uint8_t)k;   /* allocated: the order, without the free bit */
            if (bytes >= EXTC_BUF_HUGE_MIN) extc_vm_huge(data, bytes);
            extc_pool->live += (long long)(((size_t)1 << k) << EXTC_BUF_QSHIFT);
#if !EXTC_BUF_MT
            extc_pool->last = (uint8_t *)(a->base + ((size_t)b << EXTC_BUF_QSHIFT));
            extc_pool->lastSpan = (long long)(((size_t)1 << k) << EXTC_BUF_QSHIFT);
#endif
            return a->base + ((size_t)b << EXTC_BUF_QSHIFT);
        }
        if (extc_buf_arenaNew()) continue;
        break;
    }
    extc_pool->fails++;
    return (char *)0;
}

/* Give a carved range back, merging with its buddy while the twin is free. Returns 0 when the
 * address is not the start of a range this arena carved (the caller then uses its own fallback). */
__attribute__((unused)) static int extc_buf_give(char *p) {
    size_t span = ((size_t)1 << EXTC_BUF_ORD) << EXTC_BUF_QSHIFT;
    for (int i = 0; i < extc_pool->count; i++) {
        ExtcBufArena *a = &extc_pool->arenas[i];
        size_t off = (uintptr_t)p - (uintptr_t)a->base;
        int32_t b;
        int k;
        if ((uintptr_t)p - (uintptr_t)a->base >= span) continue;
        if ((off & ((((size_t)1 << EXTC_BUF_QSHIFT)) - 1)) != 0) return 0;   /* not a quantum boundary */
        b = (int32_t)(off >> EXTC_BUF_QSHIFT);
        if (a->smlq[b] || !a->startQ[b] || (a->ordQ[b] & 0x80) || (a->ordQ[b] & 0x7F) > EXTC_BUF_ORD) return 0;   /* not a live block start */
        k = (int)(a->ordQ[b] & 0x7F);
        if (k == 0 && extc_pool->warm < (int)EXTC_BUF_MAG_KEEP) {
            a->ordQ[b] = 0x40;  /* cached, neither live nor on a buddy list */
            a->nextQ[b] = a->mag0;
            a->prevQ[b] = -1;
            a->mag0 = b;
            extc_pool->warm++;
            extc_pool->live -= (long long)((size_t)1 << EXTC_BUF_QSHIFT);
            return 1;
        }
        if (!extc_vm_decommit(p, ((size_t)1 << k) << EXTC_BUF_QSHIFT)) extc_pool->fails++;
        extc_pool->live -= (long long)(((size_t)1 << k) << EXTC_BUF_QSHIFT);
        for (;;) {
            int32_t buddy;
            if (k >= EXTC_BUF_ORD) break;
            buddy = b ^ ((int32_t)1 << k);
            if (!a->startQ[buddy] || a->ordQ[buddy] != (uint8_t)(k | 0x80)) break;
            extc_buf_flPop(a, buddy, k);   /* the twin leaves the free list in O(1) */
            a->startQ[buddy] = 0;
            a->ordQ[buddy] = 0xFF;         /* not a block start any more: the value must not look like one */
            if (buddy < b) b = buddy;
            k++;
            a->ordQ[b] = (uint8_t)(k | 0x80);
        }
        a->ordQ[b] = (uint8_t)(k | 0x80);
        extc_buf_flPush(a, b, k);
        return 1;
    }
    return 0;
}


/* ---- small objects: dense slots in the same arena -------------------------------------------
 *
 * Two regimes share one arena, one lock and one ledger. A caller that wants a *growth
 * reservation* (a buffer: grow inside the reservation, relocate only when the frontier is hit)
 * asks for a range and gets a quantum-aligned block. A caller that wants a *compact payload*
 * (the bytes of a string, a node of a map) asks for a slot: a quantum is subdivided into slots
 * of one power-of-two class, and the first EXTC_BUF_SMALL_HDR bytes of the quantum hold the
 * header below. Handing a compact payload a whole quantum is what the measurement taken before
 * this path existed showed: 200000 32-byte buffers held 442 MB of resident memory, against
 * 18 MB from a slab, because every one of them took a quantum and touched a page of it.
 *
 * A quantum whose last slot is released is unlinked from its class and merged back by the
 * buddy, so the space a program holds follows its live payloads and not the number of
 * allocations it ever made.
 */
typedef struct ExtcBufSml {
    int32_t cls;    /* slot size in bytes */
    int32_t live;   /* slots in use */
    int32_t free;   /* free-list head (slot index), -1 when no slot has come back */
    int32_t bump;   /* first slot that was never handed out: the list is built lazily */
    int32_t next;   /* next quantum of the same class that still has a free slot, -1 at the end */
} ExtcBufSml;

static ExtcBufSml *extc_buf_smlAt(char *q) { return (ExtcBufSml *)(void *)q; }

/* Slots per quantum of this class: everything past the header is slot space. */
static int32_t extc_buf_smlSlots(int32_t cls) {
    return (int32_t)((((size_t)1 << EXTC_BUF_QSHIFT) - EXTC_BUF_SMALL_HDR) / (size_t)cls);
}

/* Carve a quantum and format it as slots of class 2^lg; it becomes the class chain head. The
 * arena is handed back through outA because carve picks whichever arena can serve the block.
 * -1 when the address space is spent. */
static int32_t extc_buf_smlQuantum(ExtcBufArena **outA, int lg) {
    size_t q = (size_t)1 << EXTC_BUF_QSHIFT;
    size_t span = ((size_t)1 << EXTC_BUF_ORD) << EXTC_BUF_QSHIFT;
    char *p = extc_buf_carve(q);
    int32_t cls = (int32_t)((size_t)1 << lg);
    int32_t b, i;
    ExtcBufArena *a = (ExtcBufArena *)0;
    ExtcBufSml *h;
    if (!p) return -1;
    for (i = 0; i < extc_pool->count; i++) {
        if ((uintptr_t)p - (uintptr_t)extc_pool->arenas[i].base < span) { a = &extc_pool->arenas[i]; break; }
    }
    if (!a) return -1;
#if !EXTC_BUF_MT
    extc_pool->last = NULL;  /* the carve is private to the slot allocator */
#endif
    b = (int32_t)((size_t)(p - a->base) >> EXTC_BUF_QSHIFT);
    h = extc_buf_smlAt(p);
    h->cls = cls;
    h->live = 0;
    h->next = a->smlHead[lg - EXTC_BUF_SMALL_LG0];
    h->free = -1;   /* no slot has come back yet */
    h->bump = 0;    /* the free list is built lazily, so formatting touches only the header page */
    a->smlq[b] = (uint8_t)lg;
    a->smlHead[lg - EXTC_BUF_SMALL_LG0] = b;
    /* The ledger counts what the live allocations claim, not the quantum that hosts them:
     * carve() already charged the whole quantum, so take it back here and charge each slot
     * when it is handed out. That keeps "ledger == sum of reservedBytes()" true for both
     * regimes, which is the invariant the leak checks read. */
    extc_pool->live -= (long long)((size_t)1 << EXTC_BUF_QSHIFT);
    *outA = a;
    return b;
}

/* Retire a quantum whose last slot came back: leave the class chain, then let the buddy merge
 * it. give() reuses nextQ, so the chain is unlinked first. */
static void extc_buf_smlRetire(ExtcBufArena *a, int32_t b, int32_t lg) {
    char *q = a->base + ((size_t)b << EXTC_BUF_QSHIFT);
    ExtcBufSml *h = extc_buf_smlAt(q);
    int32_t *pp = &a->smlHead[lg - EXTC_BUF_SMALL_LG0];
    while (*pp >= 0) {
        ExtcBufSml *c = extc_buf_smlAt(a->base + ((size_t)*pp << EXTC_BUF_QSHIFT));
        if (*pp == b) { *pp = c->next; break; }
        pp = &c->next;
    }
    h->cls = 0;
    h->live = 0;
    h->free = -1;
    h->next = -1;
    a->smlq[b] = 0;
    extc_pool->live += (long long)((size_t)1 << EXTC_BUF_QSHIFT);   /* undo the slot charges: give() charges the block */
    (void)extc_buf_give(q);
}

/* The slot class (in bytes) when at is the start of a slot, else 0. The caller holds the lock. */
static int32_t extc_buf_smlClsAt(uint8_t *at) {
    size_t span = ((size_t)1 << EXTC_BUF_ORD) << EXTC_BUF_QSHIFT;
    int i;
    for (i = 0; i < extc_pool->count; i++) {
        ExtcBufArena *a = &extc_pool->arenas[i];
        char *p = (char *)at;
        size_t off;
        int32_t b, lg, cls;
        char *q;
        if (!a->smlq || (uintptr_t)p - (uintptr_t)a->base >= span) continue;
        off = (size_t)(p - a->base);
        b = (int32_t)(off >> EXTC_BUF_QSHIFT);
        lg = (int32_t)a->smlq[b];
        if (lg <= 0) continue;
        q = a->base + ((size_t)b << EXTC_BUF_QSHIFT);
        cls = (int32_t)((size_t)1 << lg);
        if (p < q + EXTC_BUF_SMALL_HDR) return 0;
        if (((size_t)(p - q) - EXTC_BUF_SMALL_HDR) % (size_t)cls != 0) return 0;
        return cls;
    }
    return 0;
}

/* Reserve one slot of the smallest class that holds bytes. 0 when the request does not fit a
 * class: the caller wants a range (a growth reservation) then. */
uint8_t *extc_buf_slotReserve(uint64_t bytes) {
    int lg = EXTC_BUF_SMALL_LG0;
    char *out = (char *)0;
    int i;
    if (bytes > EXTC_BUF_SMALL_MAX || bytes > ((uint64_t)1 << (EXTC_BUF_SMALL_LG0 + EXTC_BUF_SMALL_NLG - 1))) return NULL;
    if (bytes == 0) bytes = 1;
    while (((size_t)1 << lg) < (size_t)bytes) lg++;
    if (lg >= EXTC_BUF_SMALL_LG0 + EXTC_BUF_SMALL_NLG) return (uint8_t *)0;
    extc_buf_lockAcq();
    if (extc_pool->count == 0) (void)extc_buf_arenaNew();   /* carve creates the first arena; a class chain needs one to walk */
    for (i = 0; i < extc_pool->count && !out; i++) {
        ExtcBufArena *a = &extc_pool->arenas[i];
        int32_t b = a->smlHead[lg - EXTC_BUF_SMALL_LG0];
        char *q;
        ExtcBufSml *h;
        int32_t sl, idx;
        int32_t *nx;
        if (b < 0 && a->smlWarm[lg - EXTC_BUF_SMALL_LG0] != (char *)0) {
            /* The class has no quantum with room, but one empty quantum is kept warm: reformat it
             * in place. Its first pages are still resident from the last churn, so a sequential
             * create/destroy loop pays two stores instead of a 15-level carve and a 15-level merge. */
            b = (int32_t)((size_t)(a->smlWarm[lg - EXTC_BUF_SMALL_LG0] - a->base) >> EXTC_BUF_QSHIFT);
            a->smlWarm[lg - EXTC_BUF_SMALL_LG0] = (char *)0;
            h = extc_buf_smlAt(a->base + ((size_t)b << EXTC_BUF_QSHIFT));
            h->cls = (int32_t)((size_t)1 << lg);
            h->live = 0;
            h->free = -1;
            h->bump = 0;
            h->next = -1;
            a->smlq[b] = (uint8_t)lg;
            a->smlHead[lg - EXTC_BUF_SMALL_LG0] = b;
        }
        if (b < 0) {
            b = extc_buf_smlQuantum(&a, lg);
            if (b < 0) continue;
        }
        q = a->base + ((size_t)b << EXTC_BUF_QSHIFT);
        h = extc_buf_smlAt(q);
        sl = extc_buf_smlSlots(h->cls);
        idx = -1;
        if (h->free >= 0) {   /* a released slot: its page is already resident, so reuse it first */
            idx = h->free;
            nx = (int32_t *)(void *)(q + EXTC_BUF_SMALL_HDR + (size_t)idx * (size_t)h->cls);
            h->free = *nx;
        } else if (h->bump < sl) {   /* never used: the next one in order, touching only its own page */
            idx = h->bump++;
        }
        if (idx < 0 || idx >= sl) continue;   /* defensive: a chained quantum has room */
        h->live++;
        extc_pool->live += h->cls;
        if (h->free < 0 && h->bump >= sl) a->smlHead[lg - EXTC_BUF_SMALL_LG0] = h->next;   /* full: it leaves the chain */
        out = q + EXTC_BUF_SMALL_HDR + (size_t)idx * (size_t)h->cls;
    }
    extc_buf_lockRel();
    return (uint8_t *)out;
}

/* Give one slot back. 0 on success; any other value means at is not a live slot start. */
int32_t extc_buf_slotRelease(uint8_t *at) {
    size_t span = ((size_t)1 << EXTC_BUF_ORD) << EXTC_BUF_QSHIFT;
    int32_t rc = 1;
    int i;
    if (!at) return 1;
    extc_buf_lockAcq();
    /* One pass: find the arena and the class of the slot, validate that `at` really is a slot start,
     * then release it. Asking smlClsAt() for the class and then walking the arenas again to find
     * the quantum would scan twice per give; on a create/destroy loop those two scans are the
     * largest part of the per-buffer cost. */
    for (i = 0; i < extc_pool->count; i++) {
        ExtcBufArena *a = &extc_pool->arenas[i];
        char *p = (char *)at;
        size_t off;
        int32_t b, lg, idx, sl, cls;
        char *q;
        ExtcBufSml *h;
        int wasFull;
        int32_t *nx;
        if (!a->smlq || (uintptr_t)p - (uintptr_t)a->base >= span) continue;
        off = (size_t)(p - a->base);
        b = (int32_t)(off >> EXTC_BUF_QSHIFT);
        lg = (int32_t)a->smlq[b];
        if (lg <= 0) continue;
        q = a->base + ((size_t)b << EXTC_BUF_QSHIFT);
        cls = (int32_t)((size_t)1 << lg);
        if (p < q + EXTC_BUF_SMALL_HDR) break;   /* inside the header: not a slot */
        if (((size_t)(p - q) - EXTC_BUF_SMALL_HDR) % (size_t)cls != 0) break;
        h = extc_buf_smlAt(q);
        if (h->cls <= 0) break;   /* defensive: a header is only cleared when its quantum is retired */
        idx = (int32_t)(((size_t)(p - q) - EXTC_BUF_SMALL_HDR) / (size_t)h->cls);
        sl = extc_buf_smlSlots(h->cls);
        if (idx < 0 || idx >= sl) break;
        wasFull = (h->free < 0 && h->bump >= sl);
        nx = (int32_t *)(void *)p;   /* the slot is free again: its first four bytes carry the free list */
        *nx = h->free;
        h->free = idx;
        h->live--;
        extc_pool->live -= h->cls;
        if (h->live <= 0) {
            int w = lg - EXTC_BUF_SMALL_LG0;
            if (a->smlWarm[w] == (char *)0) {
                /* Keep the empty quantum instead of retiring it: a sequential churn of small
                 * buffers then reuses it, and only the header a caller writes stays resident.
                 * A second empty quantum of the same class is retired, so the space a program
                 * holds still follows its live payloads (one spare quantum per used class). */
                int32_t *pp = &a->smlHead[w];
                while (*pp >= 0) {
                    ExtcBufSml *c = extc_buf_smlAt(a->base + ((size_t)*pp << EXTC_BUF_QSHIFT));
                    if (*pp == b) { *pp = c->next; break; }
                    pp = &c->next;
                }
                h->free = -1;
                h->bump = 0;
                h->next = -1;
                a->smlWarm[w] = q;
            } else {
                extc_buf_smlRetire(a, b, lg);
            }
        }
        else if (wasFull) {   /* it has room again: back at the front of its class chain */
            h->next = a->smlHead[lg - EXTC_BUF_SMALL_LG0];
            a->smlHead[lg - EXTC_BUF_SMALL_LG0] = b;
        }
        rc = 0;
        break;
    }
    extc_buf_lockRel();
    return rc;
}

/* The size of the carved range that starts at `at`: the number the arena charged to the ledger,
 * which is also what a buffer reports as its reservation. 0 when `at` is not an arena block
 * start or a tracked standalone reservation. The carve
 * rounds up to a power of two of quanta, so the number here can be larger than the request;
 * a buffer that reported its request instead would understate the address space it holds by up
 * to a factor of two, which is exactly the mistake a leak check cannot afford. */
int64_t extc_buf_span(uint8_t *at) {
    size_t span = ((size_t)1 << EXTC_BUF_ORD) << EXTC_BUF_QSHIFT;
    int64_t out = 0;
    if (!at) return 0;
#if !EXTC_BUF_MT
    if (at == extc_pool->last) return (int64_t)extc_pool->lastSpan;
#endif
    extc_buf_lockAcq();
    {   /* a slot reports the class it was cut from: the caller asked for at most that */
        int32_t scls = extc_buf_smlClsAt(at);
        if (scls > 0) {
            extc_buf_lockRel();
            return (int64_t)scls;
        }
    }
    for (int i = 0; i < extc_pool->count; i++) {
        ExtcBufArena *a = &extc_pool->arenas[i];
        char *p = (char *)at;
        size_t off;
        int32_t b;
        if ((uintptr_t)p - (uintptr_t)a->base >= span) continue;
        off = (size_t)(p - a->base);
        if ((off & ((((size_t)1 << EXTC_BUF_QSHIFT)) - 1)) != 0) break;
        b = (int32_t)(off >> EXTC_BUF_QSHIFT);
        if (!a->smlq[b] && a->startQ[b] && a->ordQ[b] <= EXTC_BUF_ORD) out = (int64_t)(((size_t)1 << (a->ordQ[b] & 0x7F)) << EXTC_BUF_QSHIFT);
        break;
    }
    if (!out) {
        for (ExtcDirect *d = extc_pool->direct; d; d = d->next)
            if (d->data == at) { out = (int64_t)d->bytes; break; }
    }
    extc_buf_lockRel();
    return out;
}

/* A standalone reservation is tracked too, so instance teardown can
 * reclaim it even if the user did not explicitly release the range. */
uint8_t *extc_buf_reserve(uint64_t bytes) {
    const size_t q = (size_t)1 << EXTC_BUF_QSHIFT;
    size_t n;
    extc_buf_lockAcq();
    if (!extc_pool->page) extc_pool->page = extc_page_size();
    if (!extc_vm_round(bytes, extc_pool->page, &n) || n > SIZE_MAX - q ||
        n > INT64_MAX || q % extc_pool->page) {
        extc_buf_lockRel();
        return NULL;
    }
    char *p = extc_buf_carve(n);
    if (!p) {
        ExtcDirect *d = extc_rt_malloc(sizeof *d);
        if (d) {
            d->mapping = extc_vm_pool_reserve(n + q);
            d->data = (void *)(((uintptr_t)d->mapping + q - 1) & ~(uintptr_t)(q - 1));
            if (d->mapping && extc_vm_pool_commit(d->data, n)) {
                d->bytes = n;
                p = d->data;
                d->next = extc_pool->direct;
                extc_pool->direct = d;
                extc_pool->live += (long long)n;
            } else {
                if (d->mapping) extc_vm_release(d->mapping, n + q);
                extc_rt_free(d);
            }
        }
    }
    extc_buf_lockRel();
    return (uint8_t *)p;
}

int32_t extc_buf_release(uint8_t *at, uint64_t bytes) {
    if (!at || !bytes) return 0;
    if (!extc_buf_slotRelease(at)) return 0;
    extc_buf_lockAcq();
    int ok = extc_buf_give((char *)at);
    if (!ok) {
        ExtcDirect **link = &extc_pool->direct;
        while (*link && (*link)->data != at) link = &(*link)->next;
        ExtcDirect *d = *link;
        if (d && extc_vm_release(d->mapping, d->bytes + ((size_t)1 << EXTC_BUF_QSHIFT))) {
            *link = d->next;
            extc_pool->live -= (long long)d->bytes;
            extc_rt_free(d);
            ok = 1;
        }
    }
#if !EXTC_BUF_MT
    if (extc_pool->last == at) extc_pool->last = NULL;
#endif
    extc_buf_lockRel();
    return ok ? 0 : -1;
}

/* 1 when at lies *anywhere* inside a quantum formatted as slots. Slots share pages with their
 * neighbours, so no byte inside such a quantum may go back to the OS. The caller holds the lock. */
static int extc_buf_smlInside(uint8_t *at) {
    size_t span = ((size_t)1 << EXTC_BUF_ORD) << EXTC_BUF_QSHIFT;
    int i;
    for (i = 0; i < extc_pool->count; i++) {
        ExtcBufArena *a = &extc_pool->arenas[i];
        char *p = (char *)at;
        size_t off;
        int32_t b;
        if (!a->smlq || (uintptr_t)p - (uintptr_t)a->base >= span) continue;
        off = (size_t)(p - a->base);
        b = (int32_t)(off >> EXTC_BUF_QSHIFT);
        if (a->smlq[b] > 0) return 1;
    }
    return 0;
}

int32_t extc_buf_discard(uint8_t *at, uint64_t bytes) {
    size_t skip;
    if (!at || !bytes) return 0;
    if (bytes > UINTPTR_MAX - (uintptr_t)at) return -1;
    extc_buf_lockAcq();
    if (!extc_pool->page) extc_pool->page = extc_page_size();
    size_t n = extc_vm_interior((uintptr_t)at, (size_t)bytes, extc_pool->page, &skip);
    if (n && extc_buf_smlInside(at)) n = 0;
    extc_buf_lockRel();
    return !n || extc_vm_discard(at + skip, n) ? 0 : -1;
}

/* Bytes currently claimed by live buffers: block sizes for growth reservations, class sizes for
 * dense slots. One number a leak check needs: equal before and after a block, the reservations
 * all came back. */
int64_t extc_buf_live(void) {
    long long v;
    extc_buf_lockAcq();
    v = extc_pool->live;
    extc_buf_lockRel();
    return (int64_t)v;
}
