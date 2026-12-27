/* Number of regions that have participated in rc. Monotonic: once a second region participates, the assignment fast path is off for good. */
__attribute__((unused)) static size_t extc_rc_partN;

/* Record that "this region has participated in rc". Criterion: with **only one region participating**, every rc object is inside it and
 * the assignment host must be it too, so no cross-region edge is possible and the whole lookup+registration on the assignment path can be skipped.
 * Unlike "was anything registered", this flag is maintained **unconditionally** by allocation and assignment, so the fast path cannot starve it. */
__attribute__((unused)) static inline void extc_rc_notePart(ExtcRcRegion *r) {
    if (r && !r->part) { r->part = 1; extc_rc_partN++; }
}
/* EXTC_RC_M_MAX is in bytes. The sentinel -1 means unread. Zero selects three times the last live
 * measurement, with no implicit wall before a positive measurement. The wall influences trigger placement
 * and work budgets. It cannot by itself bound RSS. */
__attribute__((unused)) static long long extc_rc_mmax = -1;
__attribute__((unused)) static long long extc_rc_thrMax, extc_rc_scaleMax, extc_rc_pressureN, extc_rc_wallWarned;
/* [work] reports the peak effective wall and the latest wall and threshold from thrUpd. */
__attribute__((unused)) static long long extc_rc_mmaxNow, extc_rc_mmaxUsed, extc_rc_thrNow;
    __attribute__((unused)) static long long extc_rc_maxReqNow, extc_rc_resNow;
__attribute__((unused)) static long long extc_rc_quotaDeadlineHits, extc_rc_quotaChecks, extc_rc_quotaHitsRound, extc_rc_quotaChecksRound;   /* [quota]: deadline stops / deadline loops / per-round counters (the sweepBegin line publishes and resets them) */
__attribute__((unused)) static int extc_rc_pressLast;
__attribute__((unused)) static void extc_rc_mmaxArm(void) {
    if (extc_rc_mmax < 0) {
        const char *_mz = getenv("EXTC_RC_M_MAX");
        extc_rc_mmax = (_mz && *_mz) ? atoll(_mz) : 0;
        if (extc_rc_mmax < 0) extc_rc_mmax = 0;
    }
}
__attribute__((unused)) static inline int64_t extc_rc_mmaxEff(const ExtcRcRegion *r) {
    extc_rc_mmaxArm();
    if (extc_rc_mmax > 0) return extc_rc_mmax;   /* skip:m-max-explicit */
    return r->live > 0 ? r->live * 3 : 0;   /* implicit 3 x live: 0 while unswept, i.e. no cap before the first round */
}
/* Pressure = near the memory wall. The trigger line already sits below the wall; this flag decides how much work one step may do. */
__attribute__((unused)) static inline int extc_rc_pressure(const ExtcRcRegion *r) {
    int64_t m = extc_rc_mmaxEff(r);
    if (m <= 0) return 0;   /* skip:no-wall */
    if ((int64_t)r->bytes >= m - m / 8) { extc_rc_pressLast = 1; return 1; }   /* >= 7/8 of the wall */   /* skip:rt-pressure-wall */
    if (r->thr > 0 && r->thr < INT64_MAX / 4 && (int64_t)r->bytes > r->thr * 4) { extc_rc_pressLast = 1; return 1; }   /* skip:rt-pressure-threshold */
    return 0;
}
