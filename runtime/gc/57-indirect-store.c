/* Reference assignment whose host cannot be proven (`f()->f = v`, view element `a[i] = v`, a buffer's data word): the slot is registered in the table
 * above instead of being counted as an in-edge. The old value comes from the table, **never from the bytes in the slot**: storage this runtime does
 * not own can be handed back and carved again, so those bytes may be a stale pointer, and decrementing a stale word would revoke an edge somebody else still holds.
 * Only when registration fails, make **the region the target lives in** leave sweeping entirely: better to collect less than to free objects that are still
 * pointed to while the seed set is incomplete. */
__attribute__((unused)) static void extc_rc_storeRefUnknown(void **slot, void *v) {
#if EXTC_RC_GROUP
    EXTC_RC_GROUP_STORE(slot, v);   /* [rt:group] reverse-lookup the holder; break before the write lands */
#endif
    if (!slot) return;   /* skip:slot-null: no slot to update */
    extc_rc_shade(v);
    void *old = (void *)0;
    int ok = extc_rc_pinPut(slot, v, &old);
    *slot = v;
    if (old) { extc_rc_shade(old); extc_rc_dec(old); }
    extc_rc_inc(v);
    if (!ok) {
        ExtcRcRegion *r = v ? extc_rc_regionOfOwn(v) : (ExtcRcRegion *)0;
        if (r) r->noSweep = 1;
    }
}

/* Slot-address reverse lookup: which registered rc slab's data area contains this **arbitrary byte address**.
 *
 * ownSlab only accepts a slot start (it answers "is this some object's slot", verifying `k * ss == off`); when the host expression
 * cannot be proven (`(*id(s)).kids[0] = v`) the question is the weaker "which region owns this memory" --
 * a slab's data area belongs entirely to one region, so no slot start is needed. Huge blocks (payload not in an aligned block) cannot be located by mask
 * so return 0 and let the caller fall back to the conservative path. */
__attribute__((unused)) static ExtcRcSlab *extc_rc_slabOfInterior(void *p) {
    void *base = (void *)((uintptr_t)p & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1));
    ExtcRcSlab *s = extc_rc_ownHot;
    if (s && (void *)s != base) s = (ExtcRcSlab *)0;
    if (!s) {
        s = extc_rc_ownMap[extc_rc_ownHashOf(base)];
        if (!s || (void *)s != base) {
            s = extc_rc_ownProbeFast(base, 0);
        }
    }
    if (s && extc_rc_offOf(s, p) < (size_t)s->nslots * s->ss) return s;   /* skip:host-slab-mask */
    /* [rt:extent-own] The payload of a huge block is a carved range, not inside an aligned block, so the mask above cannot name it.
     * The extent arena can: it records the block per quantum, so any address inside the payload resolves to its region. */
    s = extc_rc_extLookup(p);
    if (s && extc_rc_offOf(s, p) < (size_t)s->nslots * s->ss) return s;   /* skip:host-slab-ext */
    return (ExtcRcSlab *)0;   /* skip:host-slab */
}

/* The host expression cannot be proven, but **the slot address itself** falls inside an rc slot (`(*id(s)).kids[0] = v`): the slab the slot
 * belongs to tells us the region that holds it, so this edge is bookkept as "host known" as usual (cross-region registration, old-value undo),
 * without making the target region leave sweeping entirely. Only when the slot is not in an rc slab either (view data, C/pool buffers) does it fall back
 * to the conservative direction of `storeRefUnknown`. Cost is the same order as the fallback path: that path looks up `ownSlab` anyway. */
__attribute__((unused)) static inline void extc_rc_storeRefSlot(void **slot, void *v) {
    if (!slot) return;   /* skip:slot-null: no slot to update */
    ExtcRcSlab *ss = (slot ? extc_rc_slabOfInterior((void *)slot) : (ExtcRcSlab *)0);
    if (ss && ss->region) { extc_rc_storeRefOwnedReg(slot, v, ss->region); return; }   /* skip:rt-known-host */
    extc_rc_storeRefUnknown(slot, v);
}

/* Entry for bookkeeping of whole-value stores (struct / fixed-size array **copied by value**) that carry reference leaves, when the leaves **cannot be enumerated**
 * (an enumerated payload, a generic argument carrying references): the whole block is already copied, so here every word in the target that "is a live slot"
 * is treated as a candidate reference -- **increment only, never decrement** + register cross-region edges (when the host is unprovable, instead let those target regions leave
 * sweeping). The direction matches the marking of `EXTC_RC_CONSERVATIVE`: misreading one word must cost "keep it longer",
 * never "count one fewer reference" (one fewer means freeing early). The old value is therefore not decremented -- better reclaimed late.
 *
 * Enumerable whole-value stores do not come here: codegen emits `initRef` / `storeRefOwned` /
 * `storeRefUnknown` per leaf, the same path as a direct reference-slot assignment (decrement the old, increment the new). */
__attribute__((unused)) static void extc_rc_storeStructCons(void *dst, size_t size,
                                                            void *owner, int hostKnown) {
    ExtcRcRegion *r = hostKnown ? extc_rc_regionOfOwn(owner) : (ExtcRcRegion *)0;
    extc_rc_notePart(r);   /* this path also registers cross-region edges, so the host must be counted in the participating-region number
                            * (rule R1 of `tools/check_note_part.py` guards exactly this) */
    size_t words = size / sizeof(void *);
    for (size_t i = 0; i < words; i++) {
        void *nw = ((void **)dst)[i];
        extc_rc_shade(nw);   /* a struct copy also writes references: shade leaf by leaf, otherwise incremental marking misses them */
        if (!extc_rc_owns(nw)) continue;          /* not a live slot of this runtime, so not a reference */
        ExtcRcRegion *rv = extc_rc_regionOfOwn(nw);
        /* Guard aligned word for word with storeRefOwned / storeRefUnknown: register only when the host **really proves a region**
         * (`r == 0` = local/static slot, a registration bit there could never be undone; the root table is its seed); when unprovable, make the target region
         * leave sweeping. Without the `r` test, a conservative store into a local would leave a registration bit that is never undone. */
        if (hostKnown) { if (r && rv && rv != r) { extc_rc_rsInc(nw); r->foreign = 1; r->wmUnsafe = 1; } }   /* [rt:wmark] layout copy: no owning slot */
        else { void *po = (void *)0; if (rv && !extc_rc_pinPut(&((void **)dst)[i], nw, &po)) rv->noSweep = 1; }
        extc_rc_inc(nw);
    }
}
/* Entry for a whole-value copy into a struct whose base address is provable rc storage (d.data is an interior pointer of the host slot,
 * found by slabOfInterior): the host region is known, so this takes the host-known direction -- every reference word is shaded and, when it
 * targets another region, registered as a cross-region edge (rsbit + foreign). Unlike the conservative entry it never sets noSweep: the host
 * is provable, so the target regions stay sweepable. It is still inc-only (overwritten old values are not decremented): conservative direction,
 * keep too much rather than too little. A base outside rc storage (a stack or pool view) falls back to storeStructCons with hostKnown = 0. */
__attribute__((unused)) static void extc_rc_storeStructCopy(void *dst, size_t size, void *base) {
    ExtcRcSlab *bs = base ? extc_rc_slabOfInterior(base) : (ExtcRcSlab *)0;
    ExtcRcRegion *r = (bs && bs->region) ? bs->region : (ExtcRcRegion *)0;
    extc_rc_notePart(r);
    if (!r) { extc_rc_storeStructCons(dst, size, (void *)0, 0); return; }   /* base outside rc storage: old conservative direction */   /* skip:rt-untracked-host */
    size_t words = size / sizeof(void *);
    for (size_t i = 0; i < words; i++) {
        void *nw = ((void **)dst)[i];
        extc_rc_shade(nw);
        if (!extc_rc_owns(nw)) continue;
        ExtcRcRegion *rv = extc_rc_regionOfOwn(nw);
        if (rv && rv != r) { extc_rc_rsInc(nw); r->foreign = 1; r->wmUnsafe = 1; }   /* [rt:wmark] layout copy: no owning slot */
        extc_rc_inc(nw);
    }
}

/* Entry for a whole-value store into a **local variable registered in the root table** (`var m: maybe = ...`): the leaves cannot be enumerated
 * (an enumerated payload), but their references are all in this value's own words. Treat each word as a candidate reference and increment only -- the only difference from
 * `extc_rc_storeStructCons`'s `hostKnown = 0` path is that the target region is **not** made to leave
 * sweeping: the caller has already registered this value's reference leaves as roots, statically expanded for **every** enum variant (the TY_ENUM branch
 * of `rcRootLeaves`), so the references are claimed by both "counting" and "root-table seeds" and the region is swept as usual.
 *
 * No cross-region edges registered: the host is a local on the stack, with no registration bit to undo; cross-region reachability is covered by the root-table seed
 * (the same reason as the conservative side of `extc_rc_storeStructCons`). */
__attribute__((unused)) static void extc_rc_storeStructRooted(void *dst, size_t size) {
    size_t words = size / sizeof(void *);
    for (size_t i = 0; i < words; i++) {
        void *nw = ((void **)dst)[i];
        extc_rc_shade(nw);   /* a struct copy also writes references: shade leaf by leaf, otherwise incremental marking misses them */
        if (!extc_rc_owns(nw)) continue;          /* not a live slot of this runtime, so not a reference */
        extc_rc_inc(nw);
    }
}
