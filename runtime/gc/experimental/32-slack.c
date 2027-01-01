/* A larger reservation lets the driver grow an extent without moving it.
 * Ordinary generated code reserves only the page-rounded request. */
#ifndef EXTC_RC_EXT_SLACK
#define EXTC_RC_EXT_SLACK 0   /* 0 = reserve exactly the request. 16 = reserve 16x the request, clamped to [SLACK_MIN, SLACK_MAX] */
#endif
#ifndef EXTC_RC_EXT_SLACK_MIN
#define EXTC_RC_EXT_SLACK_MIN (2 << 20)   /* a reserve below this is not worth a carve: the smallest block a payload can get is 2 MiB anyway */
#endif
#ifndef EXTC_RC_EXT_SLACK_MAX
#define EXTC_RC_EXT_SLACK_MAX (1 << 30)   /* one reserve is capped at 1 GiB of address space: past it the caller relocates once, and a 64 GiB arena still holds 64 of them */
#endif
#if EXTC_RC_EXT_SLACK > 0
__attribute__((unused)) static inline size_t extc_rc_reserveSize(size_t m) {
    size_t want = m * (size_t)EXTC_RC_EXT_SLACK;
    if (want < (size_t)EXTC_RC_EXT_SLACK_MIN) want = (size_t)EXTC_RC_EXT_SLACK_MIN;
    if (want > (size_t)EXTC_RC_EXT_SLACK_MAX) want = (size_t)EXTC_RC_EXT_SLACK_MAX;
    return want > m ? want : m;
}
#endif
/* [rt:bigslack] Grow a huge payload in place: the base, the bytes already written and the slab identity all stay, because the range was
 * reserved for bigMax bytes when it was carved. Returns the new capacity, or 0 when the payload cannot grow that far -- the reserve is
 * exhausted (or it was never carved from an arena), and the caller has to move it to a new object.
 * The grown window is not zeroed here: it was never written, so the kernel hands out a zero page on the first read, which is why growth
 * costs neither a copy nor page work up front. The bookkeeping that follows is the same as an allocation of the delta: the region
 * occupied, allocated and capacity bytes all grow, and the drop chain (which reads the slot stride) returns the bytes actually used.
 */
__attribute__((unused)) static size_t extc_rc_bigGrow(ExtcRcSlab *s, size_t n) {
    if (!s || !s->big) return 0;   /* skip:big-grow-notbig */
    size_t want = extc_rc_bigRound(n);
    if (want <= s->ss) return s->ss;   /* skip:big-grow-nogrow: already at least this large */
    if (want > s->bigMax) return 0;   /* skip:big-grow-exhausted: past the reserve, the caller relocates */
    size_t extra = want - s->ss;
    if (extra > (uint64_t)(INT64_MAX - s->region->allocBytes)) return 0;   /* skip:rt-grow-ledger */
#if EXTC_RC_ROUND_CAP_ENFORCE
    /* Decline before touching the bitmap. The relocating allocation can
     * close a round, whereas this helper must keep its slab pointer valid. */
    if (extra > (uint64_t)(s->region->roundAdmLimit - s->region->allocBytes)) return 0;   /* skip:rt-grow-admission */
#endif
#if EXTC_RC_WMARK
    if (s->wmark) {   /* the group bitmap is per slot and sized by the stride: rebuild it for the new stride, tail zeroed */
        size_t nwW = want / 4096u + ((want % 4096u) ? 1u : 0u);
        if (nwW > (size_t)s->wmW) {
            uint64_t *nw = (uint64_t *)extc_rt_realloc(s->wmark, nwW * sizeof(uint64_t));
            if (!nw) return 0;   /* skip:big-grow-nomem */
            memset(nw + s->wmW, 0, (nwW - (size_t)s->wmW) * sizeof(uint64_t));
            s->wmark = nw;
            s->wmW = (uint32_t)nwW;
        }
    }
#endif
    {
        int64_t delta = (int64_t)extra;
        s->ss = want;
        s->rcp = extc_rc_rcpOf(want);   /* slot lookup from a pointer follows the new stride */
#if EXTC_RC_TRACE
        extc_rc_trMgtCur += delta;
        if (extc_rc_trMgtCur > extc_rc_trMgtPeak) extc_rc_trMgtPeak = extc_rc_trMgtCur;
#endif
        s->region->bytes += delta;
        s->region->allocBytes += delta;
        s->region->capBytes += delta;   /* capacity keeps the same surplus over occupancy, so the return pass sees no new slack */
    }
    return s->ss;
}
