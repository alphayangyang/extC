__attribute__((unused)) static uint16_t extc_rc_hold(void *p) {
#if EXTC_RC_NOCOUNT
    (void)p;
    return 0;   /* no-count tier: the `hold` array does not exist (nothing allocates it since the sixteenth cut) */
#else
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    if (!s) return 0;   /* skip:not-own */
    size_t i = extc_rc_slotOf(s, p);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return 0;   /* skip:occ-free */
    return s->hold[i];
#endif
}

/* Read-only accessor for the cross-region in-edge count (`rscnt`): the criterion uses it to check the "sticks at the ceiling" guard --
 * a count wrapping to 0 would make "there are still live in-edges" false, and the target could be swept while it still has in-edges. */
__attribute__((unused)) static uint16_t extc_rc_rsCount(void *p) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    if (!s) return 0;   /* skip:not-own */
    size_t i = extc_rc_slotOf(s, p);
    if (!(s->occ[extc_rc_word(i)] & extc_rc_bit(i))) return 0;   /* skip:occ-free */
    if (!s->rscnt) return 0;   /* skip:rscnt-none */
    return s->rscnt[i];
}

/* Cross-region registration: set a bit in the **target slot's** registration bitmap. Dedup means repeated registration costs nothing;
 * the bit is cleared by extc_rc_freeSlot when the slot is released, so no stale entry (obligations 2, 5). */
__attribute__((unused)) static void extc_rc_register(void *p) {
    if (!extc_rc_owns(p)) return;    /* not a live slot of this runtime, so registration does not apply */   /* skip:not-own */
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    size_t i = extc_rc_slotOf(s, p);
    if (s->rsbit[extc_rc_word(i)] & extc_rc_bit(i)) return;   /* skip:reg-dup */
    s->rsbit[extc_rc_word(i)] |= extc_rc_bit(i); s->region->seedAny = 1;
}

__attribute__((unused)) static int extc_rc_isRegistered(void *p) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    if (!s) return 0;   /* skip:not-own */
    size_t i = extc_rc_slotOf(s, p);
    return (s->rsbit[extc_rc_word(i)] >> (i & 63)) & 1;
}

__attribute__((unused)) static int extc_rc_isLive(void *p) {
    return extc_rc_owns(p);
}

/* Resolution region: bump allocation, O(1); reset moves the pointer back and returns the whole span. A bump object is not a slab slot,
 * so it cannot enter inc/dec/register and does not count toward region occupied bytes (the span goes back on reset). */
__attribute__((unused)) static void *extc_rc_bump(ExtcRcRegion *r, size_t n) {
    /* `notePart` is **not** recorded here: bump slots never set the occupied bit, and `rsIncSlab`/`rsDecSlab` always
     * return early for them, so per-slot registration does not apply to bump objects anyway (their reclamation is a whole-span reset). Since registration
     * can never happen on a bump slot, the gate skipping it for them is equivalent -- recording it would only disable the fast path for nothing. */
    size_t ss = extc_rc_slotSize(n);
    if (!r->bump || (size_t)(r->bump_end - r->bump) < ss) {
        ExtcRcSlab *s = extc_rc_slabNew(r, ss);
        s->prev = (ExtcRcSlab *)0; if (r->slabs) r->slabs->prev = s; s->next = r->slabs;
        r->slabs = s;
        r->bumpSlab = s;
        r->bump = EXTC_RC_SLAB_DATA(s);
        r->bump_end = r->bump + (size_t)s->nslots * s->ss;
    }
    void *p = r->bump;
    r->bump += ss;
    memset(p, 0, ss);
    return p;
}

__attribute__((unused)) static void extc_rc_bumpReset(ExtcRcRegion *r) {
    if (!r->bumpSlab) return;   /* skip:no-bumpslab */
    r->bump = EXTC_RC_SLAB_DATA(r->bumpSlab);
    r->bump_end = r->bump + (size_t)r->bumpSlab->nslots * r->bumpSlab->ss;
}
