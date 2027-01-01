/* One bounded step of the closing drain: take at most maxSlabs slabs (or stop at deadlineUs) from the pending regions and move them
 * towards free(). Order inside a slab: undo the cross-region edges while the fields are intact, leave the registry, then queue the slab
 * -- free() itself stays in extc_rc_fqDrainCore, so a slab still pays exactly one free path. A region's own bookkeeping (class chains,
 * mark stack, counted-tier stack, region) is freed when its slab chain runs empty: O(#classes) per region, never per slab. */
__attribute__((unused)) static long long extc_rc_cqDrainCore(long long maxSlabs, long long deadlineUs) {
    long long done = 0;
#ifdef EXTC_RC_SEGMENT_UNLINK
    size_t edgesLeft = maxSlabs > 0 ? extc_rc_unlinkBudget() : SIZE_MAX;
#endif
    long long t0 = deadlineUs > 0 ? extc_rc_pauseNow() : 0;
    while (extc_rc_cqHead) {
        if (maxSlabs > 0 && done >= maxSlabs) break;
        if (deadlineUs > 0 && extc_rc_pauseNow() - t0 >= deadlineUs * 1000) break;
        ExtcRcRegion *r = extc_rc_cqHead;
        ExtcRcSlab *s = r->slabs;
        if (s) {
#ifdef EXTC_RC_SEGMENT_UNLINK
            /* Leave the slab registered and queued until its wide edges
             * have been withdrawn. Ordinary slots are still intact. */
            if (r->foreign) {
                for (; r->swWord < s->nwords; ++r->swWord)
                    if (!extc_rc_unlinkWide(r, s, s->occ[r->swWord], &edgesLeft)) return done;   /* skip:unlink-yield */
                r->swWord = 0;
            }
#endif
            r->slabs = s->next; if (r->slabs) r->slabs->prev = (ExtcRcSlab *)0;
            s->next = 0;
            if (!r->part) {
                for (uint32_t w = 0; w < s->nwords; w++)
                    if (s->occ[w]) extc_rc_oops("R3: occupied slot in a region with part == 0");
            }
            if (extc_rc_rsIncN) for (uint32_t w = 0; w < s->nwords; w++) {
                uint64_t bits = s->occ[w];
                while (bits) {
                    uint32_t b = (uint32_t)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    extc_rc_unlinkChildren(s, (size_t)w * 64 + b);
                }
            }
            extc_rc_ownDel(s);
            extc_rc_fqPushOne(s);
            extc_rc_cqSlabs++;
            done++;
        }
        if (!r->slabs) {
            extc_rc_cqHead = r->cqNext;
            if (!extc_rc_cqHead) extc_rc_cqTail = 0;
            for (uint32_t b = 0; b < EXTC_RC_CLS_BUCKETS; b++) {
                while (r->clsBkt[b]) { ExtcRcClass *c = r->clsBkt[b]; r->clsBkt[b] = c->next; extc_rt_free(c); }
            }
            extc_rt_free(r->mstk);
#if !EXTC_RC_NOCOUNT
            extc_rt_free(r->cstk);
#endif
            extc_rt_free(r);
            extc_rc_cqN--;
        }
    }
    return done;
}
/* Head insertion on the free chain is the only step on the release path that **must be per slot** (each slot's link value differs); the sweep's bulk free
 * (extc_rc_freeSlotWord) reuses this section too. See the freeSlot comment below: the link value goes into tid[], not the payload. */
__attribute__((unused)) static void extc_rc_freeSlotLink(ExtcRcSlab *s, size_t i) {
    if (extc_rc_rsIncN) extc_rc_unlinkChildren(s, i);   /* undo its cross-region edges first (the fields are still intact);
                                                         * with no registration ever made there is nothing to undo */
    s->tid[i] = (uint16_t)(s->freelist + 1);   /* head insertion: store the old slot number (0 = end of chain) */
    s->freelist = (int64_t)i;
#if EXTC_RC_WEAK
    if (s->ver) s->ver[i]++;   /* [rt:weak] the slot is no longer that object: the next occupant is a different object, even at the same address */
#endif
}

__attribute__((unused)) static void extc_rc_freeSlot(ExtcRcSlab *s, size_t i) {
    EXTC_RC_TICK(5);   /* per-component timing (`EXTC_RC_TIME=1`) */
    extc_rc_freeSlotLink(s, i);   /* head insertion. The link value goes into tid[] rather than the payload: a freed slot is cold, and writing those 8
                                   * payload bytes pulls the whole cache line in (RFO) -- the sweep then pays one more last-level store miss
                                   * per slot freed; tid[] is a dense 2-byte-per-slot metadata array, so writing it
                                   * touches no extra memory (this entry is written below anyway).
                                   * Encoding: slot number + 1 (0 = end of chain); limit in EXTC_RC_REUSE_MAX_SLOT. */
    size_t wi = extc_rc_word(i);   /* occupancy and registration bit share one word: compute the coordinate once */
    uint64_t bi = extc_rc_bit(i);
    s->occ[wi]   &= ~bi;
    s->rsbit[wi] &= ~bi;   /* obligation 5: leave no stale entry */
    s->nLive--;
    if (s->mark[wi] & bi) s->nMark--;   /* roll-up: a released slot may still be marked (targeted release) */
#if !EXTC_RC_NOCOUNT
    s->hold[i] = 0;
#endif
    if (s->rscnt) s->rscnt[i] = 0;
#if EXTC_RC_LAZY_FREE
    s->nfree++;   /* this hole is linked above by freeSlotLink; the counter also gates reuse of never-issued slots */
#endif
#if EXTC_RC_TRACE
    extc_rc_trMgtCur -= (long long)s->ss;
#endif
    s->region->bytes -= (int64_t)s->ss;
    s->region->freedSlots++;   /* definition: **every** freeSlot counts (counting only at sweep end would miss
 * the count-to-zero releases on the hot path, so the accessor would report 0) */
#if EXTC_RC_TRACE
    extc_rc_trFreedSlot++;   /* per-slot path: hot drops, cascades, deferred releases (the sweep word path counts separately) */
#endif
#if EXTC_RC_GROUP
/* A container slab belongs to its group and never returns to a size-class chain: an ordinary
 * allocation inside it would be a member by address but not by declaration. Empty containers are
 * dropped from the container list by the sweep, which is the only path that gives them back. */
    if (!s->avail && s->gidx == 0) extc_rc_classPush(s->region, s);   /* a free slot again: push back onto the size-class chain (see extc_rc_alloc) */
#else
    if (!s->avail) extc_rc_classPush(s->region, s);   /* a free slot again: push back onto the size-class chain (see extc_rc_alloc) */
#endif
}

/* Word-wise bulk free during sweep: all slots in a dead word are released together. Of the per-slot steps only "head insertion" differs per slot
 * (the link value differs); occupancy bit, registration bit, byte accounting, freedSlots and the size-class push happen once per word --
 * during sweep there is no allocation and no reader of these fields, so doing them per slot would just repeat the same work 64 times.
 * unlinkChildren still runs per slot (it reads the slot's fields), but the "no registration ever made" branch is hoisted out of the word loop:
 * in the default build rsIncN is always 0, so that whole section never runs. Returns the number of released slots. */
__attribute__((unused)) static size_t extc_rc_freeSlotWord(ExtcRcSlab *s, size_t w, uint64_t dead) {
    size_t base = w * 64;
    uint64_t bits = dead;
    if (extc_rc_rsIncN) {
        uint64_t _u = dead;
        while (_u) {
            uint32_t b = (uint32_t)__builtin_ctzll(_u);
            _u &= _u - 1;
            extc_rc_unlinkChildren(s, base + b);
        }
    }
#if !EXTC_RC_NOCOUNT
    /* only the holder counts differ per slot; the sweep clears them in the same pass */
    {
        uint64_t _h = dead;
        while (_h) {
            uint32_t b = (uint32_t)__builtin_ctzll(_h);
            _h &= _h - 1;
            s->hold[base + b] = 0;
        }
    }
#endif
    if (s->rscnt) {
        uint64_t _r = dead;
        while (_r) {
            uint32_t b = (uint32_t)__builtin_ctzll(_r);
            _r &= _r - 1;
            s->rscnt[base + b] = 0;
        }
    }
    s->occ[w] &= ~bits;
    s->rsbit[w] &= ~bits;   /* obligation 5: leave no stale entry */
    size_t n = (size_t)__builtin_popcountll(bits);
#if EXTC_RC_LAZY_FREE
    /* Lazy reuse (EXTC_RC_LAZY_FREE): count the holes and leave the chain empty; the allocator rebuilds the chain from the occupancy
     * bitmap when it needs a slot in this block. None can be counted twice: a slot released on the hot path already has occ = 0, so
     * the sweep never sees it as dead again, and a rebuild only runs while the chain is empty. */
    s->nfree += (uint32_t)n;
#else
    /* link each dead slot into the reuse chain (the link value lives in tid[], so the payload stays cold), then count
     * the holes (a slot freed on the hot path links itself, and the sweep never sees it again as dead: its occupancy bit
     * is already clear). */
    {
        uint64_t _l = dead;
        while (_l) {
            uint32_t b = (uint32_t)__builtin_ctzll(_l);
            _l &= _l - 1;
            size_t idx = base + (size_t)b;
            s->tid[idx] = (uint16_t)(s->freelist + 1);
            s->freelist = (int64_t)idx;
        }
    }
#endif
    s->nLive -= (uint32_t)n;
#if EXTC_RC_TRACE
    extc_rc_trMgtCur -= (long long)n * (long long)s->ss;
#endif
    s->region->bytes -= (int64_t)n * (int64_t)s->ss;
    s->region->freedSlots += n;
#if EXTC_RC_TRACE
    extc_rc_trFreedWord += (long long)n;
#endif
#if EXTC_RC_GROUP
    if (!s->avail && s->gidx == 0) extc_rc_classPush(s->region, s);
#else
    if (!s->avail) extc_rc_classPush(s->region, s);
#endif
    return n;
}

#if !EXTC_RC_NOCOUNT
