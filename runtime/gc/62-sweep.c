/* ---- Stepped (interruptible) sweep: one word (64 slots) per sweepWord, cursor kept in the region [rt:sweep] ----
 *
 * Sweeping a whole region in one go makes the pause proportional to the region's contents. Here it is cut into "N words per step":
 *   - `sweepBegin` sets the cursor and bumps the round number; `sweepWord` sweeps one word (releases unmarked objects,
 *     clears that word's mark bits, and stamps a slab with this round's number once it is fully swept);
 *   - `sweepStep(budget)` sweeps at most budget words; only on reaching the end does it settle the accounts (self-tuning multiplier, `live`,
 *     threshold, `sweeps++`);
 *   - objects **allocated during sweep are marked black at the allocation point**, only at positions the cursor has not reached (see `extc_rc_alloc`);
 *   - while a sweep is unfinished, trigger points only continue it and never start a new mark (marking relies on "the mark bitmap is clear");
 *   - rounds in `noSweep` regions (obligation 7) are **abandoned**: the round in flight is voided on the spot and not one byte is swept afterwards;
 *   - account queries (`extc_rc_bytes` etc.) and the debt-settling points first "settle": they push the round in flight to the end,
 *     so that "the accounts of one collection" are final when observed.
 *
 * The final accounts do not recompute occupied payload: `bytes` is maintained incrementally by `extc_rc_alloc` (+ss) and `extc_rc_freeSlot`
 * (-ss), so recomputing is pure waste. */
/* Slab-level bulk reset: a slab in which **not one slot is marked** holds no reachable object at all, so its whole payload is garbage.
 * One pass over the occupancy bitmap decides it; when the test holds, the slab is reset in O(1) instead of releasing slot by slot (extc_rc_sweepWord).
 * Preconditions checked here: the no-count tier (this text is not emitted for the counting tier, where hold/rscnt need per-slot maintenance),
 * extc_rc_rsIncN == 0 (with registered cross-region in-edges every live slot has to withdraw its out-edges one by one), and no huge block
 * (payload outside the slab, a single slot: extc_rc_freeSlot is the only correct path).
 * Invariant that makes the reset sound: every pinned value has been traced before the round seals, so a slab whose
 * occ & mark is empty everywhere cannot hold one; in the counting tier a holder count above 0 implies the same. -DEXTC_RC_SHADE_GUARD=1 checks the pin half.
 * Cost: O(nwords) bitmap reads with an early exit at the first marked slot; a dead slab pays the full pass and saves one release per slot. */
static long long extc_rc_seBulkReset, extc_rc_seBulkSlots, extc_rc_seSwept;
#if EXTC_RC_NOCOUNT
__attribute__((unused)) static int extc_rc_sweepElide(ExtcRcRegion *r) {
    ExtcRcSlab *s = r->swSlab;
    if (!s) return 0;                     /* skip:elide-no-slab */
    if (s->big) return 0;                 /* skip:elide-big */
#if EXTC_RC_GROUP
    /* A container slab is decided by the group arm (kept or reset whole, or fallen through to the
     * word path while the group is still being swept): a whole-slab elision here would free a
     * block the container still lists and put it back on a size-class chain. */
    if (s->gidx != 0) return 0;
#endif
    if (r->foreign) return 0;             /* skip:elide-foreign */
    if (s->nMark != 0) return 0;          /* skip:elide-reachable */
    /* Every slot is unreachable: count the occupied ones, paid only on a slab that is about to be reset wholesale. */
    for (uint32_t w = 0; w < s->nwords; w++) if (s->rsbit[w]) return 0;   /* skip:elide-xregion */
    size_t live = (size_t)s->nLive;   /* roll-up: no bitmap scan is needed here */
#if EXTC_RC_SHADE_GUARD
    /* Invariant self-check: no pinned value may live in a slab whose occupancy has no marked slot (see the comment above). */
    if (extc_rc_pinN) {
        for (size_t pi = 0; pi < extc_rc_pinCap; pi++) {
            ExtcRcPin *pp = &extc_rc_pins[pi];
            if (pp->slot && pp->rg == r && (uintptr_t)extc_rc_slabOf(pp->v) == (uintptr_t)s) extc_rc_sgBad++;
        }
    }
#endif
    /* Whole slab dead: clear both bitmaps in bulk and hand the slab back to the bump path. The byte count tracks occupied payload only;
     * rsbit stays clear because rsIncN == 0 means no cross-region in-edge can ever have been registered. */
#if EXTC_RC_ELIDE_VERIFY
    /* Bitmap cross-check: the roll-up is the only reason the reset may run, so prove the bitmaps agree before retiring the block. */
    {
        uint32_t _w;
        uint32_t _occ = 0;
        for (_w = 0; _w < s->nwords; _w++) {
            if (s->mark[_w] || s->rsbit[_w]) { extc_rc_elideMismatch++; return 0; }   /* skip:elide-verify-mismatch */
            _occ += (uint32_t)__builtin_popcountll(s->occ[_w]);
        }
        if (_occ != s->nLive) { extc_rc_elideMismatch++; return 0; }   /* skip:elide-verify-nlive */
    }
#endif
#if EXTC_RC_TRACE
    extc_rc_trMgtCur -= (long long)live * (long long)s->ss;
#endif
    r->bytes -= (int64_t)live * (int64_t)s->ss;
    r->freedSlots += (int64_t)live;
    r->swFreed += (int64_t)live;
    s->bump = 0;
    s->freelist = -1;
    memset(s->occ, 0, (size_t)s->nwords * sizeof(uint64_t));
    memset(s->mark, 0, (size_t)s->nwords * sizeof(uint64_t));
    if (s->wmark) memset(s->wmark, 0, (size_t)s->nslots * (size_t)s->wmW * sizeof(uint64_t));   /* [rt:wmark]: back to never-issued */
#if EXTC_RC_WEAK
    /* [rt:weak]: every slot is freed at once, so one pass over the version table retires them all; a weak reference cannot tell
     * the difference between a slot freed one at a time and a slot freed in bulk. Paid only when this slab was ever watched. */
    if (s->ver) for (uint32_t _wi = 0; _wi < s->nslots; _wi++) s->ver[_wi]++;
#endif
    s->nLive = 0;
    s->nMark = 0;
    s->nfree = 0;   /* EXTC_RC_LAZY_FREE: the block is back to never-issued state */
    if (!s->avail) extc_rc_classPush(r, s);   /* empty again: back on its size-class chain (see extc_rc_alloc) */
    s->swEpoch = r->swId;                     /* done in this round; sweep end leaves every mark bit clear */
    r->swSlab = s->next;
    r->swWord = 0;
    extc_rc_seBulkReset++;
    extc_rc_seBulkSlots += (long long)live;
    return 1;
}
#else
__attribute__((unused)) static int extc_rc_sweepElide(ExtcRcRegion *r) {
    (void)r;
    return 0;   /* skip:elide-counting */
}
#endif
/** @brief Start a stepped sweep round: the cursor points at the first slab and the round number is bumped. */
#if EXTC_RC_TRACE
/** @brief Print one [t2round] line for a completed round and reset the per-round diagnostic counters. */
__attribute__((unused)) static void extc_rc_trRoundEnd(ExtcRcRegion *r) {
    long long _a1 = (long long)(r->allocBytes - extc_rc_trAlloc0), _mk = extc_rc_trMarkEnd > 0 ? extc_rc_trMarkEnd : 0;
    fprintf(stderr, "[t2round] n=%lld since=%lld m_alloc=%lld s_alloc=%lld live=%lld thr=%lld scale=%lld work=%llu pops=%lld words=%lld seg=%lld q_calls=%lld q_req=%lld q_used=%lld q_dl=%lld sweep_words=%lld freed=%lld bulk=%lld elide=%lld rel_slabs=%lld fq_drained=%lld\n",
        (long long)r->swId, extc_rc_trSince, _mk, _a1 - _mk, (long long)r->live, (long long)r->thr,
        (long long)(r->scale > 0 ? r->scale : 1), (unsigned long long)(r->markWork - extc_rc_trWork0),
        extc_rc_trPops, extc_rc_trWords, extc_rc_trSeg, extc_rc_trQuotaCalls, extc_rc_trQuotaReq, extc_rc_trQuotaUsed,
        (long long)extc_rc_quotaDeadlineHits - extc_rc_trDl0, extc_rc_trSweepWords, extc_rc_trFreed,
        (long long)extc_rc_seBulkSlots - extc_rc_trBulk0, extc_rc_trElide,
        (long long)extc_rc_slabRel - extc_rc_trRel0, (long long)extc_rc_fqDrained - extc_rc_trFq0);
    fprintf(stderr, "[t2round2] n=%lld allocs=%lld cum_alloc_peak=%lld mark_end_alloc=%lld mgt_peak=%lld mgt_cur=%lld round_adm=%lld adm_diff=%lld q_over=%lld q_gap=%lld q_gap_n=%lld q_pend=%lld q_dl_gap=%lld q_debt_worst=%lld freed_total=%lld freed_slot=%lld freed_word=%lld freed_bulk=%lld cap_bytes=%lld cap_delta=%lld\n",
        (long long)r->swId, extc_rc_trAllocs, extc_rc_trCumAllocPeak, _mk, extc_rc_trMgtPeak, extc_rc_trMgtCur,
        extc_rc_trRoundBytes, _a1 - extc_rc_trRoundBytes, extc_rc_trQuotaOver, extc_rc_trQuotaGap,
        extc_rc_trQuotaGapN, extc_rc_trQuotaPend, extc_rc_trQuotaDlGap, extc_rc_trQuotaDebtWorst,
        (long long)r->freedSlots - extc_rc_trFreedSlots0, extc_rc_trFreedSlot, extc_rc_trFreedWord,
        (long long)extc_rc_seBulkSlots - extc_rc_trBulk0, (long long)r->capBytes, (long long)(r->capBytes - extc_rc_trCap0));
    extc_rc_trGroupDump((long long)r->swId, 0);
    extc_rc_trQuotaCalls = extc_rc_trQuotaReq = extc_rc_trQuotaUsed = 0;
    extc_rc_trPops = extc_rc_trWords = extc_rc_trSeg = 0;
    extc_rc_trSweepWords = extc_rc_trFreed = extc_rc_trElide = 0;
    extc_rc_trFreedSlot = extc_rc_trFreedWord = 0;
    extc_rc_trFreedSlots0 = r->freedSlots;
    extc_rc_trCap0 = r->capBytes;
    extc_rc_trRoundBytes = 0;
    extc_rc_trQuotaOver = extc_rc_trQuotaGap = extc_rc_trQuotaGapN = 0;
    extc_rc_trQuotaPend = extc_rc_trQuotaDlGap = 0;
    extc_rc_trQuotaDebtRun = extc_rc_trQuotaDebtWorst = 0;
    extc_rc_trOpen = (ExtcRcRegion *)0;
    extc_rc_trAllocs = 0;
}
#endif
__attribute__((unused)) static void extc_rc_sweepBegin(ExtcRcRegion *r) {
    extc_rc_shadeNextGen();   /* the sweep clears mark bits slab by slab: the shading cache is void */
    r->sweeping = 1;
    r->swId++;
    r->swSlab = r->slabs;
    r->swWord = 0;
    r->swFreed = 0;
    r->swFirst = 1;
if (extc_rc_pauseOn > 0) {   /* Per-round counters distinguish repeated quota expiry from an isolated hit. */
    fprintf(stderr, "[quota] round=%lld round_hits=%lld round_checks=%lld\n", (long long)r->swId, extc_rc_quotaHitsRound, extc_rc_quotaChecksRound);
    extc_rc_quotaHitsRound = 0;
    extc_rc_quotaChecksRound = 0;
}
}
#ifdef EXTC_RC_SEGMENT_UNLINK
/* Both the closing queue and sweep use the mark cursor quantum. */
static inline size_t extc_rc_unlinkBudget(void) { return EXTC_RC_SCAN_CHUNK; }
#endif
/** @brief Sweep **one word** at the cursor; returns 1 when the whole region has been swept. */
__attribute__((unused)) static int extc_rc_sweepWord(ExtcRcRegion *r) {
    ExtcRcSlab *s = r->swSlab;
    uint32_t w = r->swWord;
    uint64_t dead = s->occ[w] & ~s->mark[w];
    if (dead) {   /* word-wise bulk release (see extc_rc_freeSlotWord): per slot only the head insertion, the rest once per word */
        r->swFreed += (int64_t)extc_rc_freeSlotWord(s, (size_t)w, dead);
    }
    s->nMark -= (uint32_t)__builtin_popcountll(s->mark[w]);   /* roll-up: the word is about to be cleared */
    s->mark[w] = 0;
    if (++r->swWord >= s->nwords) { s->swEpoch = r->swId; r->swSlab = s->next; r->swWord = 0; extc_rc_seSwept++; }
    return r->swSlab == NULL;
}
/* Per-step pause (printed when `EXTC_RC_PAUSE=1`), to gauge the effect of the step granularity;
 * the counters and threshold buckets are declared before `markStep` (they are recorded there too). */
/** @brief Stepped sweep: sweep at most budget words; on reaching the end settle the accounts and return 1, otherwise 0. */
__attribute__((unused)) static int extc_rc_sweepStep(ExtcRcRegion *r, uint32_t budget) {
    if (!r->sweeping) return 0;   /* skip:not-sweeping */
    long long _mf0 = extc_rc_pauseOn > 1 ? extc_rc_minflt() : -1;   /* PAUSE=2: fault baseline, read before the clock starts */
    int _usecpu = extc_rc_stepCpu && extc_rc_pauseOn > 0 && extc_rc_cpuClock();   /* EXTC_RC_STEP_CPU: CPU clock only when the probe says it exists */
    long long _c0 = (_usecpu || extc_rc_pauseOn > 1) ? extc_rc_cpuNow() : -1;
    long long _t0 = extc_rc_pauseOn > 0 ? extc_rc_pauseNow() : 0;   /* wall baseline always (CPU channel = min(CPU, wall)); only when the switch is off is the call skipped */
    uint32_t _b0 = budget, _left = budget;
    long long _f0 = (long long)r->swFreed;
    int _trans = 0;   /* slab boundaries crossed by this step (a new slab's bitmap pages are cold) */
#ifdef EXTC_RC_SEGMENT_UNLINK
    size_t edgesLeft = extc_rc_unlinkBudget();
#endif
    while (_left > 0 && r->swSlab) {
#if EXTC_RC_GROUP
#if EXTC_RC_GROUP_MODE >= 3
        /* A private-slab group decides as a block, before the elide test: the container says
         * whether the group is alive this round, without walking a slot. */
        if (r->swWord == 0 && extc_rc_groupSlabStart(r)) {
            _left--; _trans++; continue;
        }
#endif
#endif
        if (r->swWord == 0 && extc_rc_sweepElide(r)) {
#if EXTC_RC_TRACE
            extc_rc_trElide++;
#endif
            _left--; _trans++; continue;
        }   /* entire slab garbage: one decision instead of a free per slot */
#ifdef EXTC_RC_SEGMENT_UNLINK
        if (r->foreign) {
            ExtcRcSlab *s = r->swSlab;
            uint64_t dead = s->occ[r->swWord] & ~s->mark[r->swWord];
            if (!extc_rc_unlinkWide(r, s, dead, &edgesLeft)) break;
        }
#endif
        _left--;
        if (extc_rc_sweepWord(r)) break;
        if (r->swWord == 0) _trans++;
    }
    if (extc_rc_pauseOn > 0) {   /* sweep components: how many words this step swept, how many slots it released */
#if EXTC_RC_TRACE
    extc_rc_trSweepWords += (long long)(_b0 - _left);
    extc_rc_trFreed += (long long)r->swFreed - _f0;
#endif
        long long _wraw, _craw;
        long long _d = extc_rc_stepSpan(_c0, _t0, _usecpu, &_wraw, &_craw);
        long long _faults = extc_rc_faultDelta(_mf0);
        long long _sw = (long long)_b0 - (long long)_left, _fr = (long long)r->swFreed - _f0;
        extc_rc_stepNote(_d);
        {
            int _first = r->swFirst;   /* only the first step of a round touches new slab pages */
            r->swFirst = 0;
            extc_rc_topNote(1, extc_rc_why, _d, _fr, _sw, 0, -1, _first, _trans,
                            _faults,
                            (long long)r->thr, (long long)extc_rc_mmaxEff(r), (long long)(r->scale > 0 ? r->scale : 1), extc_rc_pressure(r),
                        _craw);
        }
        if (extc_rc_slowUs > 0 && _d > extc_rc_slowUs) {
            if (extc_rc_slowRingOn) {
                if (extc_rc_slowRingN < EXTC_RC_SLOW_RING) extc_rc_slowRing[extc_rc_slowRingN++] = _d;
                else extc_rc_slowRingOver++;
            } else
            fprintf(stderr, "[slow] kind=sweep why=%s dur_us=%.1f sw_words=%lld freed=%lld budget=%lld\n",
                    extc_rc_why, _d / 1000.0, _sw, _fr, (long long)_b0);
        }
        if (_d > extc_rc_worstNs) {
            extc_rc_worstNs = _d; extc_rc_worstKind = "sweep"; extc_rc_worstWhy = extc_rc_why;
            extc_rc_worstBudget = (long long)_b0; extc_rc_worstPops = -1; extc_rc_worstMarked = -1;
            extc_rc_worstWords = -1; extc_rc_worstPushes = -1;
            extc_rc_worstSwWords = _sw; extc_rc_worstSwFreed = _fr;
            extc_rc_worstSeg = -1;   /* sweep steps have no resumed mark segment */
        }
        if (_b0 > EXTC_RC_MARK_BATCH_MAX) {   /* whole-round drain (the sweep tail of settle/finish) is listed separately */
            extc_rc_wUbSwN++;
            if (_sw > extc_rc_wUbSwWordsMax) extc_rc_wUbSwWordsMax = _sw;
            if (_fr > extc_rc_wUbSwFreedMax) extc_rc_wUbSwFreedMax = _fr;
            if (getenv("EXTC_RC_TRACE_UB"))
                fprintf(stderr, "[ubtrace] step_n=%lld kind=sweep why=%s words=%lld freed=%lld budget=%u\n",
                        extc_rc_stepN, extc_rc_why, _sw, _fr, _b0);
        }
    }
    if (r->swSlab) return 0;   /* skip:sweep-continue */
    /* [rt:roundcap] D_round ledger: bytes admitted between begin (markStartAlloc) and this close. The
     * allocating call has not accounted its own slot yet, so this is exactly "admitted while in flight". */
    r->roundAdmEnd = r->allocBytes - r->markStartAlloc;
    r->roundCapOn = 0;
    r->roundAdmLimit = INT64_MAX;
    r->sweeping = 0;
    if (r->swFreed == 0) {
        r->scale = (r->scale > 0 ? r->scale : 1) * EXTC_RC_SCALE_MUL;
        if (r->scale > EXTC_RC_SCALE_MAX) r->scale = EXTC_RC_SCALE_MAX;
    } else {
        r->scale = 0;
    }
    /* live was fixed when marking completed; sweep completion only closes the round */
    extc_rc_thrUpd(r);
    r->sweeps++;
#if EXTC_RC_TRACE
    extc_rc_trRoundEnd(r);
#endif
#if EXTC_RC_GROUP
#if EXTC_RC_TRACE
    extc_rc_groupRoundDump(r);
#endif
#endif
    /* the round is closed and the sweep cursor is done: the capacity pass runs here, so the mutator path hands capacity back too */
    extc_rc_returnStep(r);   /* bounded: RETURN_VISIT_MAX blocks visited, RETURN_SLAB_MAX unlinked, RETURN_BYTES of pages; inside the closing step, so the pause distribution sees the cost */
    extc_rc_fqDrainAuto();   /* free one bounded batch of the queue inside the step: dead RSS must not wait for an explicit settle */
    return 1;
}
/** @brief Push the round of stepped sweep in flight to the end: used by account queries and settling points (not on the hot path).
 *  A region under obligation 7 is voided on the spot (abandoned) and not one byte is swept further. */
__attribute__((unused)) static void extc_rc_settle(ExtcRcRegion *r) {
    if (!r) return;   /* skip:no-region */
    extc_rc_why = "settle";
    while (r->marking) extc_rc_service(r, EXTC_RC_DRAIN);
    if (!r->sweeping || extc_rc_cancelIncomplete(r)) return;   /* skip:not-sweeping skip:nosweep-abandon */
    while (r->sweeping) extc_rc_service(r, EXTC_RC_DRAIN);
    extc_rc_fqDrainAuto();   /* preserve the extra settle-point drain */
}
/** @brief Sweep everything in one pass (budget is infinite): a reference entry equivalent to the stepped sweep. */
__attribute__((unused)) static size_t extc_rc_sweep(ExtcRcRegion *r) {
    if (extc_rc_cancelIncomplete(r)) return 0;   /* skip:nosweep-abandon */
    if (!r->marking && !r->sweeping) extc_rc_sweepBegin(r);
    extc_rc_settle(r);
    return r->swFreed;
}
