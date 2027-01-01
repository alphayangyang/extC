/* ---- Grouped T2 prototype: dedicated container arm [rt:group3] ----
 *
 * Modes 3 and 4 give every declared group its own slabs: members are never mixed with ordinary
 * objects, so a pointer taken from a slab header says which group (if any) owns the whole block.
 * That single field replaces the address to group table on every path that already holds a slab:
 * the mark scan, the sweep cursor and the store guard.
 *
 * Mode 3 is the layout arm: same container, same allocation, and still one mark bit per member.
 * Mode 4 is the certificate arm: the first time a member of a certified group is popped, the
 * whole group is declared alive for this round (one round number, one byte count) and every
 * further pop from that group is dropped before the slot is even located.
 *
 * Containers are taken from the size-class allocator by extc_rc_slabNew and are never pushed back
 * on a size-class chain while the group owns them, so an ordinary allocation cannot land inside a
 * group. Empty container slabs are given back when the group dies; a slab keeps its identity until
 * then, which is what makes the owner field trustworthy. */
#if EXTC_RC_GROUP_MODE >= 3

/* Owner of a slab, as a group index: -1 for an ordinary slab. */
static int32_t extc_rc_groupSlabOwner(const ExtcRcSlab *sl) {
    return sl ? sl->gidx - 1 : -1;
}

/* Live payload bytes of a container: every slot the workload still holds is a live member (a
 * certified group is never partially released, and an open group is swept by the plain path). */
__attribute__((unused)) static int64_t extc_rc_groupContainerLive(const ExtcRcGroup *g) {
    int64_t n = 0;
    ExtcRcSlab *sl;
    for (sl = g->slabs; sl; sl = sl->gnext) n += (int64_t)sl->nLive;   /* members, not bytes */
    return n;
}

/* Payload bytes a container reserves: its slabs cover the whole block, not only the bump cursor. */
static int64_t extc_rc_groupContainerBytes(const ExtcRcGroup *g) {
    int64_t n = 0;
    ExtcRcSlab *sl;
    for (sl = g->slabs; sl; sl = sl->gnext) {
        size_t live = (size_t)sl->nLive;
        n += (int64_t)live * (int64_t)sl->ss;
    }
    return n;
}

/* True when no slot of this slab is pointed at from another region: the bulk reset may only run
 * when the cross-region registration bitmap is clear (same rule as the whole-slab reset). */
static int extc_rc_groupSlabQuiet(const ExtcRcSlab *sl) {
    uint32_t w;
    for (w = 0; w < sl->nwords; w++)
        if (sl->rsbit[w]) return 0;
    return 1;
}

static void extc_rc_groupUnlinkSlab(ExtcRcGroup *g, ExtcRcSlab *sl) {
    ExtcRcSlab *p = (ExtcRcSlab *)0;
    ExtcRcSlab *c = g->slabs;
    while (c && c != sl) {
        p = c;
        c = c->gnext;
    }
    if (!c) return;
    if (p) p->gnext = c->gnext;
    else g->slabs = c->gnext;
    c->gnext = (ExtcRcSlab *)0;
    if (g->nslabs > 0) g->nslabs--;
    extc_rc_groupMemSlabs--;
}

/* Allocate one member inside the open group's container. Returns 0 when the size cannot live in a
 * container (huge blocks keep one slot per block) or when the group is not open any more; the
 * caller then falls through to the ordinary path. The accounting below is the ordinary
 * allocation tail, copied on purpose: a container slot is a real slot of a real slab for every
 * other part of the runtime (release, weak references, occupancy). */
static char *extc_rc_groupAllocMember(ExtcRcRegion *r, size_t ss, const ExtcRcType *td) {
    ExtcRcGroup *g;
    ExtcRcSlab *sl;
    size_t i, wi;
    uint64_t bi;
    char *p;
    if (extc_rc_groupOpenIdx < 0) return (char *)0;
    g = &extc_rc_groups[extc_rc_groupOpenIdx];
    if (g->sealed || g->broken) return (char *)0;
    if (ss > EXTC_RC_SLAB_SIZE / 4) return (char *)0;
    sl = g->slabs;
    if (!sl || sl->ss != ss || sl->bump >= sl->nslots) {
        sl = extc_rc_slabNew(r, ss);
        if (!sl) return (char *)0;
        /* the region's slab chain is linked by the ordinary allocation path, not by slabNew;
         * a container slab that stayed off that chain would be invisible to the sweep cursor. */
        sl->prev = (ExtcRcSlab *)0;
        if (r->slabs) r->slabs->prev = sl;
        sl->next = r->slabs;
        r->slabs = sl;
        sl->gidx = (int32_t)extc_rc_groupOpenIdx + 1;
        sl->gnext = g->slabs;
        g->slabs = sl;
        g->nslabs++;
        extc_rc_groupSlabN++;
        extc_rc_groupMemSlabs++;
        if (extc_rc_groupMemSlabs > extc_rc_groupMemPeak) extc_rc_groupMemPeak = extc_rc_groupMemSlabs;
    }
    i = sl->bump++;
    p = EXTC_RC_SLAB_DATA(sl) + i * sl->ss;
    extc_rc_zeroSmall(p, ss);
    wi = extc_rc_word(i);
    bi = extc_rc_bit(i);
    sl->occ[wi] |= bi;
    sl->nLive++;
    if (r->marking) {
        sl->mark[wi] |= bi;
        sl->nMark++;
    }
    if (r->sweeping && sl->swEpoch != r->swId && (sl != r->swSlab || wi >= r->swWord)) {
        sl->mark[wi] |= bi;
        sl->nMark++;
    }
    sl->tid[i] = extc_rc_typeIdx(sl, td);
#if !EXTC_RC_NOCOUNT
    sl->hold[i] = 0;
#endif
    r->bytes += (int64_t)ss;
    r->allocBytes += (int64_t)ss;
#if EXTC_RC_TRACE
    extc_rc_trMgtCur += (long long)ss;
    if (extc_rc_trMgtCur > extc_rc_trMgtPeak) extc_rc_trMgtPeak = extc_rc_trMgtCur;
    if (r->marking || r->sweeping) extc_rc_trRoundBytes += (long long)ss;
#endif
    if (g->n == g->cap) {
        size_t want = g->cap ? g->cap * 2 : EXTC_RC_GROUP_CAP0;
        void **grown = (void **)extc_rt_realloc(g->mem, want * sizeof(void *));
        if (!grown) extc_rc_oops("container member list allocation failed");
        g->mem = grown;
        g->cap = want;
    }
    g->mem[g->n++] = p;
    extc_rc_groupMemberN++;
    extc_rc_groupAllocs++;
    return p;
}

/* Seal a group whose members live in its own container: every member must sit on a slot start of
 * a slab this group owns, every reference field must point at a member of the same container, and
 * following the first reference field must walk the whole group once. The cycle is still the
 * workload's declaration; this only checks that the declaration is what the heap says it is. */
static int extc_rc_groupSealContainer(ExtcRcGroup *g) {
    int ok = 1;
    ExtcRcRegion *reg = (ExtcRcRegion *)0;
    int32_t gi = (int32_t)(g - extc_rc_groups);
    size_t i, j;
    if (g->n == 0) ok = 0;
    if (ok) {
        ExtcRcSlab *s0 = extc_rc_slabOfInterior(g->mem[0]);
        if (!s0 || extc_rc_groupSlabOwner(s0) != gi) ok = 0;
        else reg = s0->region;
    }
    for (i = 0; ok && i < g->n; i++) {
        void *m = g->mem[i];
        ExtcRcSlab *s = extc_rc_slabOfInterior(m);
        const ExtcRcType *td;
        size_t off, k;
        if (!s || s->region != reg || extc_rc_groupSlabOwner(s) != gi) {
            ok = 0;
            continue;
        }
        off = (size_t)((char *)m - EXTC_RC_SLAB_DATA(s));
        k = extc_rc_slotOfOff(s, off);
        if (k >= s->nslots || k * s->ss != off) {
            ok = 0;
            continue;
        }
        if ((s->occ[extc_rc_word(k)] & extc_rc_bit(k)) == 0) {
            ok = 0;
            continue;
        }
        td = extc_rc_typeOf(s, k);
        if (!td || td == EXTC_RC_CONSERVATIVE || td->stride || td->nptr == 0 || td->off[0] != 0) {   /* a repeated descriptor is a block, not a member */
            ok = 0;
            continue;
        }
        for (j = 0; ok && j < td->nptr; j++) {
            void *v = *(void **)((char *)m + td->off[j]);
            ExtcRcSlab *sv;
            if (!v) continue;
            sv = extc_rc_slabOfInterior(v);
            if (!sv || extc_rc_groupSlabOwner(sv) != gi) ok = 0;
        }
    }
    if (ok) {
        void *cur = g->mem[0];
        size_t seen = 0;
        for (;;) {
            ExtcRcSlab *sc = extc_rc_slabOfInterior(cur);
            void *nxt;
            if (!sc || extc_rc_groupSlabOwner(sc) != gi) {
                ok = 0;
                break;
            }
            nxt = *(void **)cur;
            if (!nxt) {
                ok = 0;
                break;
            }
            seen++;
            cur = nxt;
            if (cur == g->mem[0]) break;
            if (seen > g->n) {
                ok = 0;
                break;
            }
        }
        if (ok && (cur != g->mem[0] || seen != g->n)) ok = 0;
    }
    if (ok) {
        g->region = reg;
        g->sealed = 1;
        g->markRound = 0;
        g->releaseRound = 0;
        g->aliveRound = -1;
    }
    return ok;
}

/* Pop-side hook of the mark scan. The slab pointer is already in hand, so group identity is one
 * field read; the group is then remembered per round, not per member. Returns 1 when the caller
 * must stop: the whole group was declared alive and no slot of it is touched. */
static int extc_rc_groupSkipPopped(ExtcRcRegion *r, ExtcRcSlab *sl) {
    static ExtcRcSlab *cacheSl;
    static int32_t cacheGi = -1;
    static uint32_t cacheRound;
    ExtcRcGroup *g;
    int32_t gi;
    int64_t rid;
    if (!sl || sl->gidx == 0) return 0;
    if (cacheRound != r->swId) {
        cacheRound = r->swId;
        cacheSl = (ExtcRcSlab *)0;
        cacheGi = -1;
    }
    if (cacheSl == sl) {
        gi = cacheGi;
    } else {
        gi = sl->gidx - 1;
        cacheSl = sl;
        cacheGi = gi;
        extc_rc_groupSlabLookups++;
    }
    if (gi < 0 || (size_t)gi >= extc_rc_groupN) return 0;
    g = &extc_rc_groups[gi];
    if (!g->sealed || g->broken || g->region != r) return 0;
    rid = (int64_t)r->swId + 1;
    if (rid <= g->sealRound) return 0;
    if (g->markRound != rid) {
        g->markRound = rid;
        g->markRounds++;
        g->liveBytes = extc_rc_groupContainerBytes(g);
        r->markedBytes += g->liveBytes;
        extc_rc_groupEpochMarks++;
        extc_rc_groupSlabHits++;
    }
    return 1;
}
/* The pop-side hook used by the mark scan: recover the slab from the object, then ask the
 * container. The slab is derived from the address (a bitmask and one lookup), never from the
 * address-to-group table; an object outside the region is not a group member for this round. */
static int extc_rc_groupSkipPoppedObj(ExtcRcRegion *r, void *o) {
    ExtcRcSlab *sl = extc_rc_ownSlabMark(o);
    if (!sl || sl->region != r) return 0;
    return extc_rc_groupSkipPopped(r, sl);
}

/* Keep a group slab for this round: clear the per-slot bits the mark scan would have cleared, so
 * the next round starts from a clean slab, and move the sweep cursor past the whole block. */
static void extc_rc_groupHoldSlab(ExtcRcRegion *r, ExtcRcSlab *sl) {
    ExtcRcSlab *nx = sl->next;
    if (sl->nMark) {
        memset(sl->mark, 0, (size_t)sl->nwords * sizeof(uint64_t));
        sl->nMark = 0;
    }
    sl->swEpoch = r->swId;
    r->swSlab = nx;
    r->swWord = 0;
    extc_rc_groupSlabSweptSkip++;
}

/* Reset a dead group slab in one decision: the same accounting the whole-slab reset does, plus
 * giving the block back to its size class and dropping it from the container. */
static void extc_rc_groupResetSlab(ExtcRcRegion *r, ExtcRcGroup *g, ExtcRcSlab *sl) {
    ExtcRcSlab *nx = sl->next;
    size_t live = (size_t)sl->nLive;
#if EXTC_RC_TRACE
    extc_rc_trMgtCur -= (long long)live * (long long)sl->ss;
#endif
    r->bytes -= (int64_t)live * (int64_t)sl->ss;
    r->freedSlots += (int64_t)live;
    r->swFreed += (int64_t)live;
    sl->bump = 0;
    sl->freelist = -1;
    memset(sl->occ, 0, (size_t)sl->nwords * sizeof(uint64_t));
    memset(sl->mark, 0, (size_t)sl->nwords * sizeof(uint64_t));
    if (sl->wmark) memset(sl->wmark, 0, (size_t)sl->nslots * (size_t)sl->wmW * sizeof(uint64_t));
#if EXTC_RC_WEAK
    if (sl->ver) {
        uint32_t _wi;
        for (_wi = 0; _wi < sl->nslots; _wi++) sl->ver[_wi]++;
    }
#endif
    sl->nLive = 0;
    sl->nMark = 0;
    sl->nfree = 0;
    extc_rc_groupUnlinkSlab(g, sl);
    sl->gidx = 0;
    extc_rc_groupSlabDrops++;
    extc_rc_groupSlabBulk++;
    if (!g->slabs) g->releaseRound = (int64_t)r->swId;
    if (!sl->avail) extc_rc_classPush(r, sl);
    sl->swEpoch = r->swId;
    r->swSlab = nx;
    r->swWord = 0;
}

/* Sweep-side decision for a slab that starts a container block. Returns 1 when the block was
 * decided here (kept whole or freed whole) and the word-by-word path must not see it. */
static int extc_rc_groupSlabStart(ExtcRcRegion *r) {
    ExtcRcSlab *sl = r->swSlab;
    ExtcRcGroup *g;
    int32_t gi;
    if (!sl || sl->gidx == 0) return 0;
    gi = sl->gidx - 1;
    if (gi < 0 || (size_t)gi >= extc_rc_groupN) {
        sl->gidx = 0;
        return 0;
    }
    g = &extc_rc_groups[gi];
#if EXTC_RC_GROUP_MODE >= 4
    if (g->sealed && !g->broken && g->region == r && (int64_t)r->swId > g->sealRound) {
        if (g->markRound == (int64_t)r->swId) {
            extc_rc_groupHoldSlab(r, sl);
            return 1;
        }
        if (!extc_rc_groupSlabQuiet(sl)) {
            extc_rc_groupSlabHeld++;
            extc_rc_groupHoldSlab(r, sl);
            return 1;
        }
        extc_rc_groupResetSlab(r, g, sl);
        return 1;
    }
#endif
    if (sl->nLive == 0 && extc_rc_groupSlabQuiet(sl)) {
        extc_rc_groupUnlinkSlab(g, sl);
        sl->gidx = 0;
        extc_rc_groupSlabDrops++;
        if (!g->slabs) g->releaseRound = (int64_t)r->swId;
        return 0;
    }
    return 0;
}

/* Store guard of the container arms: a sealed group is covered as a unit, so its members may only
 * be pointed inside the group. Refusing before the write lands keeps every round consistent: no
 * half-switched group, no rollback of an in-flight mark. */
static void extc_rc_groupStrictStore(void **slot, void *v) {
    ExtcRcSlab *sl;
    ExtcRcGroup *g;
    int32_t gi;
    if (!slot) return;
    sl = extc_rc_slabOfInterior((void *)slot);
    if (!sl || sl->gidx == 0) return;
    gi = sl->gidx - 1;
    if (gi < 0 || (size_t)gi >= extc_rc_groupN) return;
    g = &extc_rc_groups[gi];
    if (!g->sealed || g->broken) return;
    extc_rc_groupStores++;
    if (!v) {
        extc_rc_groupRejects++;
        extc_rc_oops("cannot clear a reference of a sealed group: the certificate keeps the whole group alive");
    }
    {
        ExtcRcSlab *sv = extc_rc_slabOfInterior(v);
        if (!sv || sv->gidx != sl->gidx) {
            extc_rc_groupRejects++;
            extc_rc_oops("cannot point a sealed group at an object outside it");
        }
    }
}

static void extc_rc_groupContainerDump(void) {
    size_t i;
    int64_t blocks = 0;
    for (i = 0; i < extc_rc_groupN; i++) blocks += extc_rc_groups[i].nslabs;
    fprintf(stderr, "[group3] mode=%d slabs=%lld live_slabs=%lld peak_live_slabs=%lld drops=%lld epoch_marks=%lld skip_mark=%lld skip_sweep=%lld bulk=%lld held=%lld lookups=%lld hits=%lld rejects=%lld container_bytes=%lld\n",
            (int)EXTC_RC_GROUP_MODE, extc_rc_groupSlabN, extc_rc_groupMemSlabs, extc_rc_groupMemPeak,
            extc_rc_groupSlabDrops, extc_rc_groupEpochMarks, extc_rc_groupSlabSkips, extc_rc_groupSlabSweptSkip,
            extc_rc_groupSlabBulk, extc_rc_groupSlabHeld, extc_rc_groupSlabLookups, extc_rc_groupSlabHits,
            extc_rc_groupRejects, (long long)blocks * (long long)EXTC_RC_SLAB_SIZE);
    for (i = 0; i < extc_rc_groupN; i++) {
        ExtcRcGroup *g = &extc_rc_groups[i];
        if (!g->sealed && !g->slabs) continue;
        fprintf(stderr, "[grp3] gid=%lld slabs=%d mark_rounds=%lld mark_round=%lld live_bytes=%lld release_round=%lld\n",
                (long long)g->gid, (int)g->nslabs, (long long)g->markRounds, (long long)g->markRound,
                (long long)g->liveBytes, (long long)g->releaseRound);
    }
}

#endif
