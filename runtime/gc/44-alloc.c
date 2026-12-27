#if EXTC_RC_ALLOC_INLINE
#define EXTC_RC_ALLOC_DECL __attribute__((always_inline)) inline
#else
#define EXTC_RC_ALLOC_DECL __attribute__((noinline))
#endif
/* Zero a fresh slot with fixed-length stores instead of a library call.
 * memset(p, 0, ss) stays a call even at a constant stride: the fortified glibc headers (a default in the distro build)
 * map it to __memset_chk, whose destination-size check cannot be folded away, so a 32-byte object still pays call +
 * check + library tail instead of the two stores it needs. A switch on the stride -- always a multiple of 8, and <= 128
 * for the sizes that carry the allocation traffic -- is a jump table plus at most sixteen 8-byte stores; larger strides
 * keep the library call. The language promise (a fresh allocation reads as zero) is unchanged.
 * Criterion: the allocation fast path keeps a single zeroing site, and the wall time of a pure-churn shape drops without
 * touching the bytes handed out (the slot data is 64-byte aligned, so the 8-byte stores are aligned). */
__attribute__((unused)) static inline void extc_rc_zeroSmall(void *p, size_t n) {
    uint64_t *q = (uint64_t *)p;
    switch (n >> 3) {
    case 16: q[15] = 0; /* fallthrough */
    case 15: q[14] = 0; /* fallthrough */
    case 14: q[13] = 0; /* fallthrough */
    case 13: q[12] = 0; /* fallthrough */
    case 12: q[11] = 0; /* fallthrough */
    case 11: q[10] = 0; /* fallthrough */
    case 10: q[9] = 0; /* fallthrough */
    case 9: q[8] = 0; /* fallthrough */
    case 8: q[7] = 0; /* fallthrough */
    case 7: q[6] = 0; /* fallthrough */
    case 6: q[5] = 0; /* fallthrough */
    case 5: q[4] = 0; /* fallthrough */
    case 4: q[3] = 0; /* fallthrough */
    case 3: q[2] = 0; /* fallthrough */
    case 2: q[1] = 0; /* fallthrough */
    case 1: q[0] = 0; break;
    default: memset(p, 0, n); break;
    }
}

__attribute__((unused)) static EXTC_RC_ALLOC_DECL void *extc_rc_alloc(ExtcRcRegion *r, size_t n, const ExtcRcType *td) {
    EXTC_RC_TICK(0);   /* per-component timing (`EXTC_RC_TIME=1`) */
#if EXTC_RC_PALLOC
    extc_rc_paReq();   /* an allocation entry closes the previous request window and opens this one: P_alloc sums its sub-steps */
#endif
    extc_rc_notePart(r);
    /* Once pin registration fails, even a forced close must not sweep. */
    if (r->noSweep) extc_rc_cancelIncomplete(r);
    size_t ss = extc_rc_slotSize(n);   /* the slot stride this request is admitted as: 8-byte rounded, 16-byte floor */
#if EXTC_RC_TRACE
    extc_rc_trAllocs++;
    if ((long long)r->allocBytes > extc_rc_trCumAllocPeak) extc_rc_trCumAllocPeak = (long long)r->allocBytes;
#endif
    /* Abandon an in-flight sweep if its root set becomes incomplete (obligation 7). */
    if (r->sweeping) {
        extc_rc_why = "alloc";   /* slow-step attribution: only this branch advances the sweep on an allocation's behalf; mark advance writes
                                    * "advance" itself and finish/collect write their own, so there is no unconditional store at entry
                                    * (one store saved per allocation; the `why` in `[step]`/`[worst]` logs is unchanged word for word). */
        uint32_t _b = extc_rc_sweepBudget(r);
        ExtcRcSlab *_cs = r->swSlab;
        uint32_t _q = _cs ? (uint32_t)(((uint32_t)_cs->nslots + 63u) >> 6) : 1u;   /* words to finish the slab at the cursor */
        if (_q < 1u) _q = 1u;
        if (_q > EXTC_RC_SWEEP_FINISH_MAX) _q = EXTC_RC_SWEEP_FINISH_MAX;   /* the credit does not scale with the block: a 512 KiB block of 16 B slots would otherwise free 32k slots here */
        _b += _q;   /* one allocation funds finishing the slab under the cursor, at most SWEEP_FINISH_MAX words of it */
        extc_rc_sweepSlice(r, _b);
    }
    if (r->marking) {
if (extc_rc_pending(r)) {
    size_t _quota = (size_t)(ss >> EXTC_RC_QUOTA_SHIFT_MARK);   /* fund the admitted stride, not the raw request: admitted bytes are the stride (allocBytes += ss),
                                                                * so n >> shift would fund 0 units for a request under 8 bytes and too few under the 16-byte floor
                                                                * (ExtCBound.funded_mul_le: 8 * funded <= admitted bytes). */
    if (_quota > (size_t)EXTC_RC_QUOTA_MAX_MARK) { _quota = (size_t)EXTC_RC_QUOTA_MAX_MARK; }
#if EXTC_RC_TRACE
    extc_rc_trQuotaCalls++; extc_rc_trQuotaReq += (long long)_quota;
#endif
#if EXTC_RC_TRACE
    int _dlHit = 0;
#endif
    size_t _used = 0;
#if EXTC_RC_QUOTA_DEADLINE_US > 0
    /* For large quotas, check elapsed time after each advance. Small quotas avoid the clock read. */
    long long _dl0 = _quota >= 4096 ? extc_rc_pauseNow() : -1;
#endif
    for (;;) {
        _used += extc_rc_markAdvance(r);
#if EXTC_RC_QUOTA_DEADLINE_US > 0
        if (_dl0 >= 0) {
            extc_rc_quotaChecks++;
            extc_rc_quotaChecksRound++;
            if (extc_rc_pauseNow() - _dl0 >= (long long)EXTC_RC_QUOTA_DEADLINE_US * 1000) {
                extc_rc_quotaDeadlineHits++;
#if EXTC_RC_TRACE
                _dlHit = 1;
#endif
                extc_rc_quotaHitsRound++;
                break;
            }
        }
#endif
        if (_used >= _quota) break;
        if (!(extc_rc_pending(r))) break;
    }
#if EXTC_RC_TRACE
    /* Aggregate the assist: what was asked, what was spent, whether marking work was still pending on return, and whether the
     * return was "quota met" or "deadline hit". The unit is markWork (pops + scanned words + resumed segments); it does not
     * include descriptor field scans inside one pop, the seed/root scan, sweep/return/drain work, or the clock reads. */
    {
        long long _pend = (extc_rc_pending(r)) ? 1 : 0;
        long long _ov = (long long)_used - (long long)_quota;
        long long _gap = (long long)_quota - (long long)_used;
        if (_ov > 0) extc_rc_trQuotaOver += _ov;
        if (_pend) extc_rc_trQuotaPend++;
        if (_pend && _gap > 0) {
            extc_rc_trQuotaGap += _gap;
            extc_rc_trQuotaGapN++;
            extc_rc_trQuotaDebtRun += _gap;
            if (extc_rc_trQuotaDebtRun > extc_rc_trQuotaDebtWorst) extc_rc_trQuotaDebtWorst = extc_rc_trQuotaDebtRun;
            if (_dlHit) extc_rc_trQuotaDlGap++;
        } else {
            extc_rc_trQuotaDebtRun = 0;
        }
    }
    extc_rc_trQuotaUsed += (long long)_used;
#endif
}
        /* Keep the completion check inline on the allocation path. */
        if (!extc_rc_pending(r)) extc_rc_finish(r);
    }
    if (ss > (uint64_t)(INT64_MAX - r->allocBytes)) extc_rc_oops("allocation ledger exhausted");
#if EXTC_RC_ROUND_CAP_ENFORCE
    /* [rt:roundcap] Enforce mode only: a request that would cross the round cap closes the round here, in
     * bounded slices, and is then admitted with no round in flight, so the bytes admitted while a round is
     * in flight are <= roundCap exactly. Needing more than one slice is the blocking branch (counted). The
     * default build compiles this block out; it reports instead (see the detect block after admissions). */
    if (ss > (uint64_t)(r->roundAdmLimit - r->allocBytes))
        extc_rc_roundCapClose(r);
#endif
#if EXTC_RC_GROUP
#if EXTC_RC_GROUP_MODE >= 3
    /* A live container collects its own members, and they must never fall into a class list
     * that an ordinary allocation can reach: the private-slab arm takes them here, before any
     * block is chosen. Returning early means this function's tail bookkeeping below is skipped,
     * so the container allocator repeats it. */
    if (extc_rc_groupOpenIdx >= 0) {
        char *gm = extc_rc_groupAllocMember(r, ss, td);
        if (gm) return gm;
    }
#endif
#endif
    size_t ac = ss / 8;   /* size class = slot stride / 8 (the slot stride is guaranteed to be a multiple of 8) */
    ExtcRcSlab **hot = ac < 32 ? &r->allocHot[ac] : (ExtcRcSlab **)0;
    ExtcRcSlab *s = hot ? *hot : (ExtcRcSlab *)0;
    /* Do not verify s->ss == ss: allocHot is written only by this function (the only write is *hot = s below), and s can only
     * come from classSlot(r, ss) or slabNew(r, ss) -- both bind the same size class, and a block's slot stride never changes in its life
     * so a cached block belongs to the same size class. Saves one comparison per allocation (criterion: check_alloc_hot pins "no repeated size check"). */
#if EXTC_RC_LAZY_FREE
    if (!s || (s->bump >= s->nslots && s->nfree == 0)) {
#else
    if (!s || (s->freelist < 0 && s->bump >= s->nslots)) {
#endif
        /* A block is full when every slot was issued and no hole is pending; otherwise the reuse chain or the bump cursor has one.
         * EXTC_RC_LAZY_FREE counts the holes instead of linking each one, and the test keeps the same shape in both branches. */
        ExtcRcClass *c = extc_rc_classSlot(r, ss);
        s = c ? c->head : (ExtcRcSlab *)0;
#if EXTC_RC_LAZY_FREE
        while (s && s->bump >= s->nslots && s->nfree == 0) {
#else
        while (s && s->freelist < 0 && s->bump >= s->nslots) {
#endif
            c->head = s->availNext; if (c->head) c->head->availPrev = (ExtcRcSlab *)0;
            s->avail = 0;   /* off the chain */
            s = c->head;
        }
    }
    if (!s) {
        s = extc_rc_slabNew(r, ss);
        s->prev = (ExtcRcSlab *)0; if (r->slabs) r->slabs->prev = s; s->next = r->slabs;
        r->slabs = s;
        extc_rc_classPush(r, s);   /* new block onto the size-class chain: later fetch is O(1) */
    }
    if (hot) *hot = s;
    size_t i;
#if EXTC_RC_LAZY_FREE
    if (s->freelist >= 0) {                   /* a slot released earlier (hot path or sweep): pop it */
        i = (size_t)s->freelist;
        s->freelist = (int64_t)s->tid[i] - 1;
        s->nfree--;
    } else if (s->bump < s->nslots) {
        i = (size_t)s->bump++;                /* never issued yet: advance the cursor */
        if (s->rscnt) s->rscnt[i] = 0;
    } else {
        extc_rc_rebuildHoles(s);
        if (s->freelist >= 0) {
            i = (size_t)s->freelist;
            s->freelist = (int64_t)s->tid[i] - 1;
            s->nfree--;
        } else {
            s->nfree = 0;                    /* the bitmap was stale: really full, take a fresh block */
            s = extc_rc_slabNew(r, ss);
            s->prev = (ExtcRcSlab *)0; if (r->slabs) r->slabs->prev = s; s->next = r->slabs;
            r->slabs = s;
            extc_rc_classPush(r, s);
            if (hot) *hot = s;
            i = (size_t)s->bump++;
            if (s->rscnt) s->rscnt[i] = 0;
        }
    }
#else
    if (s->freelist >= 0) {                   /* a slot released earlier (hot path or sweep): pop it */
        i = (size_t)s->freelist;
        s->freelist = (int64_t)s->tid[i] - 1;
    } else {
        i = (size_t)s->bump++;                /* never issued yet: advance the cursor (the block cannot be full here) */
        if (s->rscnt) s->rscnt[i] = 0;
    }
#endif
    char *p = EXTC_RC_SLAB_DATA(s) + i * s->ss;
    extc_rc_zeroSmall(p, ss);                  /* a fresh allocation reads as 0: language promise, and a precondition for marking */
    size_t wi = extc_rc_word(i);   /* compute the word coordinate once: occupancy/mark/sweep all need it */
    uint64_t bi = extc_rc_bit(i);
    s->occ[wi] |= bi;
    s->nLive++;
    if (r->marking) { s->mark[wi] |= bi; s->nMark++; }   /* allocated during marking means marked black */
    /* An allocation during sweep is marked black, **only at positions the cursor has not reached yet**: scanned positions are never looked at again,
     * so marking them would leave a stale bit nobody clears (the next mark round does not clear the bitmap). */
    if (r->sweeping && s->swEpoch != r->swId
        && (s != r->swSlab || wi >= r->swWord))
        { s->mark[wi] |= bi; s->nMark++; }
    s->tid[i] = extc_rc_typeIdx(s, td);   /* a 2-byte number per slot, not an 8-byte pointer */
#if !EXTC_RC_NOCOUNT
    s->hold[i] = 0;
#endif
    r->bytes += (int64_t)ss;
    r->allocBytes += (int64_t)ss;
#if !EXTC_RC_ROUND_CAP_ENFORCE
    /* [rt:roundcap] Detect-only (the default): the paper's D_round <= cap is a claim, so the runtime checks it
     * and reports. The ledger is the bytes this round admitted while in flight: allocBytes - markStartAlloc
     * (markStartAlloc is written at begin and not rebased by finish). Over-cap rounds never change behaviour:
     * no request is deferred and no round is closed early. would_force counts over-cap admissions, admitted_over
     * is the largest excess, rounds counts rounds with at least one such admission; [cap] reports them at exit. */
    if (r->allocBytes > r->roundAdmLimit) extc_rc_capNote(r);   /* one load, one not-taken branch */
#endif
#if EXTC_RC_TRACE
    /* Occupancy ledger: the issued slot stride is this object managed footprint (slab slack and allocator metadata stay out). */
    extc_rc_trMgtCur += (long long)ss;
    if (extc_rc_trMgtCur > extc_rc_trMgtPeak) extc_rc_trMgtPeak = extc_rc_trMgtCur;
    if (r->marking || r->sweeping) extc_rc_trRoundBytes += (long long)ss;   /* independent sum: must equal m_alloc + s_alloc */
#endif
    /* Outside the counter block: the macro is empty without the counters, and the group prototype
     * needs the same address identity on its own mode. */
    EXTC_RC_TR_REGISTER(p);
#if EXTC_RC_GROUP
#if EXTC_RC_GROUP_MODE < 3
    extc_rc_groupAlloc(p);   /* arm 3 and 4 reach this point only for non-member allocations */
#endif
#endif
    return p;
}
