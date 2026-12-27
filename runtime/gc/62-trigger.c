/* An empty sweep increases the scale. Occupancy alone cannot distinguish reachable growth from garbage. */
/* Cache the threshold for allocation checks. On scale multiplication overflow, zero requests a trigger on
 * positive occupancy. */
__attribute__((unused)) static void extc_rc_thrUpd(ExtcRcRegion *r) {
    int64_t scale = r->scale > 0 ? r->scale : 1;
    /* Compute max(k * live, floor) * scale before applying the wall. Cache k on first use. */
    static int64_t extc_rc_winK;   /* Zero means the environment value has not been read. */
    if (extc_rc_winK == 0) {
        const char *kw = getenv("EXTC_RC_WINDOW_K");
        extc_rc_winK = (kw && *kw) ? atoll(kw) : 2;
        if (extc_rc_winK < 1) extc_rc_winK = 2;
    }
    int64_t thr = r->live * extc_rc_winK;
    if (thr < r->floor) thr = r->floor;
    if (scale > 1 && thr > INT64_MAX / scale) { r->thr = 0; return; }   /* skip:rt-trigger-overflow */
    thr *= scale;
    /* Reserve live/4 below the wall. Only an explicit wall also reserves the largest observed request, limited
     * to live. The floor wins if the resulting cap is smaller. This adjusts the trigger and does not reject
     * allocations. */
    int64_t _wall = extc_rc_mmaxEff(r);
    int64_t _res = 0;   /* heap kept free above the trigger line (admission reserve) */
    if (_wall > 0) {
        _res = r->live / 4;   /* b = 256 => L/4: the biggest batch one scan step leaves behind */
        if (extc_rc_mmax > 0 && r->maxReq > _res) {   /* admission by request size: reserve one biggest-request-worth of heap, explicit wall only (see above) */
            _res = r->maxReq;
            if (_res > r->live) _res = r->live;   /* never push the trigger line below the live set: that would collect on every allocation */
        }
        int64_t _cap = _wall - _res;
        if (_cap < r->floor) {
            _cap = r->floor;
            if (!extc_rc_wallWarned) {   /* report once, and only when the wall was asked for explicitly or a diagnostic switch is on: a bench run keeps stderr empty */
                extc_rc_wallWarned = 1;
                if (extc_rc_mmax > 0 || extc_rc_pauseOn > 0 || getenv("EXTC_RC_STATS") || getenv("EXTC_RC_TIME"))
                    fprintf(stderr, "[mmax] memory wall unreachable: M_max=%lld floor=%lld; using floor\n", (long long)_wall, (long long)r->floor);
            }
        }
        if (thr > _cap) thr = _cap;
    }
    r->thr = thr;
    if (thr > extc_rc_thrMax) extc_rc_thrMax = thr;
    if (scale > extc_rc_scaleMax) extc_rc_scaleMax = scale;
    extc_rc_thrNow = thr;
    extc_rc_maxReqNow = r->maxReq; extc_rc_resNow = _res;
    extc_rc_mmaxNow = _wall;
    if (_wall > extc_rc_mmaxUsed) extc_rc_mmaxUsed = _wall;
}
/* Round credit: separate from the targeted-release credit -- release spends visitedBytes every time, so sharing one counter would starve round start. */
/* Both are asked once per op (targeted-release points in generated code), so `inline` lets the call site flatten them
 * and saves a call/return; no `always_inline`, the compiler decides stack depth per call site. */
__attribute__((unused)) static inline int extc_rc_roundOk(const ExtcRcRegion *r) {
    int64_t need = r->live > r->floor ? r->live : r->floor;
    if (extc_rc_pressure(r)) need /= EXTC_RC_SWEEP_PRESSURE_MUL;   /* pressure relaxes the pace only: earlier round start, same soundness conditions */
    return r->allocBytes - r->roundVisitedBytes >= need;
}
__attribute__((unused)) static inline int extc_rc_shouldSweep(const ExtcRcRegion *r) {
    if (r->noSweep) return 0;   /* an in-edge whose host cannot be traced: this region is reclaimed by counting only */   /* skip:nosweep */
#if EXTC_RC_SWEEP_FREE
    /* The whole program is proven **acyclic**: every unreachable object is eventually released on the spot when its count hits zero, so a sweep has nothing to do, so
     * do not sweep. Erring this way means "should have swept but did not", so memory grows (not a dangling pointer). */
    return 0;   /* skip:sweepfree */
#else
    /* Triggering looks only at pressure: credit is not a trigger, it only decides whether targeted release should do one O(live set) walk */
    return r->bytes > r->thr && extc_rc_roundOk(r);   /* round credit: a separate counter, targeted release does not spend it */
#endif
}
