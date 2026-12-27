/* Sweep counts holes. Rebuild only when all slots have been issued and
 * the reuse chain is empty. A partial last word must exclude padding. */
#ifndef EXTC_RC_LAZY_FREE
#define EXTC_RC_LAZY_FREE 0
#endif
#if EXTC_RC_LAZY_FREE
static inline void extc_rc_rebuildHoles(ExtcRcSlab *s) {
    size_t chained = 0;
    uint32_t _w;
    for (_w = 0; _w < s->nwords; _w++) {
        uint64_t valid = (_w + 1 == s->nwords)
            ? ((s->nslots - (size_t)_w * 64 >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << (s->nslots - (size_t)_w * 64)) - 1))
            : ~(uint64_t)0;
        uint64_t h = valid & ~s->occ[_w];
        while (h) {
            uint32_t b = (uint32_t)__builtin_ctzll(h);
            h &= h - 1;
            size_t idx = (size_t)_w * 64 + (size_t)b;
            s->tid[idx] = (uint16_t)(s->freelist + 1);
            s->freelist = (int64_t)idx;
            chained++;
        }
    }
    s->nfree = (uint32_t)chained;        /* trust the occupancy bitmap, not the incremental count */
}
#endif
