/* ---- Small helpers on the hot path [rt:helpers] ---- */
/* Mask only for the aligned slab base. This does not establish ownership. */
__attribute__((unused)) static inline ExtcRcSlab *extc_rc_slabOf(void *p) {
    return (ExtcRcSlab *)((uintptr_t)p & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1));
}
/* Slot index from an object pointer: not a shift -- the slot stride ss rounds to 8 bytes and is not a power of two
 * (an 80-byte object takes an 80-byte slot, avoiding the internal fragmentation of power-of-two rounding). This divides with **reciprocal multiply and shift**:
 * rcp = 2^42/ss + 1 gives a quotient error < 2^-22; off and ss are both multiples of 8, so the smallest nonzero fractional part is
 * 8/ss >= 2^-17, so the floor is always exact. Exhaustive in-domain criterion: tests/reclaim-perf/slotindex.c (wired into gate.sh),
 * which uses these two **emitted** functions directly instead of a second copy. */
#define EXTC_RC_RCP_SHIFT 42
__attribute__((unused)) static inline uint64_t extc_rc_rcpOf(size_t ss) {
    return ((uint64_t)1 << EXTC_RC_RCP_SHIFT) / ss + 1;
}
/* Offset from a pointer to the payload start: **slot-head validation and indexing share one source** (computing it twice drifts). */
__attribute__((unused)) static inline size_t extc_rc_offOf(const ExtcRcSlab *s, const void *p) {
    return (size_t)((const char *)p - EXTC_RC_SLAB_DATA(s));
}
__attribute__((unused)) static inline size_t extc_rc_slotOfOff(const ExtcRcSlab *s, size_t off) {
    return (size_t)(((uint64_t)off * s->rcp) >> EXTC_RC_RCP_SHIFT);
}
__attribute__((unused)) static inline size_t extc_rc_slotOf(ExtcRcSlab *s, void *p) {
    return extc_rc_slotOfOff(s, extc_rc_offOf(s, p));
}
__attribute__((unused)) static inline uint64_t extc_rc_bit(size_t i) { return (uint64_t)1 << (i & 63); }
__attribute__((unused)) static inline size_t extc_rc_word(size_t i) { return i >> 6; }

__attribute__((unused)) static void extc_rc_oops(const char *why) {
    fprintf(stderr, "trap: reclaim: %s\n", why);
    exit(1);
}

/* Cancellation discards the whole traversal, including suspended scans. */
__attribute__((unused)) static size_t extc_rc_discardScans(ExtcRcRegion *r) {
    size_t freed = 0;
    while (r->savedScans) {
        ExtcRcScanBlock *b = r->savedScans;
        r->savedScans = b->prev;
        free(b);
        ++freed;
    }
    r->scanObj = NULL;
    r->scanOff = 0;
    r->scanDesc = 0;
    return freed;
}
