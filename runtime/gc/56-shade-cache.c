/* ---- Shading cache: one record of {pointer -> already black} [rt:shade-cache] ----
 * A hit may bypass ownership and bitmap checks only while the mark remains valid. Advance the generation
 * whenever marks can be cleared. Within a generation the mark must be monotone.
 *
 * The hash rotates a pointer through 2048 cells. Compare the full address on lookup. A collision displaces
 * an entry and costs a slow lookup. Clear all cells before the rotation repeats or an old address could
 * produce a false hit. */
typedef struct ExtcRcShadeCell { uintptr_t v; } ExtcRcShadeCell;
static uint64_t extc_rc_shadeGen = 1;
static ExtcRcShadeCell extc_rc_shadeCache[2048];
static inline size_t extc_rc_shadeHash(void *v) {
    return (size_t)((((uintptr_t)v >> 3) + (uintptr_t)extc_rc_shadeGen) & 2047u);
}
static inline int extc_rc_shadeKnown(void *v) {
    return extc_rc_shadeCache[extc_rc_shadeHash(v)].v == (uintptr_t)v;
}
static inline void extc_rc_shadeRemember(void *v) {
    extc_rc_shadeCache[extc_rc_shadeHash(v)].v = (uintptr_t)v;
}
/* Advance the generation number by one; clear the table before wrapping (see above). All four mark-clearing paths call only this, no hand-written gen++. */
static inline void extc_rc_shadeNextGen(void) {
    if ((++extc_rc_shadeGen & 2047u) == 0u) memset(extc_rc_shadeCache, 0, sizeof extc_rc_shadeCache);
}
/* Cache self-check (off by default, -DEXTC_RC_SHADE_GUARD=1 enables): on a hit, redo the slow path's "really still black" test,
 * count bad when it is not black. It verifies exactly the invalidation contract "every path that clears a mark bit bumps the generation" -- miss one and
 * the cache treats a white object as black and skips reachable objects (the next sweep frees them). */
#ifndef EXTC_RC_SHADE_GUARD
#define EXTC_RC_SHADE_GUARD 0
#endif
#if EXTC_RC_SHADE_GUARD
static long long extc_rc_sgHits, extc_rc_sgBad;
static void extc_rc_sgDump(void) {
    fprintf(stderr, "[sg] hits=%lld bad=%lld\n", extc_rc_sgHits, extc_rc_sgBad);
}
static void extc_rc_sgArm(void) {
    static int _a;
    if (!_a) { _a = 1; atexit(extc_rc_sgDump); }
}
static void extc_rc_sgVerify(void *v) {
    extc_rc_sgArm();
    ExtcRcSlab *s = extc_rc_ownSlab(v);
    int ok = 0;
    if (s && s->region) {
        size_t i = extc_rc_slotOf(s, v);
        ok = (s->mark[extc_rc_word(i)] & extc_rc_bit(i)) != 0;
    }
    extc_rc_sgHits++;
    if (!ok) extc_rc_sgBad++;
}
#endif
__attribute__((unused, noinline)) static void extc_rc_shadeSlow(void *v) {   /* Keep the full ownership and bitmap checks off the cache-hit path. */
    ExtcRcSlab *s = extc_rc_ownSlab(v);
    /* `!extc_rc_wb` is already screened above, so `wb > 0` implies "at least one region is marking". With **exactly one** participating region
     * that region is it, so `s->region->marking` is always true and this dependent read is redundant; only with several regions is a per-region test needed. */
    if (!s || !s->region || (extc_rc_partN > 1 && !s->region->marking)) return;   /* skip:shade-outside */
    size_t i = extc_rc_slotOf(s, v);
    uint64_t bit = extc_rc_bit(i);
    /* Ask first "is it already black": the vast majority of calls exit here, saving one `occ` bitmap read. Swapping the order does not change the result
     * (with `occ == 0` both orders return), it is a pure ordering change. */
    if (s->mark[extc_rc_word(i)] & bit) { extc_rc_shadeRemember(v); return; }   /* skip:shade-black */
    if (!(s->occ[extc_rc_word(i)] & bit)) return;   /* skip:shade-free */
    s->mark[extc_rc_word(i)] |= bit;
    s->nMark++;   /* roll-up: the block now holds one more reachable slot */
    extc_rc_shadeRemember(v);   /* just marked black: the next barrier on the same pointer skips the whole section */
    s->region->wbDebt++;   /* record debt: this step is marking work created by the mutator */
    extc_rc_markPushForce(s->region, v);   /* a shaded object must be scanned once */
}
/* Barrier wrapper: inlined into every assignment point -- when no mark is in flight (the common case) two tests and out, without even a call;
 * only an in-flight mark pays one more call into the cold half. */
__attribute__((unused)) static inline void extc_rc_shade(void *v) {
    if (!extc_rc_wb || !v) return;   /* skip:shade-off */
#if EXTC_RC_SHADE_GUARD
    if (extc_rc_shadeKnown(v)) { extc_rc_sgVerify(v); return; }   /* skip:shade-known */
#else
    if (extc_rc_shadeKnown(v)) return;   /* skip:shade-known */
#endif
    extc_rc_shadeSlow(v);
}
/* Delete barrier (no-count tier only): in the no-count tier a **local slot** is not shaded (see initRef / initRefNoHold /
 * storeRefLocal); protection moves to the overwritten **old edge** -- shade the old value before overwriting a heap slot. Without it,
 * "read a white object from a not-yet-scanned object, that edge is then deleted on the heap, and the white object is left with the local slot as its only source"
 * would be judged dead when marking finishes.
 * When no mark is in flight (wb == 0) it costs one predicted-taken branch: not even *slot is read. */
__attribute__((unused)) static inline void extc_rc_shadeOld(void *const *slot) {
#if EXTC_RC_NOCOUNT
    if (!extc_rc_wb || !slot) return;   /* skip:old-off */
    extc_rc_shade(*slot);
#else
    (void)slot;
#endif
}
/* Once per object initialization: -O1 does not inline across call sites, so every init point pays one more call+return.
 * Forced inline puts `*slot = v` and inc at the call site; a constant self-assignment point like `initRef(&p, p)` is folded away too. */
__attribute__((unused)) static inline __attribute__((always_inline)) void extc_rc_initRef(void **slot, void *v) {
#if !EXTC_RC_NOCOUNT
    extc_rc_shade(v);   /* no-count tier: local slots carry no barrier (shadeOld shades the deleted old edge instead) */
#endif
    *slot = v;
    extc_rc_inc(v);
}
/* `...NoHold`: only store the slot, no increment. Call sites are chosen by the "this frame will not settle" analysis result (`planRcNoDec`) --
 * that function's dynamic range contains no `dec`, so omitting this `+1` never leaves an object one settle short. */
__attribute__((unused)) static inline __attribute__((always_inline)) void extc_rc_initRefNoHold(void **slot, void *v) {
#if !EXTC_RC_NOCOUNT
    extc_rc_shade(v);   /* no-count tier: local slots carry no barrier */
#endif
    *slot = v;
}

/* Overwrite an old value: read old + write + target increment + old decrement. Assigning the same value takes this path too, net change zero. */
__attribute__((unused)) static void extc_rc_storeRef(void **slot, void *v) {
#if EXTC_RC_GROUP
    EXTC_RC_GROUP_STORE(slot, v);   /* [rt:group] certificate break before the write lands */
#endif
    if (!slot) return;   /* skip:slot-null: no slot to update */
    extc_rc_shade(v);
    void *old = *slot;
    extc_rc_shadeOld(slot);   /* delete barrier: an overwrite deletes the old edge */
    *slot = v;
    extc_rc_inc(v);
    extc_rc_dec(old);
}
/* Assignment whose host region is **given statically by the caller**: saves the `ownSlab(owner)` lookup.
 *
 * Call sites: the host is a local object `new`'d in this function that is never reassigned (codegen's `rcFresh*` table).
 * The region is that allocation point's `regionOf` result -- byte-for-byte the same as the runtime lookup, just without the lookup.
 * Logic identical to `storeRefOwned` point by point (old decrement, new increment, cross-region registration). */
/* Assignment where value and host are **in the same region** (proved at compile time), so this edge cannot cross regions:
 * registration, region comparison and two `ownSlab` lookups are all unnecessary. Only the write plus (in the count tier) the holder count.
 * Emitted and called in the no-count tier only: with counting on, `storeRefOwnedReg` still needs those two lookups for the holder count. */
#if EXTC_RC_NOCOUNT
__attribute__((unused)) static inline void extc_rc_storeRefSameRegion(void **slot, void *v) {   /* skip:same-region */
#if EXTC_RC_GROUP
    EXTC_RC_GROUP_STORE(slot, v);   /* [rt:group] certificate break before the write lands */
#endif
    if (!slot) return;   /* skip:slot-null: no slot to update */
    extc_rc_shadeOld(slot);
    extc_rc_shade(v);
    *slot = v;
}
#endif
__attribute__((unused)) static inline void extc_rc_storeRefOwnedReg(void **slot, void *v,
                                                                   ExtcRcRegion *host) {
#if EXTC_RC_GROUP
    EXTC_RC_GROUP_STORE(slot, v);   /* [rt:group] certificate break before the write lands */
#endif
    extc_rc_shade(v);
    EXTC_RC_TICK(1);   /* per-component timing (`EXTC_RC_TIME=1`) */
    extc_rc_shadeOld(slot);   /* delete barrier: local slots have no barrier, so the old edge must be shaded at the delete point */
    if (slot) {
#if EXTC_RC_NOCOUNT
        /* **Only one region participates in rc**, so cross-region edges are impossible (see the note in `notePart`), and on the assignment
         * path the two `ownSlab` lookups and the region comparison are all skipped -- that was the most expensive stretch of the assignment path.
         * The host's participation is **not recorded on the assignment side**: every rc slot's region recorded participation unconditionally
         * when it was born (`extc_rc_alloc`); looking the region up again here would just pay another `ownSlab` (invariants R2/R3,
         * see `tools/check_note_part.py`). */
        if (extc_rc_partN > 1) {
            ExtcRcSlab *sv = v ? extc_rc_ownSlab(v) : (ExtcRcSlab *)0;
            /* Cross-region guard: **the new value must still be looked up** (the first cross-region write is what sets foreign);
             * the old value can have a registration to undo only if "a foreign pointer has appeared in this region", so otherwise skip that lookup. */
            if (host && sv && sv->region != host) { extc_rc_rsIncSlab(sv, v, slot); host->foreign = 1; }   /* [rt:wmark] the source slot names the group */
            if (host && host->foreign) { void *old = *slot; ExtcRcSlab *sold = old ? extc_rc_ownSlab(old) : (ExtcRcSlab *)0; if (sold && sold->region != host) extc_rc_rsDecSlab(sold, old); }
#if EXTC_RC_FOREIGN_GUARD
            if (host && !host->foreign) { void *old = *slot; if (old) { extc_rc_fgChecks++; { ExtcRcSlab *_gs = extc_rc_ownSlab(old); if (_gs && _gs->region != host) extc_rc_fgBad++; } } }
#endif
        }
#else
        void       *old  = *slot;
        ExtcRcSlab *sold = old ? extc_rc_ownSlab(old) : (ExtcRcSlab *)0;
        ExtcRcSlab *sv   = v   ? extc_rc_ownSlab(v)   : (ExtcRcSlab *)0;
        if (host) {
            if (sv && sv->region != host) { extc_rc_rsIncSlab(sv, v, slot); host->foreign = 1; }   /* [rt:wmark] the source slot names the group */
            if (host->foreign && sold && sold->region != host) extc_rc_rsDecSlab(sold, old);
        }
#endif
        *slot = v;
#if !EXTC_RC_NOCOUNT
        if (sv)   extc_rc_holdUpdSlab(sv, v, +1);
        if (sold) extc_rc_holdUpdSlab(sold, old, -1);
#endif
        return;
    }
    /* NULL slot: there is no slot to update. */
}
