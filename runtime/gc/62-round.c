/* Finish: marking is done but the round is still open, so close the barrier now and start a (stepped) sweep.
 * Only finish, **do not start a new round** -- going through collect would start a new round and immediately fill the space just reclaimed. */
__attribute__((unused)) static int extc_rc_seal(ExtcRcRegion *r) {
    if (extc_rc_cancelIncomplete(r) || !r->marking || extc_rc_pending(r)) return 0;   /* skip:finish-early */
    extc_rc_why = "finish";
    r->marking = 0;
    r->live = r->markedBytes > 0 ? r->markedBytes : r->live;
    extc_rc_thrUpd(r);
    r->markDone = 0;
    {   /* R4 pairing self-check: a region marked true contributed +1; the **old value** of the atomic decrement must be >= 1.
         * Old value 0 means underflow: this region never contributed +1, or its count lost an update to another thread's plain ++/--. */
        int _wb0 = extc_rc_wbAdd(-1);
        if (_wb0 < 1) extc_rc_oops("R4: barrier participant underflow on finish");
    }
    r->visitedBytes = r->allocBytes;
    r->roundVisitedBytes = r->allocBytes;
#if EXTC_RC_TRACE
    extc_rc_trMarkEnd = r->allocBytes - extc_rc_trAlloc0;
#endif
    extc_rc_sweepBegin(r);
    return 1;
}
/* Only a successful phase transition earns a first sweep slice. */
static void extc_rc_finish(ExtcRcRegion *r) {
    if (extc_rc_seal(r)) extc_rc_sweepSlice(r, extc_rc_sweepBudget(r));
}
/* Start a round: set "in flight", record round credit, push seeds. Shared by step / collect so the two cannot drift apart. */
__attribute__((unused)) static void extc_rc_begin(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    if (extc_rc_cancelIncomplete(r) || r->marking || r->sweeping) return;   /* skip:nosweep-abandon skip:rt-mark-busy */
#if EXTC_RC_ELIDE_VERIFY
    /* Verify-mode invariant: a new round starts with every slab's nMark and every mark word at zero. The O(1) slab reset trusts nMark == 0;
     * a stale roll-up would let it reset a slab that still holds live objects. A mismatch is reported and counted, never repaired silently. */
    {
        int _shown = 0;
        ExtcRcSlab *_vs = r->slabs;
        while (_vs) {
            unsigned long long _pop = 0;
            for (uint32_t _vw = 0; _vw < _vs->nwords; _vw++) _pop += (unsigned long long)__builtin_popcountll(_vs->mark[_vw]);
            if (_vs->nMark != 0 || _pop != 0) {
                extc_rc_elideMismatch++;
                if (_shown < 3) { _shown++; fprintf(stderr, "[elide] markbegin-mismatch slab=%p nMark=%u pop=%llu\n", (void *)_vs, _vs->nMark, _pop); }
            }
            _vs = _vs->next;
        }
    }
#endif
    extc_rc_shadeNextGen();   /* a new mark generation starts: all black records of the previous generation are void */
    r->marking = 1;
    r->visitedBytes = r->allocBytes;   /* starting a round spends the credit (otherwise credit would never run out when sweeps do not complete) */
    r->roundVisitedBytes = r->allocBytes;
    r->markedBytes = 0;
    r->markTick = EXTC_RC_MARK_EVERY;
    r->markStartAlloc = r->allocBytes;
    /* [rt:roundcap] freeze this round admission cap from the previous round live set, with the 1 MiB floor
     * rule: cap = max(live, EXTC_RC_FLOOR)/2 (EXTC_RC_ROUND_CAP > 0 is the absolute test override). The first
     * round has live = 0, so its cap is F/2; a cap of 0 would admit nothing, so one byte is the floor. Both
     * modes run this: detect mode only compares against it, enforce mode closes the round on a crossing. */
    {
        int64_t _L = r->live > (int64_t)EXTC_RC_FLOOR ? r->live : (int64_t)EXTC_RC_FLOOR;
        r->roundCap = EXTC_RC_ROUND_CAP > 0 ? (int64_t)EXTC_RC_ROUND_CAP : _L / 2;
        if (r->roundCap < 1) r->roundCap = 1;
        r->roundCapOn = 1;
        r->roundCapFired = 0;
        r->roundAdmLimit = r->roundCap > INT64_MAX - r->markStartAlloc ? INT64_MAX : r->markStartAlloc + r->roundCap;
    }
#if EXTC_RC_TRACE
    extc_rc_trSince = r->allocBytes - extc_rc_trPrevAlloc;
    extc_rc_trPrevAlloc = r->allocBytes;
    extc_rc_trAlloc0 = r->allocBytes;
    extc_rc_trMarkEnd = 0;
    extc_rc_trBulk0 = (long long)extc_rc_seBulkSlots;
    extc_rc_trWork0 = r->markWork;
    extc_rc_trDl0 = extc_rc_quotaDeadlineHits;
    extc_rc_trFq0 = extc_rc_fqDrained;
    extc_rc_trRel0 = extc_rc_slabRel;
    extc_rc_trQuotaCalls = extc_rc_trQuotaReq = extc_rc_trQuotaUsed = 0;
    extc_rc_trFreedSlot = extc_rc_trFreedWord = 0;
    extc_rc_trFreedSlots0 = r->freedSlots;
    extc_rc_trCap0 = r->capBytes;
    extc_rc_trPops = extc_rc_trWords = extc_rc_trSeg = 0;
    extc_rc_trSweepWords = extc_rc_trFreed = extc_rc_trElide = 0;
    extc_rc_trRoundBytes = 0;
    extc_rc_trOpen = r;
    extc_rc_trOpenWork0 = r->markWork;
    extc_rc_trOpenAlloc0 = r->allocBytes;
    extc_rc_trAllocs = 0;
    extc_rc_trRoundReset();
    extc_rc_trCurRegion = extc_rc_trRegionIdOf(r);
    extc_rc_trRoundId = (long long)r->swId + 1;
    fprintf(stderr, "[t2rs] region=%lld round=%lld alloc=%lld live=%lld thr=%lld new=%lld\n",
            extc_rc_trCurRegion, extc_rc_trRoundId, (long long)r->allocBytes, (long long)r->live,
            (long long)r->thr, (long long)r->bytes);
#endif
    extc_rc_wbAdd(1);   /* participant count (multiple regions, possibly several threads marking at once) */
    extc_rc_markBegin(r, roots, nroots);
}
/* Hot-path entry: **advance one step only**; finish on the spot once this round is done. The us window relies on this. */
__attribute__((unused)) static size_t extc_rc_step(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    extc_rc_why = "step";
    if (extc_rc_cancelIncomplete(r)) return 0;   /* skip:nosweep-abandon */
    if (!r->marking && !r->sweeping) extc_rc_begin(r, roots, nroots);
    extc_rc_service(r, EXTC_RC_POLL);
    return r->swFreed;
}
/* Contract entry (API / unit tests / settle / account queries): **finish one round within the call**. */
__attribute__((unused)) static size_t extc_rc_collect(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    EXTC_RC_TICK(3);   /* per-part timing (`EXTC_RC_TIME=1`) */
    extc_rc_why = "collect";
    if (extc_rc_cancelIncomplete(r)) return 0;   /* skip:nosweep-abandon */
    if (!r->marking && !r->sweeping) extc_rc_begin(r, roots, nroots);
    extc_rc_settle(r);   /* go on until the sweep is done too: the contract is one full round */
    return r->swFreed;
}

/* Share the same timing boundary with MIR after publishing its roots. */
static int extc_rc_timedStep(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    long long _p0 = 0, _p1 = 0, _pc0 = 0;
    int _pcr;
    extc_rc_pauseArm();
    if (extc_rc_pauseOn) { _p0 = extc_rc_pauseNow(); _pc0 = extc_rc_chanClock(); }
    _pcr = (int)extc_rc_step(r, roots, nroots);   /* hot path: one step, then finish as soon as done */
    if (extc_rc_pauseOn) {
        _p1 = extc_rc_pauseNow();
        extc_rc_pauseTotal += _p1 - _p0;
        if (_p1 - _p0 > extc_rc_pauseMax) { extc_rc_pauseMax = _p1 - _p0; }
        extc_rc_pauseN++;
        extc_rc_chanNote(2, extc_rc_chanClock() - _pc0, _pcr > 0 ? (long long)_pcr : 0);
    }
    return _pcr;
}

/* Collect only when pressure is reached: return the number of slots reclaimed; return -1 below the pressure line and touch nothing. */
__attribute__((unused)) static int extc_rc_maybeCollect(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    extc_rc_why = "maybe";
    if (extc_rc_cancelIncomplete(r)) return -1;   /* skip:nosweep-abandon */
    if (r->marking && extc_rc_pending(r)) {   /* advance; when done let it through so collect can finish with the root table */
        extc_rc_markAdvance(r);   /* advance in batches */
    }
    if (r->marking && extc_rc_pending(r)) return 0;   /* skip:marking-resume */
    if (r->sweeping) {
        extc_rc_service(r, EXTC_RC_POLL);
        return !r->sweeping;   /* skip:sweeping-resume */
    }
    if (!r->marking && (!extc_rc_shouldSweep(r) || !extc_rc_roundOk(r))) return -1;   /* skip:no-trigger */   /* start a round: pressure + round credit; in-flight/finishing always pass */
    return extc_rc_timedStep(r, roots, nroots);
}
