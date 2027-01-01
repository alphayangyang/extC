/* ---- Capacity release: one watermark, one bounded pass ----
 * Above the capacity watermark, unlink eligible empty slabs from both chains and the ownership registry
 * before queueing them. Exclude the bump block and slabs with incoming registrations.
 *
 * Sparse slabs stay linked. Discard only pages that overlap no occupied slot. Metadata and reuse links in
 * tid[] must survive page discard. zeroSmall clears slots on reuse. pgNext resumes interrupted work and
 * pgLive filters slabs by the last observed count.
 *
 * Visit, unlink, page-source and byte budgets limit each pass. The free queue drains separately. */
#ifndef EXTC_RC_CAP_MULT
#define EXTC_RC_CAP_MULT 2   /* capacity above this multiple of the live bytes is surplus and is handed back; 0 disables the pass.
                              * 2 is one dead generation, i.e. the reuse a growth step needs before it asks the OS. */
#endif
#ifndef EXTC_RC_RETURN_BYTES
#define EXTC_RC_RETURN_BYTES (256 << 10)   /* Payload byte budget per capacity release step. */
#endif
#ifndef EXTC_RC_RETURN_VISIT_MAX
#define EXTC_RC_RETURN_VISIT_MAX 256   /* blocks inspected per closing step: bounds the pass when nothing is surplus */
#endif
#ifndef EXTC_RC_RETURN_SLAB_MAX
#define EXTC_RC_RETURN_SLAB_MAX 16     /* blocks unlinked per closing step: each is O(1), this is the pause bound */
#endif
#ifndef EXTC_RC_RETURN_PAGE_MAX
#define EXTC_RC_RETURN_PAGE_MAX 8      /* blocks whose pages one closing step may inspect: bounds the occupancy scan */
#endif
#ifndef EXTC_RC_RETURN_FLOOR
#define EXTC_RC_RETURN_FLOOR (16 << 20)   /* reuse stock: capacity up to this many bytes above the watermark stays carved, so a shape that churns one
                                          * large buffer does not pay a page fault per round for capacity it is about to ask for again; 0 lets the
                                          * watermark alone decide. The stock is a constant, so M = live + O(#block) + floor still holds. */
#endif
#if EXTC_RC_SLAB_BITS > 19
#error "capacity pass: a block above 512 KiB needs a wider live-page summary (livepg[] is two 64-bit words)"
#endif
#if !defined(EXTC_CUSTOM_STORAGE) && (defined(__linux__) || defined(__unix__) || defined(__APPLE__))
#ifndef MADV_DONTNEED
#define MADV_DONTNEED 4   /* Linux and Darwin both number it 4; <sys/mman.h> is not included on purpose: it declares mmap(void *),
                            * and the language stdlib declares its own mmap for plates, so including the header conflicts with it. */
#endif
#if defined(__linux__) || defined(__APPLE__)
extern int madvise(void *, size_t, int);   /* same story: a BSD entry point, not a POSIX name */
#endif
#define EXTC_RC_MADVISE_OK 1
#else
#define EXTC_RC_MADVISE_OK 0
#endif
static long long extc_rc_slabRel __attribute__((unused));     /* blocks handed to the free queue by the capacity pass */
static long long extc_rc_retN __attribute__((unused));        /* closing steps that found capacity surplus */
static long long extc_rc_pageRel __attribute__((unused));     /* bytes given back to the OS by the capacity pass */
static long long extc_rc_pageTrimN __attribute__((unused));   /* blocks whose pages the pass inspected */
static long long extc_rc_capMax __attribute__((unused));       /* high-water of carved capacity (the [return] line) */
static long long extc_rc_capLiveMax __attribute__((unused));   /* high-water of the live bytes seen next to it */
/** @brief The policy, in one predicate: is carved capacity above the watermark the live set sets? */
__attribute__((unused)) static int extc_rc_surplus(ExtcRcRegion *r) {
    return EXTC_RC_CAP_MULT > 0 && r->capBytes > r->bytes * (int64_t)EXTC_RC_CAP_MULT + (int64_t)EXTC_RC_RETURN_FLOOR;   /* skip:return-watermark */
}
/** @brief Can this block hold an empty page at all? Arithmetic, not a payoff guess: a live slot covers at most one page per 4 KiB of slot plus one,
 *  so when that union bound already reaches the page count, the pass would read the whole bitmap to find nothing. */
__attribute__((unused)) static int extc_rc_pageWorth(ExtcRcSlab *s) {
    int64_t per = 1 + ((int64_t)s->ss >> 12);   /* pages one live slot can cover (it straddles at most one boundary) */
    return (int64_t)s->nLive * per < ((int64_t)s->nslots * (int64_t)s->ss) >> 12;
}
#if EXTC_RC_MADVISE_OK
/** @brief Give the payload pages of one block that hold no occupied slot back to the OS; returns the bytes released (<= budget). */
__attribute__((unused)) static int64_t extc_rc_pageTrimSlab(ExtcRcSlab *s, int64_t budget) {
    uint64_t livepg[2], cand[2];
    size_t first, last, p;
    uint32_t w;
    int64_t rel = 0;
    livepg[0] = 1u; livepg[1] = 0u;   /* page 0 carries the block header: never released */
    first = (EXTC_RC_SLAB_HDR + 4095) >> 12;   /* first page fully inside the payload */
    last = (EXTC_RC_SLAB_HDR + (size_t)s->nslots * s->ss) >> 12;   /* exclusive end: [first, last) is all payload */
    for (w = 0; w < s->nwords; w++) {
        uint64_t m = s->occ[w];
        while (m) {
            unsigned b = (unsigned)__builtin_ctzll(m);
            size_t off = EXTC_RC_SLAB_HDR + ((size_t)w * 64 + b) * s->ss;
            size_t p1 = (off + s->ss - 1) >> 12;   /* a slot may cross a page boundary: mark both pages */
            m &= m - 1;
            for (p = off >> 12; p <= p1; p++) livepg[p >> 6] |= (uint64_t)1 << (p & 63);
        }
    }
    /* Candidate = empty and inside the payload. The page bit is the whole idempotence argument: a page goes to the OS at most once per
     * residency, and only an allocation (which faults it back in) makes it a candidate again. */
    cand[0] = ~livepg[0];
    cand[1] = ~livepg[1];
    for (p = 0; p < first; p++) cand[p >> 6] &= ~((uint64_t)1 << (p & 63));
    for (p = last; p < 128; p++) cand[p >> 6] &= ~((uint64_t)1 << (p & 63));
    p = (s->pgNext >= 0) ? (size_t)s->pgNext : first;   /* resume where the budget cut the previous pass */
    while (p < last && rel < budget) {
        size_t q, pages, bytes;
        if (!(cand[p >> 6] & ((uint64_t)1 << (p & 63)))) { p++; continue; }
        q = p;
        while (q < last && (cand[q >> 6] & ((uint64_t)1 << (q & 63)))) q++;
        pages = q - p;
        bytes = pages * 4096;
        if ((int64_t)bytes > budget - rel) { pages = (size_t)((budget - rel) >> 12); bytes = pages * 4096; }
        if (bytes && madvise((char *)s + p * 4096, bytes, MADV_DONTNEED) == 0) {
            rel += (int64_t)bytes;
        }
        p += pages ? pages : 1;
    }
    if (p >= last) { s->pgNext = -1; s->pgLive = (int64_t)s->nLive; }   /* finished: only a change in nLive can make it worth another */
    else s->pgNext = (int32_t)p;   /* out of budget: resume here at the next closing step */
    extc_rc_pageRel += rel;
    extc_rc_pageTrimN++;
    return rel;
}
#endif
/** @brief Unlink a block that holds no live slot and queue it: capacity leaves the chain, the payload goes to the free queue. */
__attribute__((unused)) static void extc_rc_slabUnlink(ExtcRcRegion *r, ExtcRcSlab *s) {
    if (s->prev) s->prev->next = s->next; else r->slabs = s->next;
    if (s->next) s->next->prev = s->prev;
    if (s->avail) {
        if (s->availPrev) s->availPrev->availNext = s->availNext;
        else {
            ExtcRcClass *c = extc_rc_classSlot(r, s->ss);
            if (c && c->head == s) c->head = s->availNext;
        }
        if (s->availNext) s->availNext->availPrev = s->availPrev;
        s->avail = 0;
    }
    s->prev = (ExtcRcSlab *)0;
    s->availNext = (ExtcRcSlab *)0;
    s->availPrev = (ExtcRcSlab *)0;
    r->capBytes -= (int64_t)s->nslots * (int64_t)s->ss;   /* the block leaves the chain: capacity leaves with it */
    extc_rc_ownDel(s);
    extc_rc_fqPushOne(s);
}
/** @brief One bounded step of the capacity pass: while capacity is above the watermark, hand back dead blocks and dead pages. */
__attribute__((unused)) static long long extc_rc_returnStep(ExtcRcRegion *r) {
    if (!r) return 0;   /* skip:return-null */
    if (r->capBytes > extc_rc_capMax) extc_rc_capMax = r->capBytes;
    if (r->bytes > extc_rc_capLiveMax) extc_rc_capLiveMax = r->bytes;
    if (!extc_rc_surplus(r)) return 0;   /* skip:return-quiet */
    if (!r->trimCur) r->trimCur = r->slabs;   /* the previous step ran to the end of the chain: start over at the head */
    if (!r->trimCur) return 0;   /* no block at all */   /* skip:return-empty */
    long long rel = 0;
    int64_t pages = 0;
    int visits = 0, paged = 0;
    ExtcRcSlab *s = r->trimCur;
    extc_rc_retN++;
    while (s && visits < EXTC_RC_RETURN_VISIT_MAX && rel < EXTC_RC_RETURN_SLAB_MAX) {
        ExtcRcSlab *n = s->next;   /* read before the unlink: the cursor must survive it */
        visits++;
        if (s == r->bumpSlab) { s = n; continue; }   /* still being handed out */
        if (s->nLive == 0) {
            if (extc_rc_rsIncN) {   /* cross-region in-edges: the bulk reset path undoes them, this pass does not */
                uint32_t w;
                int held = 0;
                for (w = 0; w < s->nwords; w++) if (s->rsbit[w]) { held = 1; break; }
                if (held) { s = n; continue; }
            }
            extc_rc_slabUnlink(r, s);
            rel++;
            s = n;
            if (!extc_rc_surplus(r)) break;   /* the watermark is met: stop handing blocks back */
            continue;
        }
#if EXTC_RC_MADVISE_OK
        if (!s->big && paged < EXTC_RC_RETURN_PAGE_MAX && pages < EXTC_RC_RETURN_BYTES && s->pgNext < 0
            && s->pgLive != (int64_t)s->nLive && extc_rc_pageWorth(s)) {
            pages += extc_rc_pageTrimSlab(s, EXTC_RC_RETURN_BYTES - pages);
            paged++;
        }
#endif
        s = n;
    }
    r->trimCur = s;
    if (rel) { memset(r->allocHot, 0, sizeof(r->allocHot)); extc_rc_slabRel += rel; }
    return rel;
}
