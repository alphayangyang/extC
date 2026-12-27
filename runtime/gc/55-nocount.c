/* ---- `EXTC_RC_NOCOUNT=1`: the counting entries become no-ops [rt:nocount] ----------------------
 *
 * Marking/sweeping **do not depend on counts** -- `extc_rc_mark` starts from root slots and registered cross-region seeds and descends via each slot's type
 * descriptor, `extc_rc_sweep` releases unmarked occupied slots; the only role of counting is "reclaim as soon as the count hits zero".
 * With counting off, garbage-dense shapes are still swept within a fixed number of rounds, peak memory does not grow and semantics are unchanged, while the hot path
 * loses a whole set of ever-increasing reference-count bookkeeping. **`EXTC_RC_NOCOUNT=1` is the default: the counting entries are compiled out entirely** --
 * reclamation relies on region sweeping alone; only `EXTC_RC_NOCOUNT=0` restores "counting + early reclaim". */
#if EXTC_RC_NOCOUNT
__attribute__((unused)) static void extc_rc_holdUpdSlab(ExtcRcSlab *s, void *p, int delta) {
    (void)s; (void)p; (void)delta;
}
__attribute__((unused)) static void extc_rc_holdUpd(void *p, int delta) {
    (void)p; (void)delta;
}
__attribute__((unused)) static void extc_rc_inc(void *p) { (void)p; }
__attribute__((unused)) static void extc_rc_dec(void *p) { (void)p; }
#else
/* Holder count for an already-resolved slab: `extc_rc_holdUpd` without the "find the slab" step.
 * Obligations identical to `holdUpd` point by point (occupied bit, saturation sticks, reclaim on the spot when it hits zero). */
__attribute__((unused)) static void extc_rc_holdUpdSlab(ExtcRcSlab *s, void *p, int delta) {
    size_t i = extc_rc_slotOf(s, p);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return;   /* free slot: not a live object */   /* skip:occ-free */
    if (delta > 0) {
        if (s->hold[i] != EXTC_RC_HOLD_SAT) s->hold[i]++;
        return;
    }
    if (s->hold[i] == 0 || s->hold[i] == EXTC_RC_HOLD_SAT) return;   /* skip:hold-zero */
    s->hold[i]--;
    if (s->hold[i] == 0) extc_rc_freeSlotCascade(s, i);
}

/* Counting recognises **only rc slots allocated by this runtime that are still occupied**. Pointers from the board/pool/stack/C are not such slots and
 * are skipped entirely here -- that is the guard (when the origin of the pointer is unknown, not one byte is touched). */
__attribute__((unused)) static void extc_rc_holdUpd(void *p, int delta) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    if (!s) return;   /* skip:not-own */
    size_t i = extc_rc_slotOf(s, p);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return;   /* free slot: not a live object */   /* skip:occ-free */
    if (delta > 0) {
        if (s->hold[i] != EXTC_RC_HOLD_SAT) s->hold[i]++;   /* obligation 3: stick at the ceiling */
        return;
    }
    if (s->hold[i] == 0 || s->hold[i] == EXTC_RC_HOLD_SAT) return;  /* saturated value is never decremented */   /* skip:hold-zero */
    s->hold[i]--;
    if (s->hold[i] == 0) extc_rc_freeSlotCascade(s, i);     /* reclaim on the spot when it hits zero */
}

/* Counting hooks only pointer assignments: data-field stores do not go through these two. */
__attribute__((unused)) static void extc_rc_inc(void *p) { extc_rc_holdUpd(p, +1); }
__attribute__((unused)) static void extc_rc_dec(void *p) { extc_rc_holdUpd(p, -1); }
#endif

/* New slot: write and increment the target. **Never reads the old value** (obligation 1). */
static void extc_rc_markPush(ExtcRcRegion *r, void *o);
/* Barrier-only push: low bit of the pointer set means "must be scanned even if already marked black". Slot pointers are 8-byte aligned
 * (`extc_rc_slotSize` rounds to 8, `data` is 64-aligned), so the low bit is free and no new state is needed. */
__attribute__((unused)) static void extc_rc_markPushForce(ExtcRcRegion *r, void *o);
/* Barrier body (cold half): shade the "new value" (Dijkstra incremental update). Only white objects of the region that is **currently marking**
 * need shading; the allocation side has "allocate means mark black", so no new white objects appear inside a marking window.
 *
 * It is called only when a mark **is really in flight** (the decision is in the inline wrapper extc_rc_shade) -- assignments overwhelmingly happen
 * outside marking, and that side should not even build a stack frame. */
