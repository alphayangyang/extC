#ifdef _WIN32
#include <malloc.h>
#endif

/* Large slots have a separate calloc header. Only regular slabs use
 * the Windows aligned heap, including when release is deferred. */
static inline void extc_rc_slabStorageFree(ExtcRcSlab *s) {
#ifdef _WIN32
    if (!s->big) {
        _aligned_free(s);
        return;
    }
#endif
    free(s);
}

__attribute__((unused)) static ExtcRcSlab *extc_rc_slabNew(ExtcRcRegion *r, size_t slotSize) {
    EXTC_RC_TICK(4);   /* per-component timing (`EXTC_RC_TIME=1`) */
    extc_rc_fqDrainAuto();   /* free queued slabs before carving a new one: the queue is dead RSS, so pay it before asking the OS for memory */
    size_t chunk = EXTC_RC_SLAB_CHUNK_MIN;
    /* Configuration may set the block size below CHUNK_MIN (EXTC_RC_SLAB_BITS < 16): clamp the start into the block first,
     * otherwise chunk can be no smaller than the block size and cap would compute more slots than the block holds, writing out of bounds. */
    if (chunk > EXTC_RC_SLAB_SIZE) chunk = EXTC_RC_SLAB_SIZE;
    while (chunk < EXTC_RC_SLAB_SIZE && chunk / slotSize < EXTC_RC_SLAB_SLOTS_MIN)
        chunk <<= 1;   /* cold path, at most 4 times; compare by division to avoid overflow in the slotSize product */
    size_t cap = (chunk - EXTC_RC_SLAB_HDR) / slotSize;
    int big = (cap < 2);   /* fewer than two fit, so the payload is malloc'd separately and the slab holds 1 slot */
    ExtcRcSlab *s;
    size_t nslots;
    if (big) {
        s = (ExtcRcSlab *)calloc(1, sizeof(ExtcRcSlab));
        if (!s) extc_rc_oops("oversized slot header allocation failed");
        if (extc_rc_bdHead) {   /* [rt:hugefree] this block is one request this big, so drop one request's worth of dead payload:
                                 * the drop rate then keeps up with the allocation rate, which is what the growth-by-copy shape needs. A fixed
                                 * per-step budget cannot keep up (its backlog grows with the number of live generations), and the whole
                                 * cost is page work proportional to the request, charged to the allocation that made the heap grow. */
            long long _bd0 = extc_rc_chanClock();
            long long _bdw = extc_rc_bdBytes;
            extc_rc_bigTrimStep(slotSize);
            extc_rc_chanNote(3, extc_rc_chanClock() - _bd0, _bdw - extc_rc_bdBytes);
        }
        s->data = extc_rc_bigPayloadAlloc(slotSize, &s->bigMax);   /* [rt:bigslack] the payload learns its own ceiling */
        if (!s->data) extc_rc_oops("oversized slot allocation failed");
        nslots = 1;
    } else {
#ifdef _WIN32
        s = (ExtcRcSlab *)_aligned_malloc(EXTC_RC_SLAB_SIZE, EXTC_RC_SLAB_SIZE);
#else
        s = (ExtcRcSlab *)aligned_alloc(EXTC_RC_SLAB_SIZE, EXTC_RC_SLAB_SIZE);
#endif
        if (!s) extc_rc_oops("slab allocation failed");
        memset(s, 0, EXTC_RC_SLAB_HDR);
        s->data = (char *)s + EXTC_RC_SLAB_HDR;
        nslots = cap;
    }
    s->region = r;
#if EXTC_RC_WEAK
    s->wgen = ++extc_rc_weakSlabGen;   /* [rt:weak] this slab's identity, so a reference taken before the block was freed does not
                                        * match whatever slab the allocator hands out here next */
#endif
    s->big = big;
    s->ss = slotSize;
    if ((int64_t)slotSize > r->maxReq) r->maxReq = (int64_t)slotSize;   /* Record the largest stride for the explicit wall reserve. */
    s->rcp = extc_rc_rcpOf(slotSize);
    s->nslots = (uint32_t)nslots;
    if (big) (void)extc_rc_extBind(s->data, s);   /* [rt:extent-own] interior addresses of this payload now name the block */
    r->capBytes += (int64_t)nslots * (int64_t)slotSize;   /* capacity, not occupancy: both release passes compare it against r->bytes */
    if (s->nslots > EXTC_RC_REUSE_MAX_SLOT)
        extc_rc_oops("slab slot count exceeds the reuse-chain encoding limit");
    s->nwords = (uint32_t)((nslots + 63) / 64);
#if EXTC_RC_WMARK
    /* [rt:wmark] Large strides only. One bit per 64-byte group is stride/4096 words per slot, and a block holds 512 KiB / stride
     * slots, so the whole block's bitmap is about 128 words (1 KiB) whatever the stride is: the metadata does not grow with the object. */
    if (slotSize >= (size_t)EXTC_RC_WMARK_MIN_BYTES) {
        s->wmW = (uint32_t)(slotSize / 4096u + ((slotSize % 4096u) ? 1u : 0u));
        s->wmark = (uint64_t *)calloc((size_t)nslots * (size_t)s->wmW, sizeof(uint64_t));
        if (!s->wmark) extc_rc_oops("slot bitmap allocation failed");
    }
#endif
/* The three bitmaps are **traversed in order as a whole** (mark / sweep / whole-region drop), so they must be cleared wholesale: calloc.
 * The two 16-bit per-slot arrays are the opposite: **only occupied slots are read** (every accessor checks occ first), so malloc them and
 * clear per slot at allocation time -- calloc clears the whole span eagerly, and when it lands on the heap (only a large mapping goes through mmap lazily)
 * those hundreds of KB in small shapes become RSS at once. */
    s->occ   = (uint64_t *)calloc(s->nwords, sizeof(uint64_t));
    s->mark  = (uint64_t *)calloc(s->nwords, sizeof(uint64_t));
    s->rsbit = (uint64_t *)calloc(s->nwords, sizeof(uint64_t));
/* Allocate per-slot holder counts only in the counted tier. */
#if !EXTC_RC_NOCOUNT
    s->hold  = (uint16_t *)malloc(nslots * sizeof(uint16_t));
#endif
    s->tid   = (uint16_t *)malloc(nslots * sizeof(uint16_t));
    s->ttabCap = 8;
    s->ttabN = 2;
    s->ttab  = (const ExtcRcType **)calloc(s->ttabCap, sizeof(ExtcRcType *));
    if (s->ttab) s->ttab[1] = EXTC_RC_CONSERVATIVE;   /* number 1 is fixed: the fallback descriptor */
#if EXTC_RC_NOCOUNT
    if (!s->occ || !s->mark || !s->rsbit || !s->tid || !s->ttab)
#else
    if (!s->occ || !s->mark || !s->rsbit || !s->hold || !s->tid || !s->ttab)
#endif
        extc_rc_oops("slab metadata allocation failed");
/* **Not** pre-chaining the whole block into the free list: a slab can have many slots, and chaining costs more than a whole round of
 * allocation for most programs -- a small load would pay a huge fixed cost per slab creation.
 * Instead "never-issued slots go through bump, only released slots enter freelist": the chain is maintained only on real reuse.
 *
 * Chunked refill (push `EXTC_RC_CHUNK` slots when the chain empties) is the alternative: it saves a few pointer hops on heavy shapes,
 * but both judged metrics are slightly worse, so under the ratchet rule (tighten only) this version stays. */
    s->freelist = -1;   /* empty head: the chain's next slot number lives in each slot's tid[] (see extc_rc_freeSlot) */
    s->bump = 0;
    s->nLive = 0;
    s->nMark = 0;
    s->nfree = 0;   /* EXTC_RC_LAZY_FREE: no hole pending yet */
    s->pgNext = -1;   /* no page pass in progress */
/* A slab created **while a sweep is in flight** is prepended at the head of the slab list, i.e. *behind* the cursor, so this round never
 * reaches it. Declaring it part of the swept set (swEpoch = swId) keeps the allocation-time rule in extc_rc_alloc from marking its slots
 * black: no sweep pass would ever clear such a bit (mark rounds do not clear the bitmap), and the next mark round would treat a reachable
 * object as already scanned, skip its subtree, and the sweep after that would free live objects. */
    if (r->sweeping) s->swEpoch = r->swId;
    extc_rc_ownAdd(s);        /* from this moment the slab's slots may be counted/marked */
    return s;
}

/* Size-class hash: the key is ss / 8, multiplied by the Knuth constant, taking the **high 5 bits** as the bucket. The low bits
 * (ss/8 = 2,4,6...) distribute poorly for consecutive small keys, so they are not used. */
__attribute__((unused)) static size_t extc_rc_classBucket(size_t ss) {
    return (size_t)(((uint64_t)(ss >> 3) * 0x9E3779B97F4A7C15ull) >> 59);
}
/* Look up a size class; create one on the spot when none was allocated (cold path, one malloc per size class). */
__attribute__((unused)) static ExtcRcClass *extc_rc_classNeed(ExtcRcRegion *r, size_t ss) {
    size_t b = extc_rc_classBucket(ss);
    ExtcRcClass *c = r->clsBkt[b];
    while (c && c->ss != ss) c = c->next;
    if (!c) {
        c = (ExtcRcClass *)calloc(1, sizeof(ExtcRcClass));
        if (!c) extc_rc_oops("size-class entry allocation failed");
        c->ss = ss;
        c->next = r->clsBkt[b];
        r->clsBkt[b] = c;
    }
    return c;
}
/* Look up without creating: the allocation fallback uses it. NULL means this size class has no block yet. */
__attribute__((unused)) static ExtcRcClass *extc_rc_classSlot(const ExtcRcRegion *r, size_t ss) {
    ExtcRcClass *c = r->clsBkt[extc_rc_classBucket(ss)];
    while (c && c->ss != ss) c = c->next;
    return c;
}
/* Push a slab with a free slot onto the size class's chain head. Called only when !avail, so a block on the chain never enters twice. */
__attribute__((unused)) static void extc_rc_classPush(ExtcRcRegion *r, ExtcRcSlab *s) {
    ExtcRcClass *c = extc_rc_classNeed(r, s->ss);
    s->availPrev = (ExtcRcSlab *)0; if (c->head) c->head->availPrev = s; s->availNext = c->head;
    c->head = s;
    s->avail = 1;
}
