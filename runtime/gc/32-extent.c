/* ---- Extent substrate [rt:extent] ----
 * The buddy allocator reserves virtual address space and carves aligned ranges in units of
 * 2^EXTC_RC_EXT_QSHIFT bytes. A block start records its order and the free bit. Interior quanta use 0xff.
 * Merge only free buddies of equal order.
 *
 * Reserve for the maximum writable size and round the committed length to pages. The caller can fall back
 * to a separate allocation. Release selects the owner by address. The drop chain must discard pages before
 * returning the range exactly once, so the next user reads zeroes. */
#ifndef EXTC_RC_EXT
#define EXTC_RC_EXT 1   /* Zero selects separate payload allocations. */
#endif
#ifndef EXTC_RC_EXT_QSHIFT
#define EXTC_RC_EXT_QSHIFT 21   /* 2 MiB quanta: the huge-page size, so every carved range is aligned for huge pages */
#endif
#ifndef EXTC_RC_EXT_ORD
#define EXTC_RC_EXT_ORD 15   /* 32768 quanta = 64 GiB of address space per arena */
#endif
#ifndef EXTC_RC_EXT_HUGE
#define EXTC_RC_EXT_HUGE 1   /* Allow huge-page advice for eligible carved ranges on Linux. */
#endif
#ifndef EXTC_RC_EXT_HUGE_MIN
#define EXTC_RC_EXT_HUGE_MIN (4 << 20)   /* Minimum range in bytes. Small sparse ranges can waste resident memory on huge pages. */
#endif
#ifndef EXTC_RC_EXT_ARENAS
#define EXTC_RC_EXT_ARENAS 8   /* 512 GiB of address space in total, allocated lazily one arena at a time */
#endif
#if !defined(EXTC_CUSTOM_STORAGE) && (EXTC_RC_EXT > 0) && (defined(__linux__) || defined(__APPLE__))
#define EXTC_RC_EXT_OK 1
#else
#define EXTC_RC_EXT_OK 0
#endif
#if EXTC_RC_EXT_OK
#ifndef PROT_READ
#define PROT_READ 0x1
#endif
#ifndef PROT_WRITE
#define PROT_WRITE 0x2
#endif
#ifndef MAP_PRIVATE
#define MAP_PRIVATE 0x02
#endif
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0x4000
#endif
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
extern void *mmap(void *, size_t, int, int, int, int64_t);
__attribute__((unused)) static char *extc_rc_extMmap(size_t len) {
    return (char *)mmap((void *)0, (uint64_t)len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, (int64_t)0);
}
extern int madvise(void *, size_t, int);
typedef struct ExtcRcExtArena {
    char           *base;
    int32_t         fl[EXTC_RC_EXT_ORD + 1];
    int32_t        *nextQ;
    uint8_t        *ordQ;
    ExtcRcSlab    **ownQ;   /* [rt:extent-own] per quantum: the slab whose payload is carved here (interior lookup), lazily allocated */
} ExtcRcExtArena;
static ExtcRcExtArena extc_rc_extArena[EXTC_RC_EXT_ARENAS];
static int extc_rc_extNArena;
static long long extc_rc_extVaBytes, extc_rc_extLive, extc_rc_extCalls, extc_rc_extFails;

__attribute__((unused)) static int extc_rc_extArenaNew(void) {
    size_t q = (size_t)1 << EXTC_RC_EXT_QSHIFT;
    size_t nq = (size_t)1 << EXTC_RC_EXT_ORD;
    size_t span = nq << EXTC_RC_EXT_QSHIFT;
    char *raw = extc_rc_extMmap(span + q);
    if (!raw || raw == (char *)-1) return 0;   /* skip:ext-no-mmap */
    char *base = (char *)(((uintptr_t)raw + (q - 1)) & ~(uintptr_t)(q - 1));   /* the head of the unaligned mapping stays leaked: at most 2 MiB */
    ExtcRcExtArena *a = &extc_rc_extArena[extc_rc_extNArena];
    a->nextQ = (int32_t *)extc_rt_calloc(nq, sizeof(int32_t));
    a->ordQ = (uint8_t *)extc_rt_calloc(nq, sizeof(uint8_t));
    if (!a->nextQ || !a->ordQ) {
        extc_rt_free(a->nextQ);
        extc_rt_free(a->ordQ);
        a->nextQ = (int32_t *)0;
        a->ordQ = (uint8_t *)0;
        return 0;
    }
    a->base = base;
    for (int i = 0; i <= EXTC_RC_EXT_ORD; i++) a->fl[i] = -1;
    a->fl[EXTC_RC_EXT_ORD] = 0;
    a->nextQ[0] = -1;   /* The initial free list has one block. Zero is its index, not the terminator. */
    a->ordQ[0] = (uint8_t)(EXTC_RC_EXT_ORD | 0x80);
    __atomic_fetch_add(&extc_rc_extNArena, 1, __ATOMIC_RELEASE);   /* [rt:extent-own] the interior lookup reads this count without the lock: publish the arena before the count */
    extc_rc_extVaBytes += (long long)span;
    return 1;
}

__attribute__((unused)) static char *extc_rc_extCarve(size_t com, size_t max, size_t *outCom) {
    size_t q = (size_t)1 << EXTC_RC_EXT_QSHIFT;
    size_t need = max > com ? max : com;
    size_t nq = (need + q - 1) >> EXTC_RC_EXT_QSHIFT;
    if (outCom) *outCom = (com + 4095) & ~(size_t)4095;
    if (nq == 0) nq = 1;
    extc_rc_extCalls++;
    if (nq > ((size_t)1 << EXTC_RC_EXT_ORD)) {   /* larger than an arena: the caller allocates it itself */
        extc_rc_extFails++;
        return (char *)0;
    }
    int ord = 0;
    while ((((size_t)1 << ord) < nq) && ord < EXTC_RC_EXT_ORD) ord++;
    for (int attempt = 0; attempt < 2; attempt++) {
        for (int i = 0; i < extc_rc_extNArena; i++) {
            ExtcRcExtArena *a = &extc_rc_extArena[i];
            int k = ord;
            while (k <= EXTC_RC_EXT_ORD && a->fl[k] < 0) k++;
            if (k > EXTC_RC_EXT_ORD) continue;
            int32_t b = a->fl[k];
            a->fl[k] = a->nextQ[b];
            while (k > ord) {   /* split down to the requested order */
                k--;
                int32_t half = b + ((int32_t)1 << k);
                a->nextQ[half] = a->fl[k];
                a->fl[k] = half;
                a->ordQ[half] = (uint8_t)(k | 0x80);
            }
            for (int32_t t = b; t < b + ((int32_t)1 << k); t++) a->ordQ[t] = 0xFF;
            a->ordQ[b] = (uint8_t)k;   /* allocated: order, no free bit */
#if defined(__linux__) && (EXTC_RC_EXT_HUGE > 0)
            if (((size_t)1 << k) << EXTC_RC_EXT_QSHIFT >= (size_t)EXTC_RC_EXT_HUGE_MIN) (void)madvise((void *)(a->base + ((size_t)b << EXTC_RC_EXT_QSHIFT)), ((size_t)1 << k) << EXTC_RC_EXT_QSHIFT, MADV_HUGEPAGE);   /* Apply advice to this block only. */
#endif
            extc_rc_extLive += (long long)((size_t)1 << k) << EXTC_RC_EXT_QSHIFT;
            return a->base + ((size_t)b << EXTC_RC_EXT_QSHIFT);
        }
        if (extc_rc_extNArena < EXTC_RC_EXT_ARENAS && extc_rc_extArenaNew()) continue;
        break;
    }
    extc_rc_extFails++;
    return (char *)0;
}

__attribute__((unused)) static int extc_rc_extGive(char *p) {
    size_t span = ((size_t)1 << EXTC_RC_EXT_ORD) << EXTC_RC_EXT_QSHIFT;
    for (int i = 0; i < extc_rc_extNArena; i++) {
        ExtcRcExtArena *a = &extc_rc_extArena[i];
        if (p < a->base || p >= a->base + span) continue;
        size_t off = (size_t)(p - a->base);
        int32_t b = (int32_t)(off >> EXTC_RC_EXT_QSHIFT);
        if ((off & (((size_t)1 << EXTC_RC_EXT_QSHIFT) - 1)) != 0) return 0;   /* skip:ext-not-base: not a range we carved, the caller frees it */
        if ((a->ordQ[b] & 0x80) || (a->ordQ[b] & 0x7F) > EXTC_RC_EXT_ORD) return 0;   /* skip:ext-not-block: not a live block start */
        int k = (int)(a->ordQ[b] & 0x7F);
        if (a->ownQ) for (int32_t t = b; t < b + ((int32_t)1 << k); t++) __atomic_store_n(&a->ownQ[t], (ExtcRcSlab *)0, __ATOMIC_RELEASE);   /* [rt:extent-own] the range belongs to nobody once given back */
        extc_rc_extLive -= (long long)((size_t)1 << k) << EXTC_RC_EXT_QSHIFT;
        for (;;) {
            if (k >= EXTC_RC_EXT_ORD) break;
            int32_t buddy = b ^ ((int32_t)1 << k);
            if (a->ordQ[buddy] != (uint8_t)(k | 0x80)) break;
            int32_t *pp = &a->fl[k];
            while (*pp >= 0 && *pp != buddy) pp = &a->nextQ[*pp];
            if (*pp < 0) break;
            *pp = a->nextQ[buddy];   /* the twin leaves the free list */
            if (buddy < b) b = buddy;
            k++;
            a->ordQ[b] = (uint8_t)(k | 0x80);
            for (int32_t t = b + 1; t < b + ((int32_t)1 << k); t++) a->ordQ[t] = 0xFF;
        }
        a->ordQ[b] = (uint8_t)(k | 0x80);
        a->nextQ[b] = a->fl[k];
        a->fl[k] = b;
        return 1;
    }
    return 0;
}
/* Parallel safety: the arena is global (a payload may be released by a thread other than the one that carved it), so carve and give are serialized. The lock is held across the carve and the advice: a big allocation is rare next to a slot allocation, and the advice is 1.7 us. */
static int extc_rc_extLock;
__attribute__((unused)) static void extc_rc_extLockAcq(void) { while (__atomic_exchange_n(&extc_rc_extLock, 1, __ATOMIC_ACQUIRE)) { } }
__attribute__((unused)) static void extc_rc_extLockRel(void) { __atomic_store_n(&extc_rc_extLock, 0, __ATOMIC_RELEASE); }
__attribute__((unused)) static char *extc_rc_extAlloc(size_t com, size_t max, size_t *outCom) {
    extc_rc_extLockAcq();
    char *p = extc_rc_extCarve(com, max, outCom);
    extc_rc_extLockRel();
    return p;
}
__attribute__((unused)) static int extc_rc_extRelease(char *p) {
    extc_rc_extLockAcq();
    int ok = extc_rc_extGive(p);
    extc_rc_extLockRel();
    return ok;
}
/* [rt:extent-own] Which slab owns the payload at this address? A huge block's payload is a carved range, so the block header is not a
 * mask away from an arbitrary address the way it is for a normal slab. The arena records, per quantum, the block that starts there;
 * interior addresses then resolve with one arena scan and one table read. That is what lets a field inside a huge payload be attributed
 * to its region -- cross-region registration instead of pinning, and the 64-byte group bitmap records which groups were written. */
__attribute__((unused)) static int extc_rc_extBind(char *p, ExtcRcSlab *s) {
    size_t qsz = (size_t)1 << EXTC_RC_EXT_QSHIFT;
    size_t span = ((size_t)1 << EXTC_RC_EXT_ORD) << EXTC_RC_EXT_QSHIFT;
    extc_rc_extLockAcq();
    int done = 0;
    for (int i = 0; i < extc_rc_extNArena && !done; i++) {
        ExtcRcExtArena *a = &extc_rc_extArena[i];
        if (p < a->base || p >= a->base + span) continue;   /* skip:ext-bind-arena */
        size_t off = (size_t)(p - a->base);
        if (off & (qsz - 1)) break;   /* skip:ext-bind-unaligned: not a carved block start */
        int32_t b = (int32_t)(off >> EXTC_RC_EXT_QSHIFT);
        if (a->ordQ[b] & 0x80) break;   /* skip:ext-bind-free: a free block has no owner */
        if (!a->ownQ) {
            a->ownQ = (ExtcRcSlab **)extc_rt_calloc((size_t)1 << EXTC_RC_EXT_ORD, sizeof(ExtcRcSlab *));
            if (!a->ownQ) break;   /* skip:ext-bind-nomem: without the table the payload keeps the conservative path */
        }
        int k = (int)(a->ordQ[b] & 0x7F);
        for (int32_t t = b; t < b + ((int32_t)1 << k); t++) __atomic_store_n(&a->ownQ[t], s, __ATOMIC_RELEASE);
        done = 1;
    }
    extc_rc_extLockRel();
    return done;
}
__attribute__((unused)) static ExtcRcSlab *extc_rc_extLookup(const void *p) {
    int na = __atomic_load_n(&extc_rc_extNArena, __ATOMIC_ACQUIRE);
    if (!na) return (ExtcRcSlab *)0;   /* skip:ext-lookup-empty: the common case -- no oversized payload in this program */
    size_t span = ((size_t)1 << EXTC_RC_EXT_ORD) << EXTC_RC_EXT_QSHIFT;
    uintptr_t q = (uintptr_t)p;
    for (int i = 0; i < na; i++) {
        ExtcRcExtArena *a = &extc_rc_extArena[i];
        uintptr_t b0 = (uintptr_t)a->base;
        if (q < b0 || q >= b0 + span) continue;   /* skip:ext-lookup-arena */
        ExtcRcSlab **mq = a->ownQ;
        if (!mq) return (ExtcRcSlab *)0;   /* skip:ext-lookup-nomap: nothing bound in this arena */
        return __atomic_load_n(&mq[(q - b0) >> EXTC_RC_EXT_QSHIFT], __ATOMIC_ACQUIRE);
    }
    return (ExtcRcSlab *)0;   /* skip:ext-lookup-miss */
}
#else   /* EXTC_RC_EXT_OK */
/* No extent pool. The payload path acquires each block separately. */
static long long extc_rc_extVaBytes, extc_rc_extLive, extc_rc_extCalls, extc_rc_extFails;
__attribute__((unused)) static char *extc_rc_extAlloc(size_t com, size_t max, size_t *outCom) {
    (void)max;
    if (outCom) *outCom = com;
    return (char *)0;
}
__attribute__((unused)) static int extc_rc_extRelease(char *p) {
    (void)p;
    return 0;
}
__attribute__((unused)) static int extc_rc_extBind(char *p, ExtcRcSlab *s) { (void)p; (void)s; return 0; }
__attribute__((unused)) static ExtcRcSlab *extc_rc_extLookup(const void *p) {
#ifdef EXTC_CUSTOM_STORAGE
    /* There is no page directory. A slow path for interior writes still
     * needs the owner of a huge payload, including its cross-region bitmap.
     * The caller holds a live reference to the containing object. */
    if (__atomic_load_n(&extc_rc_bigCur, __ATOMIC_ACQUIRE) == &extc_rc_bigReg0)
        return NULL;   /* skip:ext-lookup-empty */
    uintptr_t at = (uintptr_t)p;
    ExtcRcSlab *result = NULL;
    extc_rc_regLockAcq();
    ExtcRcReg *rg = extc_rc_bigCur;
    for (size_t i = 0; rg->n && i < rg->cap; ++i) {
        ExtcRcSlab *s = rg->tab[i];
        if (s && at - (uintptr_t)s->data < s->ss) {
            result = s;
            break;
        }
    }
    extc_rc_regUnlock();
    return result;
#else
    (void)p;
    return (ExtcRcSlab *)0;
#endif
}
#endif   /* EXTC_RC_EXT_OK */

__attribute__((unused)) static size_t extc_rc_bigRound(size_t n) { return (n + 4095) & ~(size_t)4095; }
