/* ---- Huge payload drop [rt:hugefree] ----
 * Discard page-aligned chunks of dead payload across calls. The pending record lives in the payload
 * itself, so its storage must remain valid until the queue has consumed it. A huge allocation funds drain
 * work proportional to its slot size. See extc_rc_slabNew and the bigdrop channel. */
#ifndef EXTC_RC_BIG_DROP_BYTES
#define EXTC_RC_BIG_DROP_BYTES (512 * 1024)   /* Default drain budget in bytes. */
#endif
#if !defined(EXTC_CUSTOM_STORAGE) && (defined(__linux__) || defined(__APPLE__))
#ifndef EXTC_RC_BIG_DROP_OK
#define EXTC_RC_BIG_DROP_OK 1
#endif
#ifndef MADV_DONTNEED
#define MADV_DONTNEED 4   /* the page pass below carries the same two lines: <sys/mman.h> is not included on purpose, because it
                           * declares mmap(void *) and the language stdlib declares its own mmap for plates */
#endif
extern int madvise(void *, size_t, int);
#else
#define EXTC_RC_BIG_DROP_OK 0
#endif
typedef struct ExtcRcBigDrop { struct ExtcRcBigDrop *next; size_t left; } ExtcRcBigDrop;
static _Thread_local ExtcRcBigDrop *extc_rc_bdHead;
static _Thread_local long long extc_rc_bdBytes, extc_rc_bdChunks;
__attribute__((unused)) static char *extc_rc_bigPayloadAlloc(size_t n, size_t *reserved) {
#if EXTC_RC_BIG_DROP_OK
    size_t m = extc_rc_bigRound(n), com = 0;
    size_t max = m;
#if EXTC_RC_EXT_SLACK > 0
    max = extc_rc_reserveSize(m);
#endif
    char *p = extc_rc_extAlloc(m, max, &com);   /* [rt:extent] Reserve max bytes and return the rounded committed size in com. */
    if (p) {
        if (reserved) *reserved = max;
        return p;
    }
    p = (char *)extc_rt_aligned_alloc(4096, m);   /* arena exhausted, or no mmap on this platform: a mapping of its own, dropped by the same chain */
    if (!p) extc_rc_oops("oversized slot allocation failed");
    if (reserved) *reserved = m;   /* a mapping of its own has no reserve: growth refuses and the caller relocates */
    return p;
#else
    char *p = (char *)extc_rt_malloc(n);
    if (!p) extc_rc_oops("oversized slot allocation failed");
    if (reserved) *reserved = n;
    return p;
#endif
}
__attribute__((unused)) static void extc_rc_bigPayloadRelease(char *p, size_t n) {
#if EXTC_RC_BIG_DROP_OK
    if (p) {
        ExtcRcBigDrop *d = (ExtcRcBigDrop *)p;
        d->left = extc_rc_bigRound(n);
        d->next = extc_rc_bdHead;
        extc_rc_bdHead = d;
        extc_rc_bdBytes += (long long)d->left;
    }
#else
    (void)n;
    extc_rt_free(p);
#endif
}
__attribute__((unused)) static long long extc_rc_bigTrimStep(size_t budget) {
#if EXTC_RC_BIG_DROP_OK
    long long chunks = 0;
    while (extc_rc_bdHead && budget > 0) {
        ExtcRcBigDrop *d = extc_rc_bdHead;
        size_t len = d->left;
        size_t c = len < budget ? len : budget;
        if (c >= len) {                 /* last chunk: read the record out first, the drop destroys it */
            extc_rc_bdHead = d->next;
            extc_rc_bdBytes -= (long long)len;
            budget -= len;
            (void)madvise((void *)d, len, MADV_DONTNEED);
            { int kept = extc_rc_extRelease((char *)d); if (!kept) extc_rt_free(d); }   /* [rt:extent] pages are gone: hand the range back to the arena, or free a mapping that was not carved from it */
        } else {
            (void)madvise((char *)d + (len - c), c, MADV_DONTNEED);
            d->left = len - c;
            extc_rc_bdBytes -= (long long)c;
            budget -= c;
        }
        chunks++;
    }
    extc_rc_bdChunks += chunks;
    return chunks;
#else
    (void)budget;
    return 0;
#endif
}
