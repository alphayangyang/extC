/* ---- Debt flag (subset B): an inner frame allocates into an outer region [rt:owe] ----
 *
 * The inner frame's static root table is incomplete for a region **owned by an outer frame** (live references from other frames on the call stack are not in the table),
 * so it cannot sweep that region; but it can record "one collection owed" on the region. The one that acts is **the frame that owns it**,
 * and it happens **before that frame's next call** -- at that moment it has no active callee subtree, and its own
 * static root table (this frame's locals + parameters + globals) is the complete seed set. Therefore frame-level "roots unreliable"
 * flags are **not needed**: those are only required for the whole runtime root stack.
 *
 * Under multiple threads this record needs no thread-local storage: it is only recorded and settled on call chains where `parTls` is false
 * (TLS ownership is ambiguous, so no debt is issued there), and those frames all sit on the main thread's single call chain.
 *
 * Better too little than wrong: if the owner frame never calls again (`main` calls a callee only once) the debt stays forever and the
 * region waits until the frame is destroyed -- a relaxed upper bound, not a dangling pointer. */
__attribute__((unused)) static void extc_rc_owe(ExtcRcRegion *r) { r->owe = 1; }
__attribute__((unused)) static int extc_rc_owed(const ExtcRcRegion *r) { return r->owe; }
/* Owner-side settlement must honor noSweep even when the region owes work (obligation 7). */
__attribute__((unused)) static int extc_rc_checkOwed(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    extc_rc_why = "owed";
    /* An owner poll pays one batch. Explicit settle drains the remainder. */
    if (extc_rc_cancelIncomplete(r)) { r->owe = 0; return -1; }   /* skip:nosweep-abandon */
    if (r->sweeping) {
        extc_rc_service(r, EXTC_RC_POLL);
        return !r->sweeping;
    }
    if (!r->owe) return -1;   /* skip:no-owe */
    if (r->marking) {
        r->owe = 0;
        if (extc_rc_pending(r)) extc_rc_markAdvance(r);
        if (!extc_rc_pending(r)) extc_rc_finish(r);
        return 0;
    }
    if (r->roundVisitedBytes != 0 && !extc_rc_roundOk(r)) return -1;   /* skip:owe-credit */   /* settling point: the first round is paid unconditionally */
    r->owe = 0;
    long long _p0 = 0, _p1 = 0, _pc0 = 0;
    int _pcr;
    extc_rc_pauseArm();
    if (extc_rc_pauseOn) { _p0 = extc_rc_pauseNow(); _pc0 = extc_rc_chanClock(); }
    _pcr = (int)extc_rc_step(r, roots, nroots);   /* settling point: advance; settlement relies on the hot path/settle as a backstop */
    if (extc_rc_pauseOn) {
        _p1 = extc_rc_pauseNow();
        extc_rc_pauseTotal += _p1 - _p0;
        if (_p1 - _p0 > extc_rc_pauseMax) { extc_rc_pauseMax = _p1 - _p0; }
        extc_rc_pauseN++;
        extc_rc_chanNote(2, extc_rc_chanClock() - _pc0, _pcr > 0 ? (long long)_pcr : 0);
    }
    return _pcr;
}

__attribute__((unused)) static int64_t extc_rc_bytes(const ExtcRcRegion *r) { extc_rc_settle((ExtcRcRegion *)r); return r->bytes; }
__attribute__((unused)) static int64_t extc_rc_live(const ExtcRcRegion *r) { extc_rc_settle((ExtcRcRegion *)r); return r->live; }
__attribute__((unused)) static int64_t extc_rc_scale(const ExtcRcRegion *r) { extc_rc_settle((ExtcRcRegion *)r); return r->scale; }
__attribute__((unused)) static size_t extc_rc_sweeps(const ExtcRcRegion *r) { extc_rc_settle((ExtcRcRegion *)r); return r->sweeps; }
__attribute__((unused)) static size_t extc_rc_freedSlots(const ExtcRcRegion *r) { extc_rc_settle((ExtcRcRegion *)r); return r->freedSlots; }
/* **Hint** used by the trigger path to pick "which piece has the most garbage": `bytes - live`, with **no settle**.
 * Why it must be separate: the contract of `extc_rc_bytes/live` is "accounts are final when observed", so settle first, and that would do an
 * **unbounded drain** of the round in flight. Segmented triggering evaluates every piece on each trigger, and this path sits in the mutator hot loop, so
 * every trigger would pay an O(round in flight) pause.
 * A trigger only needs an **order**: `live` from the last completed round is enough. Direction: an older `live` overestimates garbage,
 * so it triggers sooner and reclaims sooner (conservative), never later. */
__attribute__((unused)) static int64_t extc_rc_garbageHint(const ExtcRcRegion *r) {
    return r->bytes - r->live;
}
__attribute__((unused)) static size_t extc_rc_slabCount(const ExtcRcRegion *r) {
    size_t n = 0;
    for (ExtcRcSlab *s = r->slabs; s; s = s->next) n++;
    return n;
}
