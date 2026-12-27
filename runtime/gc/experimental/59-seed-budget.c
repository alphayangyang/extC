/* Shared quota for seed words, pushes and subsequent stack pops.
 * Keep the cursor on a partially consumed word. Its remaining seedBits
 * must be pushed before advancing, even when only one unit is available. */
#if EXTC_RC_WORK_BUDGET > 0
static inline size_t extc_rc_seedBudget(ExtcRcRegion *r, size_t wleft,
                                        size_t *pushCount, size_t *wordCount) {
    size_t pushes = *pushCount, words = *wordCount;
    while (pushes < EXTC_RC_SEED_PUSHES && words < EXTC_RC_SEED_WORDS && r->seedSlab && wleft > 0) {
        ExtcRcSlab *ss = r->seedSlab;
        if (!r->seedBits) {   /* entering this word: scanning counts as 1 unit, then take a bit */
            r->seedBits = ss->rsbit[r->seedWord] & ss->occ[r->seedWord];
            words++;
            wleft--;
        }
        while (r->seedBits && wleft > 0 && pushes < EXTC_RC_SEED_PUSHES) {
            uint32_t b = (uint32_t)__builtin_ctzll(r->seedBits);
            r->seedBits &= r->seedBits - 1;
            extc_rc_markPush(r, EXTC_RC_SLAB_DATA(ss) + ((size_t)r->seedWord * 64 + b) * ss->ss);
            pushes++;
            wleft--;
        }
        if (r->seedBits) break;   /* total/slot quota used up with bits left, so stop on this word and continue pushing next step */
        r->seedWord++;            /* advance the cursor only after this word is fully pushed */
        if (r->seedWord >= ss->nwords) { r->seedSlab = ss->next; r->seedWord = 0; }
    }
    *pushCount = pushes;
    *wordCount = words;
    return wleft;
}
#endif
