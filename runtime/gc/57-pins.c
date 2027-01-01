/* ---- External edges held in slots this runtime does not own: one entry per slot [rt:pin] -------------
 *
 * A reference can be written into memory that is not an rc slot: a buffer's data area, a pool block, a board, a view. Its host cannot be proven,
 * so the edge cannot be registered as a cross-region in-edge. The value is instead **pinned as a root**: every pinned value is a mark seed,
 * and the region holding it is swept as usual.
 *
 * The table is keyed by **the slot address**, one entry per external slot, for two reasons a value-keyed table cannot give:
 *   - an overwrite must decrement the value this slot's edge actually points at. Storage can be handed back and carved again (a buffer whose pages
 *     return to a pool), so the bytes in the slot may be stale, and treating a stale word as a live reference would decrement somebody else's edge;
 *   - a structural action that drops elements (`shrink`, `release`, `clear`, a copy that abandons its source) must revoke exactly the edges of the
 *     dropped range (`extc_rc_pinDropRange`). Without that, seeding and counting stay finite only as long as a container is never reused, which is
 *     not a property a loop can keep.
 *
 * Structure: an **open-addressed hash table** (key = slot address, load <= 1/2, deletion by Knuth backward shift).
 * Threads: the table is process-wide (a region may be swept by another worker), so insert/remove/seed take the lock.
 * Direction: when the table cannot be allocated, fall back to `noSweep` -- better to collect less than to free live objects with an incomplete seed set.
 */
typedef struct ExtcRcPin { void **slot; void *v; ExtcRcRegion *rg; } ExtcRcPin;
static ExtcRcPin *extc_rc_pins;
/* pinN/pinCap are declared above the stats dump (they are counters, not part of the table's type). */
static int    extc_rc_pinLock;
static inline void extc_rc_pinLockAcq(void) {
    while (__atomic_exchange_n(&extc_rc_pinLock, 1, __ATOMIC_ACQUIRE)) { }
}
static inline void extc_rc_pinUnlock(void) {
    __atomic_store_n(&extc_rc_pinLock, 0, __ATOMIC_RELEASE);
}
static inline size_t extc_rc_pinHashOf(void *p) {
    return (size_t)(((uint64_t)(uintptr_t)p >> 3) * 0x9E3779B97F4A7C15ull >> 32);
}
/* Delete cell i: Knuth backward shift, keeping the probe chain intact (same method as the block registry). */
static __attribute__((unused)) void extc_rc_pinEraseAt(size_t i) {
    size_t cap = extc_rc_pinCap, mask = cap - 1, hole = i, j = i;
    for (;;) {
        j = (j + 1) & mask;
        if (!extc_rc_pins[j].slot) break;
        size_t k = extc_rc_pinHashOf(extc_rc_pins[j].slot) & mask;
        /* Move iff the current hole precedes j on its circular probe
         * path. The hole changes after every move, including at wrap. */
        if (((hole - k) & mask) < ((j - k) & mask)) {
#ifdef EXTC_MIR_PIN_SEEDS
            /* Preserve unread entries moved outside the frozen scan interval. */
            ExtcRcRegion *r = extc_rc_pins[j].rg;
            if (r && j >= r->pinNext && j < r->pinEnd &&
                (hole < r->pinNext || hole >= r->pinEnd))
                extc_rc_shade(extc_rc_pins[j].v);
#endif
            extc_rc_pins[hole] = extc_rc_pins[j];
            hole = j;
        }
    }
    extc_rc_pins[hole].slot = (void **)0; extc_rc_pins[hole].v = (void *)0;
    extc_rc_pins[hole].rg = (ExtcRcRegion *)0; extc_rc_pinN--;
}
static __attribute__((unused)) int extc_rc_pinGrow(void) {
    size_t cap = extc_rc_pinCap ? extc_rc_pinCap * 2 : 128, mask = cap - 1;
    ExtcRcPin *p = (ExtcRcPin *)extc_rt_calloc(cap, sizeof *p);
    if (!p) return 0;   /* skip:pin-oom */
    for (size_t i = 0; i < extc_rc_pinCap; i++) {
        if (!extc_rc_pins[i].slot) continue;
        size_t h = extc_rc_pinHashOf(extc_rc_pins[i].slot) & mask;
        while (p[h].slot) h = (h + 1) & mask;
#ifdef EXTC_MIR_PIN_SEEDS
        /* Preserve unread entries moved outside the frozen scan interval. */
        ExtcRcRegion *r = extc_rc_pins[i].rg;
        if (r && i >= r->pinNext && i < r->pinEnd &&
            (h < r->pinNext || h >= r->pinEnd))
            extc_rc_shade(extc_rc_pins[i].v);
#endif
        p[h] = extc_rc_pins[i];
    }
    extc_rt_free(extc_rc_pins);
    extc_rc_pins = p; extc_rc_pinCap = cap;
    return 1;
}
/* Record that `slot` holds `v`; `*oldOut` receives the value this slot's entry held (0 when the slot had no entry, i.e. nothing to undo).
 * A value that is not a live slot clears the entry: the slot no longer points at an rc object (a null store, a board, foreign memory). */
static __attribute__((unused)) int extc_rc_pinPut(void **slot, void *v, void **oldOut) {
    *oldOut = (void *)0;
    extc_rc_pinLockAcq();
    if (!v || !extc_rc_owns(v)) {   /* skip:pin-not-obj */
        if (extc_rc_pinN) {
            size_t mask = extc_rc_pinCap - 1;
            size_t h = extc_rc_pinHashOf(slot) & mask;
            while (extc_rc_pins[h].slot && extc_rc_pins[h].slot != slot) h = (h + 1) & mask;
            if (extc_rc_pins[h].slot) { *oldOut = extc_rc_pins[h].v; extc_rc_pinEraseAt(h); }
        }
        extc_rc_pinUnlock();
        return 1;
    }
    if ((extc_rc_pinN + 1) * 2 > extc_rc_pinCap && !extc_rc_pinGrow()) {
        extc_rc_pinUnlock();
        return 0;
    }
    size_t mask = extc_rc_pinCap - 1;
    size_t h = extc_rc_pinHashOf(slot) & mask;
    while (extc_rc_pins[h].slot && extc_rc_pins[h].slot != slot) h = (h + 1) & mask;
    ExtcRcSlab *ps = extc_rc_ownSlab(v);
    if (extc_rc_pins[h].slot) {
        *oldOut = extc_rc_pins[h].v;
        extc_rc_pins[h].v  = v;
        extc_rc_pins[h].rg = ps ? ps->region : (ExtcRcRegion *)0;
    } else {
        extc_rc_pins[h].slot = slot;
        extc_rc_pins[h].v    = v;
        extc_rc_pins[h].rg   = ps ? ps->region : (ExtcRcRegion *)0;
        extc_rc_pinN++;
    }
    extc_rc_pinUnlock();
    return 1;
}
/* Structural revocation: every edge whose slot lies in [lo, hi) stops being an edge, because the elements it belongs to are gone.
 * One pass over the table per structural action, not one pass per element. */
static __attribute__((unused)) void extc_rc_pinDropRange(void *lo, void *hi) {
    if (!lo || (uintptr_t)hi <= (uintptr_t)lo) return;   /* skip:pin-range */
    if (__atomic_load_n(&extc_rc_pinN, __ATOMIC_ACQUIRE) == 0) return;   /* skip:pin-empty */
    extc_rc_pinLockAcq();
    size_t i = 0;
    while (i < extc_rc_pinCap) {
        void **s = extc_rc_pins[i].slot;
        if (!s) { i++; continue; }   /* skip:pin-hole */
        if ((uintptr_t)s >= (uintptr_t)lo && (uintptr_t)s < (uintptr_t)hi) {
            void *v = extc_rc_pins[i].v;
            extc_rc_pinEraseAt(i);
            extc_rc_shade(v);   /* the edge is deleted: keep a value read earlier in this round reachable */
            extc_rc_dec(v);
            continue;
        }
        i++;
    }
    extc_rc_pinUnlock();
}
/* Region is dying: objects it owns need no pinning (leaving the entries would only make marking walk dead values). */
static __attribute__((unused)) void extc_rc_pinDropRegion(ExtcRcRegion *r) {
    if (__atomic_load_n(&extc_rc_pinN, __ATOMIC_ACQUIRE) == 0) return;   /* skip:pin-empty */
    extc_rc_pinLockAcq();
    size_t i = 0;
    while (i < extc_rc_pinCap) {
        if (!extc_rc_pins[i].slot) { i++; continue; }   /* skip:pin-hole */
        if (extc_rc_pins[i].rg == r) { extc_rc_pinEraseAt(i); continue; }   /* skip:pin-dead */
        i++;
    }
    extc_rc_pinUnlock();
}
/* Round start: pinned values are **roots** -- they are references stored in slots this runtime does not own.
 * Push only objects of this region; objects of other regions are handled by their own round. */
/* Keep pin scanning out of the inlined mark path. An empty table needs only the atomic count check. */
/* In-place blackening for a NOSCAN region (cg/175-region-class.inc): the push -> pop -> scan
 * round trip of an object with **no reference field** collapsed into the account update the pop side would
 * have made. Equivalence is exact, not approximate: for such an object the pop side (60-mark.c,
 * EXTC_RC_MARK_SCAN) sets the bit, counts it in `nMark` and `markedBytes`, then reaches `if (!t) continue;`
 * -- there is no child to push, no descriptor to walk and no cursor to leave behind. A caller may therefore
 * use this instead of `extc_rc_markPush` **only** when no object of the region can have a reference field,
 * which is exactly what `r->cls == EXTC_RC_REGCLS_NOSCAN` means.
 *
 * `markWork` is charged one unit like a pop, because it is the byte quota's progress measure: a round must
 * still show that it is advancing.
 */
static __attribute__((unused)) void extc_rc_markBlackInPlace(ExtcRcRegion *r, void *o) {
    ExtcRcSlab *s = extc_rc_ownSlabMark(o);
    /* One nested test instead of three early returns: nothing to do outside the region, on a slot
     * that is already black, or on a free slot. */
    if (s && s->region == r) {
        size_t i = extc_rc_slotOf(s, o);
        size_t wi = extc_rc_word(i);
        uint64_t bit = extc_rc_bit(i);
        if (!(s->mark[wi] & bit) && (s->occ[wi] & bit)) {
            s->mark[wi] |= bit;
            s->nMark++;
            r->markedBytes += (int64_t)s->ss;
            r->markWork += 1u;
        }
    }
}
static __attribute__((unused)) __attribute__((noinline)) void extc_rc_pinSeed(ExtcRcRegion *r) {
    if (__atomic_load_n(&extc_rc_pinN, __ATOMIC_ACQUIRE) == 0) return;   /* skip:pin-empty */
    extc_rc_pinLockAcq();
    for (size_t i = 0; i < extc_rc_pinCap; i++) {
        if (!extc_rc_pins[i].slot) continue;   /* skip:pin-hole */
        if (extc_rc_pins[i].rg != r) continue;
#if EXTC_RC_REGCLS && !EXTC_RC_GROUP
        /* A pinned value of a NOSCAN region is blackened where it stands: no stack traffic and no pop
         * for an object whose scan would end at `if (!t) continue;` (see extc_rc_markBlackInPlace). */
        if (r->cls == EXTC_RC_REGCLS_NOSCAN) { extc_rc_markBlackInPlace(r, extc_rc_pins[i].v); continue; }
#endif
        extc_rc_markPush(r, extc_rc_pins[i].v);
    }
    extc_rc_pinUnlock();
}
