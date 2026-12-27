#if EXTC_RC_ROUND_CAP_ENFORCE
/* ---- Round admission cap, enforce mode [rt:roundcap] (the contract is in 00-head.c) ----
 * Admission funds collection, so the cap is enforced on the allocation path: when a request would cross the
 * cap, the round is closed on the spot in bounded slices before that request is admitted. Marking drains with
 * the same stepBudget the hot step uses; the sweep drains with the existing SWEEP_BUDGET*pressure words per
 * slice. One slice is the admission budget; past it the allocating call blocks (the same slices, repeated). */
static long long extc_rc_capForced, extc_rc_capBlocked;
/* Measurement only, never a decision: admission slices one forced close drained, summed and at its largest.
 * blocked stays the boolean (_slices > 1); these two say how much of the stall the close really cost. */
static long long extc_rc_capSlicesTotal, extc_rc_capSlicesMax;
#else
/* ---- Round admission cap, detect-only mode (the default) [rt:roundcap] (the contract is in 00-head.c) ----
 * Nothing is deferred and no round is closed early: an admission that leaves the round ledger over the frozen
 * cap only bumps counters, and the exit hook reports them. The hot path pays one load and one not-taken
 * branch: roundAdmLimit is INT64_MAX outside a round, markStartAlloc + roundCap while a round is in flight. */
static long long extc_rc_capWouldForce, extc_rc_capOverPeak, extc_rc_capRounds;
#endif
static int extc_rc_capArmed;
static void extc_rc_capDump(void) {
#if EXTC_RC_ROUND_CAP_ENFORCE
    if (extc_rc_capForced || extc_rc_capBlocked)
        fprintf(stderr, "[cap] forced=%lld blocked=%lld slices_total=%lld slices_max=%lld\n",
                extc_rc_capForced, extc_rc_capBlocked, extc_rc_capSlicesTotal, extc_rc_capSlicesMax);
#else
    if (extc_rc_capWouldForce)
        fprintf(stderr, "[cap] would_force=%lld admitted_over=%lld rounds=%lld\n",
                extc_rc_capWouldForce, extc_rc_capOverPeak, extc_rc_capRounds);
#endif
}
#if EXTC_RC_ROUND_CAP_ENFORCE
__attribute__((unused)) static void extc_rc_roundCapClose(ExtcRcRegion *r) {
    int _slices = 0, _blocked = 0;
    if (__atomic_exchange_n(&extc_rc_capArmed, 1, __ATOMIC_RELAXED) == 0) atexit(extc_rc_capDump);   /* thread-safe arm: plain read/write would race under gate-tsan */
    (void)__atomic_fetch_add(&extc_rc_capForced, 1, __ATOMIC_RELAXED);   /* several regions/threads may hit the cap at once */
    while (r->marking || r->sweeping) {
        extc_rc_service(r, EXTC_RC_ADMIT);
        _slices++;
        if (_slices > 1) _blocked = 1;   /* one slice is the admission budget: past it the allocation blocks */
    }
    if (_blocked) (void)__atomic_fetch_add(&extc_rc_capBlocked, 1, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&extc_rc_capSlicesTotal, (long long)_slices, __ATOMIC_RELAXED);   /* measurement only */
    {   /* slices_max: same relaxed CAS loop the detect block uses for overPeak (several regions/threads may close at once) */
        long long _sm = __atomic_load_n(&extc_rc_capSlicesMax, __ATOMIC_RELAXED);
        while ((long long)_slices > _sm && !__atomic_compare_exchange_n(&extc_rc_capSlicesMax, &_sm, (long long)_slices, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
    }
}
#else
/* Cold side of the detect check: one over-cap admission. The allocation fast path only compares allocBytes
 * against roundAdmLimit (one load, one not-taken branch); everything else happens here, out of line. */
__attribute__((unused, noinline)) static void extc_rc_capNote(ExtcRcRegion *r) {
    long long _over = (long long)((r->allocBytes - r->markStartAlloc) - r->roundCap), _pk;
    (void)__atomic_fetch_add(&extc_rc_capWouldForce, 1, __ATOMIC_RELAXED);   /* several regions/threads may report at once */
    if (!r->roundCapFired) {
        r->roundCapFired = 1;   /* one round counts once, and only the first hit arms the exit hook */
        if (__atomic_exchange_n(&extc_rc_capArmed, 1, __ATOMIC_RELAXED) == 0) atexit(extc_rc_capDump);
        (void)__atomic_fetch_add(&extc_rc_capRounds, 1, __ATOMIC_RELAXED);
    }
    _pk = __atomic_load_n(&extc_rc_capOverPeak, __ATOMIC_RELAXED);
    while (_over > _pk && !__atomic_compare_exchange_n(&extc_rc_capOverPeak, &_pk, _over, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}
#endif
