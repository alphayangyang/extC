/* ---- Source-side bookkeeping entries for cross-region edges + counting statistics [rt:xentry] ----
 *
 * `owner` is **the object that holds this slot** (`a->f = v` passes `a`, `*p = v` passes `p`); for something that is not a slot of this
 * runtime (a local variable, a board/pool/stack pointer) it passes null and registration does not apply -- references there are covered by the trigger point's root table.
 * Only **cross-region** edges move counters: the same edge inside one region is reached by that region's own marking, so no seed is needed.
 * The statistic `rs_live = rsInc - rsDec` is the current number of live cross-region edges; with `EXTC_RC_STATS=1` one line is printed
 * at process exit, to show it does not grow without bound with the number of rounds. */
static size_t extc_rc_pinN, extc_rc_pinCap;   /* [rt:pin] declared before the dump that reports them */
__attribute__((unused)) static void extc_rc_statsDump(void) {
    fprintf(stderr, "extc_rc_stats rs_inc=%lld rs_dec=%lld rs_live=%lld rs_hwm=%lld"
                    " releases=%lld release_slots=%lld\n",
            (long long)extc_rc_rsIncN, (long long)extc_rc_rsDecN,
            (long long)(extc_rc_rsIncN - extc_rc_rsDecN), (long long)extc_rc_rsHwm,
            (long long)extc_rc_relN, (long long)extc_rc_relSlots);
    fprintf(stderr, "[pin] n=%zu cap=%zu\n", extc_rc_pinN, extc_rc_pinCap);
    fprintf(stderr, "[quota] deadline_us=%d hits_total=%lld hits_round=%lld\n", EXTC_RC_QUOTA_DEADLINE_US, extc_rc_quotaDeadlineHits, extc_rc_quotaHitsRound);
#if EXTC_RC_GROUP
    extc_rc_groupDump();
#endif
}

__attribute__((unused)) static void extc_rc_statsArm(void) {
#if EXTC_RC_FOREIGN_GUARD
    extc_rc_fgArm();
#endif
    static int armed;
    if (armed) return;   /* skip:armed */
    armed = 1;
    if (getenv("EXTC_RC_STATS")) atexit(extc_rc_statsDump);
}

/* Inline the frequent edge update even when the cache probe increases its size. */
__attribute__((always_inline)) __attribute__((unused)) static inline void extc_rc_updateEdge(void **slot, void *v, void *owner, int writeSlot) {
#if EXTC_RC_GROUP
    EXTC_RC_GROUP_STORE_OWNED(slot, v, owner);   /* [rt:group] the owner names the group: break before the write lands */
#endif
    extc_rc_shade(v);
    EXTC_RC_TICK(2);   /* per-component timing (`EXTC_RC_TIME=1`) */
    extc_rc_shadeOld(slot);   /* delete barrier: local slots have no barrier, so the old edge must be shaded at the delete point */
    if (slot) {
        /* Look up the registration table once per distinct pointer: owner / old value / new value, one each; afterwards all bookkeeping goes through
         * the `*Slab` variants. The three chains could look up the same pointers up to 7 times (once each + rsInc/rsDec
         * + again inside inc/dec), and the lookup itself became the most expensive thing on the assignment path. */
#if EXTC_RC_NOCOUNT
        if (extc_rc_partN > 1) {
            ExtcRcSlab *so   = owner ? extc_rc_ownSlab(owner) : (ExtcRcSlab *)0;
            ExtcRcSlab *sv   = v     ? extc_rc_ownSlab(v)     : (ExtcRcSlab *)0;
            if (so) {
                ExtcRcRegion *r = so->region;
                if (sv && sv->region != r) { extc_rc_rsIncSlab(sv, v, slot); r->foreign = 1; }   /* [rt:wmark] the source slot names the group */
                if (r->foreign) { void *old = *slot; ExtcRcSlab *sold = old ? extc_rc_ownSlab(old) : (ExtcRcSlab *)0; if (sold && sold->region != r) extc_rc_rsDecSlab(sold, old); }
#if EXTC_RC_FOREIGN_GUARD
                if (!r->foreign) { void *old = *slot; if (old) { extc_rc_fgChecks++; { ExtcRcSlab *_gs = extc_rc_ownSlab(old); if (_gs && _gs->region != r) extc_rc_fgBad++; } } }
#endif
            }
        }
#else
        ExtcRcSlab *so   = owner ? extc_rc_ownSlab(owner) : (ExtcRcSlab *)0;
        void       *old  = *slot;                    /* must be read before the write */
        ExtcRcSlab *sold = old ? extc_rc_ownSlab(old) : (ExtcRcSlab *)0;
        ExtcRcSlab *sv   = v   ? extc_rc_ownSlab(v)   : (ExtcRcSlab *)0;
        if (so) {
            ExtcRcRegion *r = so->region;
            if (sv && sv->region != r) { extc_rc_rsIncSlab(sv, v, slot); r->foreign = 1; }   /* [rt:wmark] the source slot names the group */
            if (r->foreign && sold && sold->region != r) extc_rc_rsDecSlab(sold, old);
        }
#endif
        if (writeSlot) *slot = v;
#if !EXTC_RC_NOCOUNT
        /* When `sold`/`sv` is null this count has no effect (the first line of holdUpd is the same lookup). */
        if (sv)   extc_rc_holdUpdSlab(sv, v, +1);
        if (sold) extc_rc_holdUpdSlab(sold, old, -1);
#endif
        return;
    }
    /* NULL slot: there is no slot to update. */
}

__attribute__((always_inline)) __attribute__((unused)) static inline void extc_rc_storeRefOwned(void **slot, void *v, void *owner) {
    extc_rc_updateEdge(slot, v, owner, 1);
}
