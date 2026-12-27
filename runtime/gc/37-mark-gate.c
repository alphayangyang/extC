static int extc_rc_wb;   /* Number of regions marking. Writers use atomic updates. Plain reads of the gate require separate synchronization analysis. */
/* Keep the atomic update out of the inline barrier path. */
__attribute__((unused, noinline)) static int extc_rc_wbAdd(int d) {
    return __atomic_fetch_add(&extc_rc_wb, d, __ATOMIC_RELAXED);
}
__attribute__((unused)) static void extc_rc_finish(ExtcRcRegion *r);   /* the allocation path's finish needs it */
static size_t extc_rc_abort(ExtcRcRegion *r);
static size_t extc_rc_markStep(ExtcRcRegion *r, size_t budget);

/* Local work frontier, shared by every scheduler. A suspended cursor is
 * normally accompanied by an active cursor. Never seal over either. */
static inline int extc_rc_pending(const ExtcRcRegion *r) {
#ifdef EXTC_MIR_FRAME_SEEDS
    if (r->rootFrame) return 1;   /* skip:rt-pending-frame */
#endif
#ifdef EXTC_MIR_WIDE_SEEDS
    if (r->wideCount) return 1;   /* skip:rt-pending-wide */
#ifdef EXTC_MIR_FRAME_TAILS
    if (r->tails) return 1;   /* skip:rt-pending-tail */
#endif
#endif
#ifdef EXTC_MIR_PIN_SEEDS
    if (r->pinNext < r->pinEnd) return 1;   /* skip:rt-pending-pin */
#endif
    return !r->seedsDone || r->msp || r->scanObj || r->savedScans;
}
static inline int extc_rc_cancelIncomplete(ExtcRcRegion *r) {
    if (!r->noSweep) return 0;   /* skip:rt-sweep-allowed */
    if (r->marking || r->sweeping) extc_rc_abort(r);
    return 1;
}
