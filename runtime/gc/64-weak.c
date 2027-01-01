/* ---- Weak references: a handle carries address, slot version and slab serial [rt:weak] ----
 * A weak reference reads identity back; nothing is registered and nothing runs when the target dies.
 *
 * A handle is three words: the address, the version of the slot within its slab, and the serial of that slab.
 * Taking one validates the target and allocates the slab's version table on first use; it pushes no entry onto any list.
 * Dropping one is a no-op, so a collection cannot lengthen by the number of weak references that point into the region it
 * is sweeping -- there is nothing to unlink.
 *
 * "Is it still the same object" reads five things and writes none: the slab table lookup (a returned block is gone from it),
 * the slab serial (a freed block is handed back at the same address, so the address alone does not say which slab it is),
 * the region's dead flag, the occupancy bit, and the slot version (bumped whenever the slot is released, so the next object
 * to occupy it is a different object to every reference taken earlier).
 */
__attribute__((unused)) static uint64_t extc_rc_weakTag(void *p) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    if (!s) extc_rc_oops("weak reference of an object outside every reclaimed region");   /* skip:weak-notslot */
    ExtcRcRegion *r = s->region;
    if (r->dead) extc_rc_oops("weak reference of an object in a dropped region");         /* skip:weak-dead */
    size_t k = extc_rc_slotOf(s, p);
    if (k >= s->nslots || (s->occ[extc_rc_word(k)] & extc_rc_bit(k)) == 0)
        extc_rc_oops("weak reference of an object that is not a live reclaimed slot");     /* skip:weak-vacant */
    if (!s->ver) {
        s->ver = (uint32_t *)extc_rt_calloc((size_t)s->nslots, sizeof(uint32_t));
        if (!s->ver) extc_rc_oops("out of memory for the weak version table");
    }
    extc_rc_weakOf++;
    return (uint64_t)s->ver[k];
}

__attribute__((unused)) static uint64_t extc_rc_weakGen(void *p) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    return s ? s->wgen : (uint64_t)0;   /* skip:weak-gen: not a slot => 0, which no slab serial takes, so the pair can never match */
}

__attribute__((unused)) static void *extc_rc_weakGet(void *p, uint64_t tag, uint64_t gen) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    if (!s) { extc_rc_weakMiss++; return (void *)0; }                                  /* skip:weak-no-slab */
    if (s->wgen != gen) { extc_rc_weakMiss++; return (void *)0; }                       /* skip:weak-slab-reused */
    ExtcRcRegion *r = s->region;
    if (r->dead) { extc_rc_weakMiss++; return (void *)0; }                             /* skip:weak-region-dead */
    size_t k = extc_rc_slotOf(s, p);
    if (k >= s->nslots || (s->occ[extc_rc_word(k)] & extc_rc_bit(k)) == 0) { extc_rc_weakMiss++; return (void *)0; }   /* skip:weak-slot-vacant */
    if (!s->ver || s->ver[k] != (uint32_t)tag) { extc_rc_weakMiss++; return (void *)0; }  /* skip:weak-slot-reused */
    extc_rc_weakHit++;
    return p;
}
