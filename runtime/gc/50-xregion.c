/* ---- Source-side bookkeeping: counting and undoing cross-region in-edges [rt:xregion] ----
 *
 * `rsbit` is a **cache** of "this target slot has live in-edges from another region", maintained by each slot's `rscnt`: 0 to 1
 * sets the bit, 1 to 0 clears it, and the saturated value ("many edges") sticks and is never decremented -- the same soundness rule as the holder count.
 *
 * The count is transferred in three places:
 *   1. `extc_rc_storeRefOwned`: one assignment replaces one edge (old value decremented, new value incremented), for **cross-region** edges only;
 *   2. `extc_rc_freeSlot`: freeing an object drops the cross-region edges it holds (the object is gone, so are the edges);
 *   3. `extc_rc_regionFree`: dropping a whole region decrements in bulk the cross-region edges held by objects in that region **that are still live**.
 * So the number of registered bits equals the current number of live cross-region edges, decoupled from the number of rounds (a scheme that only sets bits and never clears them would let seeds build up to every object).
 * The cost is a pass over the pointer fields of the region's slots when the region is dropped (O(live slots of this region)), without scanning the whole table and without touching other regions. */
/* Registration/undo counters: `rs_live = inc - dec` is the current number of live cross-region edges; `rs_hwm` is its high-water mark.
 * The criterion looks at the **high-water mark**: when undo keeps up, it is bounded only by the sweep trigger threshold (memory pressure), independent of the number of rounds.
 * With EXTC_RC_STATS=1 these numbers are printed at process exit. */
__attribute__((unused)) static int64_t extc_rc_rsIncN, extc_rc_rsDecN, extc_rc_rsHwm;
/* Count and slot count of targeted release on overwrite (`extc_rc_storeRefOwnedRelease`). Statistics only: the criterion must show that
 * release **really frees something** (a no-op has to be visible too). Printed by `EXTC_RC_STATS=1` like the `rs_*` numbers. */
__attribute__((unused)) static int64_t extc_rc_relN, extc_rc_relSlots;

__attribute__((unused)) static ExtcRcRegion *extc_rc_regionOfOwn(void *p) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    return s ? s->region : (ExtcRcRegion *)0;
}

/* Run-time guard for the cross-region old-value invariant (**compile-time** switch, off by default so the default build pays nothing):
 * at the points that skip the old-value lookup because "this region has no foreign pointers", recompute the old value's region and count it;
 * if "the old value is a foreign pointer that was never registered" really occurs, the foreign invariant is broken, so the count is non-zero (the gate turns red).
 * The criterion requires checks>0 and bad==0: **not reaching the guard (checks==0) must also fail**, it may not masquerade as green. */
#ifndef EXTC_RC_FOREIGN_GUARD
#define EXTC_RC_FOREIGN_GUARD 0
#endif
#if EXTC_RC_FOREIGN_GUARD
static long long extc_rc_fgChecks, extc_rc_fgBad;
static void extc_rc_fgDump(void) { fprintf(stderr, "[fg] checks=%lld bad=%lld\n", extc_rc_fgChecks, extc_rc_fgBad); }
static void extc_rc_fgArm(void) { static int _a; if (!_a) { _a = 1; atexit(extc_rc_fgDump); } }
#endif
/* `rscnt` (per-slot cross-region in-edge count) is **lazily allocated**: a slab that never sees a registration never builds the table
 * so a shape that never crosses regions saves the whole table (2 B per slot). */
static void extc_rc_rsAlloc(ExtcRcSlab *s) {
    if (s->rscnt) return;   /* skip:rscnt-have */
    s->rscnt = (uint16_t *)extc_rt_calloc((size_t)s->nslots, sizeof(uint16_t));
    if (!s->rscnt) extc_rc_oops("rscnt allocation failed");
}
__attribute__((unused)) static void extc_rc_rsInc(void *t) {
    ExtcRcSlab *s = extc_rc_ownSlab(t);
    if (!s) return;   /* skip:not-own */
    size_t i = extc_rc_slotOf(s, t);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return;   /* skip:occ-free */
    extc_rc_rsAlloc(s);
    if (s->rscnt[i] == EXTC_RC_HOLD_SAT) return;          /* saturated: sticks, never wrongly decremented to zero */   /* skip:sat-inc */
    if (s->rscnt[i]++ == 0) { s->rsbit[extc_rc_word(i)] |= extc_rc_bit(i); s->region->seedAny = 1; }
    extc_rc_rsIncN++;
    if (extc_rc_rsIncN - extc_rc_rsDecN > extc_rc_rsHwm) extc_rc_rsHwm = extc_rc_rsIncN - extc_rc_rsDecN;
}

__attribute__((unused)) static void extc_rc_rsDec(void *t) {
    ExtcRcSlab *s = extc_rc_ownSlab(t);
    if (!s) return;   /* skip:not-own */
    size_t i = extc_rc_slotOf(s, t);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return;   /* skip:occ-free */
    if (!s->rscnt || s->rscnt[i] == 0 || s->rscnt[i] == EXTC_RC_HOLD_SAT) return;   /* skip:sat-dec */
    if (--s->rscnt[i] == 0) s->rsbit[extc_rc_word(i)] &= ~extc_rc_bit(i);
    extc_rc_rsDecN++;
}

__attribute__((unused)) static void extc_rc_wmarkSlot(void **slot) {
    if (!slot) return;   /* skip:wmark-noslot */
    ExtcRcSlab *so = extc_rc_ownSlab((void *)slot);
    if (!so) so = extc_rc_extLookup((void *)slot);   /* [rt:extent-own] a field inside a huge payload: the carved range names the block */
    if (!so || !so->wmark) return;   /* skip:wmark-noslab -- stride below the threshold, or the slot lives outside a managed slab */
    size_t i = extc_rc_slotOf(so, (void *)slot);
    char  *base = EXTC_RC_SLAB_DATA(so) + i * so->ss;
    long  off = (long)((char *)slot - base);
    if (off < 0 || (size_t)off >= so->ss) { so->region->wmUnsafe = 1; return; }   /* skip:rt-unmapped-field */
    size_t g = (size_t)off >> 6;
    so->wmark[i * so->wmW + (g >> 6)] |= (uint64_t)1 << (g & 63);
}
/* Cross-region bookkeeping for an already-resolved slab: saves the repeated `ownSlab` lookup in each entry.
 * Criterion identical to `extc_rc_rsInc`/`rsDec` point by point (occupied bit, saturation sticks, bitmap maintenance),
 * except that "find the slab" is left to the caller -- the caller already looked up the same pointer anyway. */
__attribute__((unused)) static void extc_rc_rsIncSlab(ExtcRcSlab *s, void *t, void **srcSlot) {
    if (srcSlot) extc_rc_wmarkSlot(srcSlot);   /* the source slot: its bitmap records which 64-byte groups to look at */
    size_t i = extc_rc_slotOf(s, t);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return;   /* skip:occ-free */
    extc_rc_rsAlloc(s);
    if (s->rscnt[i] == EXTC_RC_HOLD_SAT) return;   /* skip:sat-inc */
    if (s->rscnt[i]++ == 0) { s->rsbit[extc_rc_word(i)] |= extc_rc_bit(i); s->region->seedAny = 1; }
    extc_rc_rsIncN++;
    if (extc_rc_rsIncN - extc_rc_rsDecN > extc_rc_rsHwm) extc_rc_rsHwm = extc_rc_rsIncN - extc_rc_rsDecN;
}

__attribute__((unused)) static void extc_rc_rsDecSlab(ExtcRcSlab *s, void *t) {
    size_t i = extc_rc_slotOf(s, t);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return;   /* skip:occ-free */
    if (!s->rscnt || s->rscnt[i] == 0 || s->rscnt[i] == EXTC_RC_HOLD_SAT) return;   /* skip:sat-dec */
    if (--s->rscnt[i] == 0) s->rsbit[extc_rc_word(i)] &= ~extc_rc_bit(i);
    extc_rc_rsDecN++;
}

/* A slot that is **about to stop being an object**: undo by source the edges it holds into other regions. Fields and type descriptor
 * must still be intact when reading, so every call site runs before the free-chain store and the descriptor clear. */
__attribute__((unused)) static void extc_rc_unlinkChildren(ExtcRcSlab *s, size_t i) {
#ifdef EXTC_RC_SEGMENT_UNLINK
    /* Another region's registrations do not imply any outgoing edges here. */
    if (!s->region->foreign) return;   /* skip:unlink-local */
#endif
    char *p = EXTC_RC_SLAB_DATA(s) + i * s->ss;
    const ExtcRcType *t = extc_rc_typeOf(s, i);
    if (t == EXTC_RC_CONSERVATIVE) {
        size_t words = s->ss / sizeof(void *);
        if (s->wmark && !s->region->wmUnsafe) {   /* [rt:wmark]: only the 64-byte groups that were ever stored a cross-region value */
            uint64_t *wm = s->wmark + (size_t)i * (size_t)s->wmW;
            size_t gbase = 0;
            for (uint32_t k = 0; k < s->wmW; k++, gbase += 64) {
                uint64_t bits = wm[k];
                if (!bits) continue;
                wm[k] = 0;   /* the slot is going away: a reused slot starts with an empty bitmap */
                while (bits) {
                    uint32_t b = (uint32_t)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    size_t w0 = (gbase + (size_t)b) * 8;   /* the 8 words of a set group are the only candidates */
                    for (size_t q = 0; q < 8 && w0 + q < words; q++) {
                        void *c = ((void **)p)[w0 + q];
                        if (c) { ExtcRcSlab *cs = extc_rc_ownSlab(c); if (cs && cs->region != s->region) extc_rc_rsDecSlab(cs, c); }
                    }
                }
            }
            return;
        }
        for (size_t w = 0; w < words; w++) {
            void *c = ((void **)p)[w];
            if (c) { ExtcRcSlab *cs = extc_rc_ownSlab(c); if (cs && cs->region != s->region) extc_rc_rsDecSlab(cs, c); }
        }
        return;
    }
    if (!t) return;   /* skip:no-desc */
    if (t->stride) {   /* repeated map: only the reference fields of every element */
        size_t en = extc_rc_descElems(t, s->ss);
        for (size_t e = 0; e < en; e++)
            for (uint32_t k = 0; k < t->nptr; k++) {
                void *c = *(void **)(p + extc_rc_descOffset(t, e, k));
                if (c) { ExtcRcSlab *cs = extc_rc_ownSlab(c); if (cs && cs->region != s->region) extc_rc_rsDecSlab(cs, c); }
            }
        return;
    }
    for (uint32_t k = 0; k < t->nptr; k++) {
        void *c = *(void **)(p + t->off[k]);
        if (c) { ExtcRcSlab *cs = extc_rc_ownSlab(c); if (cs && cs->region != s->region) extc_rc_rsDecSlab(cs, c); }
    }
}

#ifdef EXTC_RC_SEGMENT_UNLINK
static inline size_t extc_rc_unlinkBudget(void);
/* Spend one allowance per sweep step across all wide dead slots. Keep
 * occupancy until the word is released. Cleared edges cannot be withdrawn
 * twice if region close interrupts this cursor. Retire the descriptor only
 * after its last edge, so the ordinary word release can skip these slots. */
static int extc_rc_unlinkWide(ExtcRcRegion *r, ExtcRcSlab *s, uint64_t dead, size_t *left) {
    uint32_t w = r->swWord;
    for (; dead; dead &= dead - 1) {
        size_t i = (size_t)w * 64 + (unsigned)__builtin_ctzll(dead);
        const ExtcRcType *t = extc_rc_typeOf(s, i);
        if (!t || t == EXTC_RC_CONSERVATIVE) continue;
        size_t count = extc_rc_descElems(t, s->ss) * t->nptr;
        if (count <= 8) continue;
        char *p = EXTC_RC_SLAB_DATA(s) + i * s->ss;
        while (r->unlinkOff < count) {
            if (!*left) { ++r->unlinkYields; return 0; }   /* skip:unlink-yield */
            --*left;
            size_t n = r->unlinkOff++;
            char *field = p + extc_rc_descOffset(t, n / t->nptr, (uint32_t)(n % t->nptr));
            void *v;
            memcpy(&v, field, sizeof v);
            ExtcRcSlab *child = v ? extc_rc_ownSlab(v) : NULL;
            if (child && child->region != r) {
                extc_rc_rsDecSlab(child, v);
                v = NULL;
                memcpy(field, &v, sizeof v);
            }
        }
        s->tid[i] = 0;
        r->unlinkOff = 0;
    }
    return 1;
}
#endif
