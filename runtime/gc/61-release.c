/* ---- Targeted release at overwrite: "overwriting this slot" itself proves the old value's tree dead [rt:release] ----------------
 *
 * The caller (`extc_rc_storeRefOwnedRelease`) has already checked: the old value is in a region **owned by this frame** and
 * that region is sweepable (no `noSweep` / no debt). What happens here is a **narrowed sweep**:
 *
 *   1. first mark from the **other roots** (the root table with the overwritten cell removed) + this region's cross-region seeds -- the same
 *      seed set as `extc_rc_collect`, so "live" is decided identically, word for word;
 *   2. then walk from the old value along the **type descriptors**, releasing only slots that are reachable and unmarked. Stop at a marked
 *      object: another root/seed points to it, so it is live, and everything below it was already marked in step 1.
 *
 * Safety argument (the whole basis of this mechanism): the released set is a **subset** of what `collect` would release at the **same point with the same seed set** --
 * so even if the static criterion "no other live holder right now" is wrong, an object pointed to by another live root/seed
 * is not freed (the lightweight form of a trial deletion). The criterion only decides "is this pass worth it".
 *
 * Direction: releasing less (a wrong criterion means something that should be freed is not) is conservative; releasing more can only come from **incomplete roots/seeds**,
 * and that is exactly the precondition of `collect`, guarded by the caller with `noSweep`/`owe`/frame ownership.
 *
 * Mark bits must be cleared before returning: `extc_rc_sweep` is the only place that clears them, so neither sweeping nor clearing here would leave
 * marks for the next `collect` (those slots would be taken as live, so objects are not reclaimed). */
__attribute__((unused)) static size_t extc_rc_releaseOld(ExtcRcRegion *r, void *old,
                                                         void *const *roots, size_t nroots) {
    if (!r || !old) return 0;   /* skip:no-pointer */
    if (r->noSweep || r->marking || r->sweeping) return 0;   /* shared mark storage is busy */   /* skip:nosweep skip:rt-mark-busy */
    extc_rc_why = "release";
    extc_rc_pauseArm();
    long long _c0 = extc_rc_pauseOn > 0 ? extc_rc_chanClock() : 0;   /* release channel: one overwrite's bounded release */
    /* Phase 1 marks the live set from the other roots; phase 2 descends from the old value. Both draw on one budget so a single overwrite has a
     * bounded pause. "Unmarked" only proves death while phase 1 has drained, so an unfinished phase 1 abandons the whole release (nothing is
     * freed and the mark span is cleared below) and the tree waits for the incremental sweep; an unfinished phase 2 stops early and the
     * unvisited children keep their counts for the sweep. Both outcomes reclaim less, never unsafe. */
    extc_rc_markBegin(r, roots, nroots);
    uint32_t budget = EXTC_RC_RELEASE_BUDGET;
    while (extc_rc_pending(r)) {
        size_t step = budget < (uint32_t)EXTC_RC_MARK_BATCH_MAX ? (size_t)budget : (size_t)EXTC_RC_MARK_BATCH_MAX;
        if (step == 0) break;   /* abandon: the seed set is incomplete, so "unmarked" does not prove death */
        uint32_t charge = (uint32_t)step;
        if (r->scanObj) charge += (uint32_t)(EXTC_RC_SCAN_CHUNK / 8);   /* this step resumes one large-object segment */
        extc_rc_markStep(r, step);
        budget = charge >= budget ? 0 : budget - charge;   /* `step` is an upper bound on this step's pops */
    }
    size_t freed = 0;
    if (extc_rc_pending(r)) {
        r->msp = 0; extc_rc_discardScans(r);   /* abandon the entire traversal */
        r->thr = 0;   /* the abandoned tree must not wait for a pressure line that grows with it: the next allocation point starts a round */
        r->roundVisitedBytes = 0;   /* the abandoned release is pressure evidence: the round credit must not delay the sweep that finishes the job */
    } else {
        r->scanObj = (void *)0;   /* phase 1 drained; the cursor does not carry across this release */
        r->msp = 0;
        extc_rc_markPush(r, old);
        while (r->msp) {
            if (budget == 0) break;   /* descent budget spent: the rest keeps its counts for the sweep */
            budget--;
            void *o = r->mstk[--r->msp];
            ExtcRcSlab *s = extc_rc_ownSlab(o);
            if (!s || s->region != r) continue;   /* outside the region / not rc: treat as live and stop */
            size_t i = extc_rc_slotOf(s, o);
            uint64_t bit = extc_rc_bit(i);
            if (!(s->occ[extc_rc_word(i)] & bit)) continue;   /* a free slot is not an object */
            if (s->mark[extc_rc_word(i)] & bit) continue;   /* reachable from another root/seed, so live: stop */
            const ExtcRcType *t = extc_rc_typeOf(s, i);
            /* Push the children before releasing this cell: descriptor and fields are still intact (`freeSlot` overwrites the payload head). */
            if (t == EXTC_RC_CONSERVATIVE) {
                size_t words = s->ss / sizeof(void *);
                for (size_t w = 0; w < words && budget > 0; w++) {
                    budget--;
                    void *c = ((void **)o)[w];
                    if (c) extc_rc_markPush(r, c);
                }
            } else if (t) {   /* no reference fields, so there are no children to walk */
                if (t->stride) {   /* repeated map: push the reference field of every element, charged per field */
                    size_t en = extc_rc_descElems(t, s->ss);
                    for (size_t e = 0; e < en && budget > 0; e++)
                        for (uint32_t k = 0; k < t->nptr && budget > 0; k++) {
                            budget--;
                            void *c = *(void **)((char *)o + extc_rc_descOffset(t, e, k));
                            if (c) extc_rc_markPush(r, c);
                        }
                } else {
                    for (uint32_t k = 0; k < t->nptr && budget > 0; k++) {
                        budget--;
                        void *c = *(void **)((char *)o + t->off[k]);
                        if (c) extc_rc_markPush(r, c);
                    }
                }
            }
            extc_rc_freeSlot(s, i);
            freed++;
        }
        if (r->msp) {   /* budget cut the descent: the rest waits for the sweep, so ask for one at the next allocation point */
            r->msp = 0;
            r->thr = 0;
            r->roundVisitedBytes = 0;   /* pressure evidence: do not let the round credit delay the sweep */
        }
    }
    extc_rc_shadeNextGen();   /* the narrowed sweep clears the whole mark span below: black records are void */
    for (ExtcRcSlab *s = r->slabs; s; s = s->next)
        { memset(s->mark, 0, (size_t)s->nwords * sizeof(uint64_t)); s->nMark = 0;
          if (s->wmark) memset(s->wmark, 0, (size_t)s->nslots * (size_t)s->wmW * sizeof(uint64_t)); }   /* [rt:wmark] every slot is recycled */
    extc_rc_relN++;
    extc_rc_relSlots += (int64_t)freed;
    if (extc_rc_pauseOn > 0) extc_rc_chanNote(1, extc_rc_chanClock() - _c0, (long long)freed);
    return freed;
}

/* Reference-slot overwrite with one **targeted release**: when the old value's whole tree is proven dead at the overwrite point, there is no need to wait for the region sweep.
 *
 * The `home` given by the caller (codegen) is **the region the new object being stored into this slot lives in**, and it is guaranteed to be the one this frame
 * owns (`rcFrameOwnsArena`). If the old value is not in `home` the whole section is skipped -- then there is no static basis for "this frame's root table is complete for that
 * "region", so better not to release (conservative direction).
 *
 * Three static guards are required before the call, and one dynamic guard is checked inside it:
 *   - `noSweep`: this region has in-edges whose host cannot be traced, so seeds are incomplete and the region may not be swept at all;
 *   - `owe`: an inner frame has allocated into this region, so its root table may not be complete at this moment (same reason as `checkOwed`);
 *   - `sold->region != home`: the old value is not in the statically given region (for instance it was just moved by another path).
 *   - `home->sweeping`: a sweep is in flight and owns this round mark bitmap; `releaseOld` ends by clearing every mark bit, which would erase the black bits protecting objects allocated during the sweep, so this call returns and the sweep collects the old tree itself.
 *
 * After releasing, the ordinary `storeRefOwned` runs: the old value slot it reads is already free, and `rsDecSlab`/`holdUpdSlab`
 * both return at the occupied-bit line, so nothing is settled twice, and writing the new value plus its increment happens as usual. */
__attribute__((unused)) static void extc_rc_releaseDead(ExtcRcRegion *home, void *old,
                                                        void *const *roots, size_t nroots) {
    if (!home || !old) return;   /* skip:no-pointer */
    if (home->noSweep || home->owe) return;   /* skip:nosweep */
    if (home->marking || home->sweeping) return;   /* skip:release-sweeping */
    ExtcRcSlab *s = extc_rc_ownSlab(old);
    /* the old value is not in the statically given region (for instance it was just moved by another path), so do not release (conservative). */
    if (s && s->region == home) {
        if (!extc_rc_budgetOk(home)) return;   /* skip:release-budget */
        extc_rc_releaseOld(home, old, roots, nroots);
        home->visitedBytes = home->allocBytes;   /* account for the traversal */
    }
}

__attribute__((unused)) static void extc_rc_storeRefOwnedRelease(void **slot, void *v, void *owner,
                                                                 ExtcRcRegion *home,
                                                                 void *const *roots, size_t nroots) {
    extc_rc_shade(v);
    if (slot) extc_rc_releaseDead(home, *slot, roots, nroots);
    extc_rc_storeRefOwned(slot, v, owner);
}

/* Old destination edges [rt:decold] ----
 * Before copyInto moves bytes, read each destination reference leaf and undo its old edge once. A stale
 * cross-region registration would keep the old target alive. The read pass must preserve memmove overlap
 * semantics. After the move, storeStructCopy accounts for the new values.
 *
 * The caller supplies typed reference offsets. An unwritten leaf is zero and fails the ownership check.
 * @param r Region owning the destination bytes.
 * @param old Reference leaf read before the byte move. */
__attribute__((unused)) static void extc_rc_decOldRef(ExtcRcRegion *r, void *old) {
    if (!old) return;   /* the destination slot was never written */   /* skip:decold-null */
    ExtcRcSlab *s = extc_rc_ownSlab(old);
    if (!s) return;   /* not a live slot of this runtime, so it was never counted */   /* skip:decold-notobj */
    if (r && s->region != r) extc_rc_rsDecSlab(s, old);   /* drop the cross-region in-edge */
#if !EXTC_RC_NOCOUNT
    extc_rc_holdUpdSlab(s, old, -1);   /* counting tier: the holder count the old value was given */
#endif
}

/* Sweep: dead slot = occupied & ~marked. Walk 64-bit words in order, chase no pointers, free nothing individually; clear the mark bitmap sequentially over the whole span.
 * Releasing does not go back and fix other objects' counts: a released object is unreachable this round, references to it are released too, and other counts can only be too high
 * so better reclaimed late than freed early. */
