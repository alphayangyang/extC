/** @brief Budget of this step: base step + debt, **capped** (the window-bound guarantee). */
__attribute__((unused)) static size_t extc_rc_stepBudget(const ExtcRcRegion *r) {
    size_t d = r->wbDebt > 64 ? 64 : r->wbDebt;   /* at most 64 debts repaid per allocation (shading ~1-2/allocation, so drain>=shade still holds) */
    extc_rc_stepAssist = d;   /* assist share: the debt boost (counted in the same total under the unified budget) */
    return EXTC_RC_MARK_STEP + d;
}
/* A forced close charges marking and the first sweep as separate slices.
 * A normal poll may finish immediately after its last mark slice. */
static inline void extc_rc_markSlice(ExtcRcRegion *r, size_t budget) {
    extc_rc_markStep(r, budget ? budget : 1);
    r->wbDebt = 0;
}
static inline uint32_t extc_rc_sweepBudget(const ExtcRcRegion *r) {
    return EXTC_RC_SWEEP_BUDGET * (uint32_t)(extc_rc_pressure(r) ? EXTC_RC_SWEEP_PRESSURE_MUL : 1);
}
static inline void extc_rc_sweepSlice(ExtcRcRegion *r, uint32_t budget) {
    (void)extc_rc_sweepStep(r, budget ? budget : 1);
}
enum ExtcRcService { EXTC_RC_POLL, EXTC_RC_ADMIT, EXTC_RC_DRAIN };
static inline void extc_rc_service(ExtcRcRegion *r, enum ExtcRcService mode) {
    if (extc_rc_cancelIncomplete(r)) return;   /* skip:nosweep-abandon */
    if (r->marking) {
        if (extc_rc_pending(r)) {
            extc_rc_markSlice(r, mode == EXTC_RC_DRAIN ? UINT32_MAX : extc_rc_stepBudget(r));
            if (mode == EXTC_RC_ADMIT || extc_rc_pending(r)) return;   /* skip:rt-yield-mark */
        }
        extc_rc_finish(r);
    } else if (r->sweeping) {
        extc_rc_sweepSlice(r, mode == EXTC_RC_DRAIN ? UINT32_MAX : extc_rc_sweepBudget(r));
    }
}
/* Batched advance + window cap: one step every EXTC_RC_MARK_EVERY allocations; past the window it boosts. */
/* Inline: every dispatch point on the allocation path goes through here, and -O1 does not inline across call sites, so each pass adds a call/return;
 * the body is only a counter decrement and a capped computation, so inlining it into the allocation body barely grows. */
__attribute__((unused)) static inline __attribute__((always_inline)) size_t extc_rc_markAdvance(ExtcRcRegion *r) {
if (--r->markTick > 0) return 0;   /* skip:mark-tick */
    extc_rc_why = "advance";
    r->markTick = EXTC_RC_MARK_EVERY;
    int _pm = extc_rc_pressure(r) ? EXTC_RC_SWEEP_PRESSURE_MUL : 1;   /* pressure grows the step budget, not the tick spacing */
    if (_pm > 1) extc_rc_pressureN++;
    size_t _debt = r->wbDebt > EXTC_RC_ASSIST_CAP ? EXTC_RC_ASSIST_CAP : r->wbDebt;
    size_t b = ((size_t)EXTC_RC_MARK_EVERY * EXTC_RC_MARK_STEP + _debt) * (size_t)_pm;   /* debt cap (the purpose of ASSIST_CAP) */
    extc_rc_stepAssist = _debt;   /* assist share (counted in the same total under the unified budget) */
    if (r->allocBytes - r->markStartAlloc > EXTC_RC_MARK_WINDOW) b *= 8;
    if (b > (size_t)EXTC_RC_MARK_BATCH_MAX * (size_t)_pm) b = (size_t)EXTC_RC_MARK_BATCH_MAX * (size_t)_pm;   /* last window bound: never unlimited (the pressure multiplier is 1 or 4) */
    if (r->live > (int64_t)EXTC_RC_MARK_COLD_BYTES && b > (size_t)EXTC_RC_MARK_COLD_BATCH) { b = (size_t)EXTC_RC_MARK_COLD_BATCH; extc_rc_markColdN++; }   /* cold tier: a pop is a memory miss, so hold the same pause with fewer pops */
#if EXTC_RC_WORK_BUDGET > 0
    if (b > EXTC_RC_WORK_BUDGET) b = EXTC_RC_WORK_BUDGET;   /* under the unified budget the walk budget may not exceed the total either */
#endif
    unsigned long long _w0 = r->markWork;
    extc_rc_markSlice(r, b);
    if (!extc_rc_pending(r)) r->markDone = 1;
    return (size_t)(r->markWork - _w0);   /* work units this advance consumed (pops + words + seg), for the byte quota */
}
/* Inlining lets the compiler specialize slot size and zeroing length at each allocation site. Disable it
 * to share one body. Keep a single signature so structural checks see one function under either setting. */
#ifndef EXTC_RC_ALLOC_INLINE
#define EXTC_RC_ALLOC_INLINE 1
#endif
