/* ---- Count-zero cascade: dropping a slot drops the counts of the objects its pointer fields point at [rt:cascade] ----------------
 *
 * In the counted tier every reference field of an object that has a type descriptor was incremented when the write happened
 * (`initRef` / `storeRefOwned*` / `storeStructCons` -- the last one only increments), so releasing the object withdraws each of
 * those edges once: a child whose count reaches zero is released in the same step, and so on down the subtree. Without that, a
 * parent released by count leaves its whole subtree at a positive count that nothing decrements again, and the memory waits for
 * the region drop. The balance argument holds only if every counted write of such a slot increments once: a counted build must
 * not emit the no-increment store (`initRefNoHold`) for a slot whose object can be released here.
 *
 * Two cases are left to the sweep on purpose (collect late, never early): a slot with no descriptor is a data object with no
 * reference field; a `EXTC_RC_CONSERVATIVE` slot (its element layout cannot be enumerated, or one element has more than 32
 * reference fields) cannot be walked statically, so its fields keep their counts.
 *
 * Cross-region children: the work list belongs to the region that started the drain, but a child may live in another region. It
 * is pushed onto the same list and its later freeSlot accounts to its own region; freeSlot itself never starts a cascade (only a
 * count reaching zero does), so a drain cannot nest. If freeSlot ever becomes cascading, the inner drain must first skip while csp
 * is non-empty, so one region has at most one drain in flight.
 *
 * No C recursion -- chain-shaped heaps are millions of links deep. The work list is a region-owned array of (slab, slot)
 * pairs; a slot is pushed only at the moment its count reaches zero, so a slot is never pushed twice, and `freeSlot` clears
 * the occupied bit, so a cycle cannot visit a slot a second time (the pop of a released slot is skipped). Children are
 * counted down **before** the object is released: its descriptor and fields are still intact at that point. If the list
 * cannot grow, the child keeps its count and is left for the sweep, the same safe direction.
 * `-DEXTC_RC_CASCADE_DEBUG=1` (a compile-time macro, not a run-time environment variable) counts the released slots and checks the invariants above. */
#ifndef EXTC_RC_CASCADE_DEBUG
#define EXTC_RC_CASCADE_DEBUG 0
#endif
#if EXTC_RC_CASCADE_DEBUG
static long long extc_rc_cascRuns, extc_rc_cascFreed, extc_rc_cascMaxStack, extc_rc_cascBad;
static void extc_rc_cascDump(void) {
    fprintf(stderr, "[cascade] runs=%lld freed=%lld max_stack=%lld bad=%lld\n",
            extc_rc_cascRuns, extc_rc_cascFreed, extc_rc_cascMaxStack, extc_rc_cascBad);
}
static void extc_rc_cascArm(void) {
    static int armed;
    if (!armed) { armed = 1; atexit(extc_rc_cascDump); }
}
#endif
__attribute__((unused)) static int extc_rc_cascadePush(ExtcRcRegion *r, ExtcRcSlab *s, size_t i) {
    if (r->csp == r->cscap) {
        size_t nc = r->cscap ? r->cscap * 2 : 256;
        void **ns = (void **)extc_rt_realloc(r->cstk, nc * 2 * sizeof(void *));
        if (!ns) return 0;   /* skip:cascade-oom: out of memory: the child keeps its count and the sweep collects it */
        r->cstk = ns;
        r->cscap = nc;
    }
    r->cstk[2 * r->csp] = s;
    r->cstk[2 * r->csp + 1] = (void *)(uintptr_t)i;
    r->csp++;
    return 1;
}

#define EXTC_RC_CASCADE_CHILD(_off) do { \
    void *ch; memcpy(&ch, p + (_off), sizeof ch); \
    if (ch) { \
        ExtcRcSlab *chs = extc_rc_ownSlab(ch);   /* not a slot of this runtime: no count was added for it */ \
        if (chs) { \
            size_t chi = extc_rc_slotOf(chs, ch); \
            if (chs->occ[extc_rc_word(chi)] & extc_rc_bit(chi)) {   /* a free slot is not a live object */ \
                if (chs->hold[chi] != 0 && chs->hold[chi] != EXTC_RC_HOLD_SAT) { \
                    chs->hold[chi]--; \
                    if (chs->hold[chi] == 0) (void)extc_rc_cascadePush(r, chs, chi); \
                } \
            } \
        } \
    } \
} while (0)
__attribute__((unused)) static void extc_rc_freeSlotCascade(ExtcRcSlab *s, size_t i) {
    ExtcRcRegion *r = s->region;
    if (!r || !extc_rc_cascadePush(r, s, i)) { extc_rc_freeSlot(s, i); return; }   /* skip:cascade-oom */
#if EXTC_RC_CASCADE_DEBUG
    extc_rc_cascArm();
    if (r->csp > extc_rc_cascMaxStack) extc_rc_cascMaxStack = r->csp;
#endif
    while (r->csp) {
        r->csp--;
        ExtcRcSlab *cs = (ExtcRcSlab *)r->cstk[2 * r->csp];
        size_t ci = (size_t)(uintptr_t)r->cstk[2 * r->csp + 1];
        if (ci >= cs->nslots) {
#if EXTC_RC_CASCADE_DEBUG
            extc_rc_cascBad++;
#endif
            continue;
        }
        if (!(cs->occ[extc_rc_word(ci)] & extc_rc_bit(ci))) continue;   /* released through a cycle: nothing left to do */
        if (cs->hold[ci] != 0) {
#if EXTC_RC_CASCADE_DEBUG
            extc_rc_cascBad++;
#endif
            continue;   /* the count was raised again: still held */
        }
        const ExtcRcType *t = extc_rc_typeOf(cs, ci);
        char *p = EXTC_RC_SLAB_DATA(cs) + ci * cs->ss;
        if (t && t != EXTC_RC_CONSERVATIVE) {
            if (t->stride) {   /* repeated map: the reference field of every element */
                size_t en = extc_rc_descElems(t, cs->ss);
                for (size_t e = 0; e < en; e++)
                    for (uint32_t k = 0; k < t->nptr; k++) EXTC_RC_CASCADE_CHILD(extc_rc_descOffset(t, e, k));
            } else {
                for (uint32_t k = 0; k < t->nptr; k++) EXTC_RC_CASCADE_CHILD(t->off[k]);
            }
        }
        extc_rc_freeSlot(cs, ci);
#if EXTC_RC_CASCADE_DEBUG
        extc_rc_cascFreed++;
#endif
    }
#if EXTC_RC_CASCADE_DEBUG
    extc_rc_cascRuns++;
#endif
}
#endif
