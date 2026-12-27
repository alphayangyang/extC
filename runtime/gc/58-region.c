/* Region: the type descriptor goes to the runtime with the slot, so here only a number is claimed. */
static void extc_rc_thrUpd(ExtcRcRegion *r);   /* threshold recompute: defined in the shouldSweep section */
__attribute__((unused)) static ExtcRcRegion *extc_rc_regionNew(int32_t rid) {
    EXTC_RC_TICK(6);   /* per-component timing (`EXTC_RC_TIME=1`) */
    ExtcRcRegion *r = (ExtcRcRegion *)calloc(1, sizeof(ExtcRcRegion));
    if (!r) extc_rc_oops("region allocation failed");
    r->rid = rid;
    /* The region class: read once here, from the table the emitter wrote before the runtime
     * body. ARENA_HOME (-1) is the home arena: it shares its verdict with levels 0 and 1 and sits in
     * the table last entry. A rid outside the table (sharded regions combine the level with the shard
     * index at run time) and every unit the emitter could not classify get
     * EXTC_RC_REGCLS_CYCLIC, i.e. the general scan. */
    r->cls = EXTC_RC_REGCLS_CYCLIC;
#if EXTC_RC_REGCLS
    if (rid >= 0 && rid < EXTC_RC_REGCLS_N) r->cls = extc_rc_regCls[rid];
    else if (rid < 0) r->cls = extc_rc_regCls[EXTC_RC_REGCLS_HOME];
#endif
    r->floor = EXTC_RC_FLOOR;
    r->roundAdmLimit = INT64_MAX;   /* [rt:roundcap] no round in flight: the detect branch never fires */
    extc_rc_thrUpd(r);
    extc_rc_statsArm();   /* with EXTC_RC_STATS=1 print cross-region registration statistics at process exit */
    return r;
}

__attribute__((unused)) static void extc_rc_regionFloor(ExtcRcRegion *r, int64_t bytes) {
    r->floor = bytes > 0 ? bytes : 1;
    extc_rc_thrUpd(r);
}

/* One O(live set) traversal (region sweep **or** targeted release on overwrite) must be paid for by "new allocations since the last traversal".
 * Without this, targeted release means "one reference assignment costs one full live-set mark", so N assignments = O(N^2).
 * Sweeping already satisfies it (the trigger line `thr = max(2*live, floor)*scale >= need`), the only breach is release.
 * `live` is the live bytes after the previous sweep; when a region has never been swept live = 0, and the lower bound `floor` takes over.
 * Failure direction: with too little credit, collect **less** (garbage lingers, memory grows), never a dangling pointer. */
__attribute__((unused)) static int extc_rc_budgetOk(const ExtcRcRegion *r) {
    int64_t need = r->live > r->floor ? r->live : r->floor;
    return r->allocBytes - r->visitedBytes >= need;
}

/** @brief Cancel a dying region's round or abandon marking after permanent noSweep.
 * In the latter case the allocation path drops pending scans and the stack.
 * No future sweep may consume the partial marks.
 *
 * Why cancellation is allowed: `regionFree` frees all of this region's slabs right afterwards, so
 * every object in the region **has ceased to exist** and "finished marking / finished sweeping" changes no observable fact:
 *   - `mstk` is a **work list**, not a root: its entries (including objects of other regions) hold no ownership,
 *     they can vanish with `free(r->mstk)`; other regions' mark stacks are unaffected.
 *   - mark bits and the sweep cursor live in this region's slabs and are freed with them.
 *   - cross-region registrations (`rsbit`/`rscnt`) are undone via `occ` + `unlinkChildren`, which **do not read mark bits**, so
 *     cancelling marking does not affect the bulk undo below.
 *   - the accounts (`sweeps`/`freedSlots`/`live`) have only this region as reader, and `r` is freed right after.
 * The one thing that must be preserved is the **global barrier participant count** `extc_rc_wb` (R3): it is +1 in `extc_rc_begin` and
 * -1 by `extc_rc_finish` when leaving marking. Cancelling must -1 too, otherwise the barrier (`shade`'s first branch)
 * stays open forever, so every later assignment pays one more `ownSlab` lookup. The direction is **performance**, not safety, but it is a real
 * invariant, so this function's **paired self-check** guards it: `r->marking` true means this region contributed a +1,
 * so the **old value** of the atomic decrement must be >= 1: the old value is the count seen before decrementing, 0 means no +1 was contributed or the update was lost (underflow).
 * Note the criterion **cannot** be "wb == 0 on exit": a program need not `regionDrop` (digraph has no drop point,
 * regions go back to the OS when the process ends), and then wb > 0 is legal -- the invariant is **pairing**, not zero. */
__attribute__((unused)) static size_t extc_rc_abort(ExtcRcRegion *r) {
    if (r->marking) {
        int _wb0;
        r->marking = 0;
        r->markDone = 0;
        _wb0 = extc_rc_wbAdd(-1);
        if (_wb0 < 1) extc_rc_oops("R4: barrier participant underflow on region drop");
    }
    r->sweeping = 0;
    r->swSlab = NULL;
#ifdef EXTC_MIR_FRAME_SEEDS
    r->rootFrame = NULL;
    r->rootIndex = 0;
#endif
#ifdef EXTC_MIR_WIDE_SEEDS
    r->wideCount = r->wideOffset = 0;
#ifdef EXTC_MIR_RETAIN_ROOTS
    gc_keeper_drop(r->wideKeeper);
    r->wideKeeper = NULL;
#endif
#ifdef EXTC_MIR_FRAME_TAILS
    while (r->tails) gc_tail_drop(&r->tails);
#endif
#endif
#ifdef EXTC_MIR_FRAME_SEEDS
    r->rootOffset = 0;
#endif
#ifdef EXTC_MIR_PIN_SEEDS
    r->pinNext = r->pinEnd = 0;
#endif
    r->seedSlab = NULL;
    r->seedBits = 0;
    r->msp = r->wbDebt = 0;
    r->roundCapOn = 0;   /* [rt:roundcap] a cancelled round has no admission cap */
    r->roundAdmLimit = INT64_MAX;
    return extc_rc_discardScans(r);
}
/* Track synchronous drop cost separately from collection. Free counts omit the cost of returning resident
 * pages. */
static long long extc_rc_rfN, extc_rc_rfFreesMax, extc_rc_rfSlabsMax;
__attribute__((unused)) static void extc_rc_regionFree(ExtcRcRegion *r) {
    long long _frees = 0, _slabs = 0;   /* exact free() calls of this drop, see the bound above */
    if (!r) return;   /* skip:no-region */
    extc_rc_pauseArm();
    long long _c0 = extc_rc_pauseOn > 0 ? extc_rc_chanClock() : 0;   /* regionFree channel: one bounded bulk free, no live-graph scan */
    extc_rc_shadeNextGen();   /* slab payload goes back to malloc: the address may be reused by another object, so black records are void */
    /* a **run-time guard** on the participating-region number (cold path; one predictable branch while `part` is true).
     * `part == 0` yet there are still occupied slots means some path that "hands out an rc slot" did not record participation, and the single-region
     * fast path would be wrongly disabled while cross-region in-edges exist; the failure direction is **unsafe**. Slots can only come from
     * `extc_rc_alloc`, so this guard has the same source as static rule R2 (see check_note_part.py). */
#if !EXTC_RC_FREE_DEFER   /* sync build only: deferred mode runs the same check per slab in cqDrainCore, inside the budget */
    if (!r->part) {
        ExtcRcSlab *q = r->slabs;
        while (q) {
            for (size_t _w = 0; _w < q->nwords; _w++)
                if (q->occ[_w]) extc_rc_oops("R3: occupied slot in a region with part == 0");
            q = q->next;
        }
    }
#endif   /* !EXTC_RC_FREE_DEFER */
    _frees += (long long)extc_rc_abort(r);   /* region is dying: cancel the round in flight, do not drain (see extc_rc_abort) */
    extc_rc_pinDropRegion(r);   /* region is dying: objects of it in the pin table are not needed */
#if EXTC_RC_FREE_DEFER
    /* O(1) drop (closing queue): mark the region dead and queue it. dead is what keeps the semantics identical while the work is
     * deferred -- owns() answers 0 at once, so a slot of this region cannot be registered, marked or counted again, and the payload
     * stays owned by this thread's queue until the drain reaches it (nothing reads it after the free).
     * The per-drop free() bound is now: this call issues *no* slab free at all; the drain issues at most one budget per step. */
#ifdef EXTC_RC_SEGMENT_UNLINK
    /* Sweep is cancelled. Start at the head of the close queue; any
     * previously withdrawn wide edges have already been cleared. */
    r->swWord = 0;
    r->unlinkOff = 0;
#endif
    r->dead = 1;
    r->cqNext = 0;
    if (extc_rc_cqTail) extc_rc_cqTail->cqNext = r; else extc_rc_cqHead = r;
    extc_rc_cqTail = r;
    extc_rc_cqN++;
    if (extc_rc_pauseOn > 0) { long long _syncus = extc_rc_chanClock() - _c0; if (_syncus > extc_rc_rfSyncMax) extc_rc_rfSyncMax = _syncus; }
    /* Keep the backlog bounded: past EXTC_RC_CQ_MAX_REGIONS pending drops, take one bounded step here (not the old unbounded loop). */
    if (extc_rc_cqN > EXTC_RC_CQ_MAX_REGIONS)
        extc_rc_cqDrainCore(EXTC_RC_FREE_BUDGET_SLABS, EXTC_RC_FREE_DEADLINE_US);
#else
    ExtcRcSlab *s = r->slabs;
    while (s) {
        ExtcRcSlab *n = s->next;
        _slabs++;
#if !EXTC_RC_FREE_DEFER
        _frees += 9 + (s->big ? 1 : 0);   /* the 9 metadata frees below, +1 for a huge block's payload */
#endif
        /* Bulk undo of the cross-region edges held by objects still alive in the region: the bits do not stick, so the next sweep
         * of another region will not keep these targets as seeds. Slots already dead in the count (occ=0) are skipped.
         *
         * `extc_rc_rsIncN == 0` means **no cross-region registration ever happened** in this process, so there are no edges to undo and
         * the whole walk is busywork (on a pure read-traversal shape this is a fixed per-object cost). */
        if (extc_rc_rsIncN) for (uint32_t w = 0; w < s->nwords; w++) {
            uint64_t bits = s->occ[w];
            while (bits) {
                uint32_t b = (uint32_t)__builtin_ctzll(bits);
                bits &= bits - 1;
                extc_rc_unlinkChildren(s, (size_t)w * 64 + b);
            }
        }
        extc_rc_ownDel(s);   /* take it out of the registry first: this memory is about to stop being a slab */
#if !EXTC_RC_FREE_DEFER
        free(s->occ); free(s->mark); free(s->rsbit); free(s->hold); free(s->rscnt); free(s->wmark);
        free(s->tid); free(s->ttab); free(s->thash);
        if (s->big) extc_rc_bigPayloadRelease(s->data, s->ss);   /* a huge block's payload is a separate allocation, returned along with the region drop */
        extc_rc_slabStorageFree(s);
#endif
        s = n;
    }
#endif   /* EXTC_RC_FREE_DEFER: the per-slab work is on the closing queue */
#if !EXTC_RC_FREE_DEFER
    for (uint32_t b = 0; b < EXTC_RC_CLS_BUCKETS; b++) {
        while (r->clsBkt[b]) {
            ExtcRcClass *c = r->clsBkt[b];
            r->clsBkt[b] = c->next;
            free(c);
            _frees++;
        }
    }
    free(r->mstk);
#if !EXTC_RC_NOCOUNT
    free(r->cstk);
    _frees++;
#endif
    free(r);
    _frees += 2;   /* mstk + region */
#endif   /* !EXTC_RC_FREE_DEFER */
    extc_rc_rfSyncFrees = _frees;   /* synchronous free() calls of this drop: a queued slab is not in it */
    extc_rc_rfSyncSlabs = _slabs;
    if (extc_rc_pauseOn > 0) {
        extc_rc_rfN++;
        if (_frees > extc_rc_rfFreesMax) extc_rc_rfFreesMax = _frees;
        if (_slabs > extc_rc_rfSlabsMax) extc_rc_rfSlabsMax = _slabs;
        extc_rc_chanNote(0, extc_rc_chanClock() - _c0, _frees);
    }
}
