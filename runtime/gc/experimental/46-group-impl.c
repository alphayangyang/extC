
/* ---- Grouped T2 prototype: certificate, marking, and the external API [rt:group] ----
 *
 * This section sits after the mark stack and the slab-interior lookup it uses, and before the
 * marking section that calls it. Index 0 is a valid group, so "not a member" is -1 everywhere;
 * every probe is bounded and a full table is counted, never waited on.
 */
#if EXTC_RC_GROUP_MODE > 0

static void extc_rc_groupOom(void) {
    extc_rc_oops("group metadata allocation failed");
}

static int32_t extc_rc_groupIndexOf(ExtcRcGroup *g) {
    return (int32_t)(g - extc_rc_groups);
}

static ExtcRcGroup *extc_rc_groupOf(int64_t gid) {
    size_t i;
    ExtcRcGroup *g = (ExtcRcGroup *)0;
    for (i = 0; i < extc_rc_groupN; i++) {
        if (extc_rc_groups[i].gid == gid) g = &extc_rc_groups[i];
    }
    return g;
}

/* Mark every live member of the sealed group black this round. Returns 1 when the whole
 * group is covered and the caller may skip scanning the pushed object. When a member is no
 * longer a live slot in this region the certificate is dropped and every member is pushed for
 * object-level scanning instead, so this round still sees every reference. */
__attribute__((unused)) static void extc_rc_groupAlive(ExtcRcRegion *r, ExtcRcGroup *g) {
    int64_t rid = (int64_t)r->swId + 1;
    int ok = 1;
    int mark = 0;
    size_t i;
    if (g->aliveRound != rid) {
        for (i = 0; i < g->n; i++) {
            void *m = g->mem[i];
            ExtcRcSlab *s = extc_rc_ownSlabMark(m);
            if (!s || s->region != r) {
                ok = 0;
            } else {
                size_t off = extc_rc_offOf(s, m);
                size_t k = extc_rc_slotOfOff(s, off);
                if (k >= s->nslots || k * s->ss != off) ok = 0;
                else if ((s->occ[extc_rc_word(k)] & extc_rc_bit(k)) == 0) ok = 0;
            }
        }
        if (ok) {
            g->aliveRound = rid;
            mark = 1;
        } else {
            g->broken = 1;
            extc_rc_groupBreaks++;
        }
    }
    if (mark) {
        for (i = 0; i < g->n; i++) {
            void *m = g->mem[i];
            ExtcRcSlab *s = extc_rc_ownSlabMark(m);
            size_t k = extc_rc_slotOfOff(s, extc_rc_offOf(s, m));
            size_t w = extc_rc_word(k);
            if ((s->mark[w] & extc_rc_bit(k)) == 0) {
                s->mark[w] |= extc_rc_bit(k);
                s->nMark++;
                r->markedBytes += (int64_t)s->ss;
                g->bits++;
                extc_rc_groupBits++;
            }
        }
        /* Object-level cross-check: every reference of every member must already be marked
         * this round (or be null). A miss means the certificate skipped a field whose target
         * only object-level scanning would have found, and the run must not stay silent. */
#if EXTC_RC_GROUP_VERIFY
        for (i = 0; i < g->n; i++) {
            void *m = g->mem[i];
            ExtcRcSlab *sm = extc_rc_ownSlabMark(m);
            const ExtcRcType *tdv = extc_rc_typeOf(sm, extc_rc_slotOfOff(sm, extc_rc_offOf(sm, m)));
            size_t f;
            for (f = 0; tdv && f < tdv->nptr; f++) {
                void *v = *(void **)((char *)m + tdv->off[f]);
                ExtcRcSlab *sv = v ? extc_rc_ownSlabMark(v) : (ExtcRcSlab *)0;
                if (sv) {
                    size_t kv = extc_rc_slotOfOff(sv, extc_rc_offOf(sv, v));
                    if ((sv->mark[extc_rc_word(kv)] & extc_rc_bit(kv)) == 0) {
                        extc_rc_groupVerifyFails++;
                        fprintf(stderr, " [groupverify] gid=%lld member=%p target=%p unmarked\n", (long long)g->gid, m, v);
                    }
                }
            }
        }
#endif
    } else {
        for (i = 0; i < g->n; i++) extc_rc_markPush(r, g->mem[i]);
    }
}

/* Seal validation: every member is a live slot start in one region, its first reference
 * field is the ring link (offset 0), the ring visits exactly n members and returns to the
 * start, and every non-null reference of every member points inside the group. */
__attribute__((unused)) static int extc_rc_groupSealCheck(ExtcRcGroup *g) {
    int ok = 1;
    ExtcRcRegion *reg = (ExtcRcRegion *)0;
    size_t i, j;
    if (g->n == 0) ok = 0;
    if (ok) {
        ExtcRcSlab *s0 = extc_rc_ownSlabMark(g->mem[0]);
        if (!s0) ok = 0;
        else reg = s0->region;
    }
    if (ok) g->region = reg;
    for (i = 0; ok && i < g->n; i++) {
        void *m = g->mem[i];
        ExtcRcSlab *s = extc_rc_ownSlabMark(m);
        const ExtcRcType *td = (const ExtcRcType *)0;
        if (!s || s->region != g->region) {
            ok = 0;
        } else {
            size_t off = extc_rc_offOf(s, m);
            size_t k = extc_rc_slotOfOff(s, off);
            if (k >= s->nslots || k * s->ss != off) ok = 0;
            else if ((s->occ[extc_rc_word(k)] & extc_rc_bit(k)) == 0) ok = 0;
            else {
                td = extc_rc_typeOf(s, k);
                if (!td || td->stride || td->nptr == 0 || td->off[0] != 0) ok = 0;   /* a repeated descriptor is a block, not a member */
            }
        }
        for (j = 0; ok && j < td->nptr; j++) {
            void *v = *(void **)((char *)m + td->off[j]);
            if (v) {
                int32_t gi = extc_rc_groupFind(v);
                if (gi < 0 || &extc_rc_groups[gi] != g) ok = 0;
            }
        }
    }
    if (ok) {
        void *cur = g->mem[0];
        size_t seen = 0;
        while (seen < g->n) {
            int32_t gi = extc_rc_groupFind(cur);
            void *nxt;
            if (gi < 0 || &extc_rc_groups[gi] != g) {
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
        }
        if (cur != g->mem[0] || seen != g->n) ok = 0;
    }
    if (ok) {
        g->sealed = 1;
        g->aliveRound = -1;
    }
    return ok;
}

/* Declared membership: the allocations that follow belong to group gid until the seal. */
void extc_rc_groupOpen(int64_t gid) {
    ExtcRcGroup *g = extc_rc_groupOf(gid);
    if (!g) {
        if (extc_rc_groupN < EXTC_RC_GROUP_MAX) {
            g = &extc_rc_groups[extc_rc_groupN];
            extc_rc_groupN++;
            g->gid = gid;
            g->mem = (void **)0;
            g->n = 0;
            g->cap = 0;
            g->region = (ExtcRcRegion *)0;
            g->sealRound = 0;
            g->aliveRound = -1;
            g->bits = 0;
            g->sealed = 0;
            g->broken = 0;
        } else {
            extc_rc_groupLost++;
        }
    }
    if (g) {
        g->n = 0;
        g->sealed = 0;
        g->broken = 0;
        g->aliveRound = -1;
        g->bits = 0;
        extc_rc_groupOpenIdx = (long long)extc_rc_groupIndexOf(g);
    } else {
        extc_rc_groupOpenIdx = -1;
    }
}

/* Declared end of construction: check count and shape, stamp the round the certificate may
 * first be used in. Returns 1 on success, 0 when the declaration does not match the objects. */
int64_t extc_rc_groupSeal(int64_t gid, int64_t count) {
    ExtcRcGroup *g = extc_rc_groupOf(gid);
    int ok = 0;
    if (g && count > 0 && g->n == (size_t)count) {
#if EXTC_RC_GROUP_MODE >= 3
        ok = extc_rc_groupSealContainer(g);   /* the container itself is the certificate */
#else
        ok = extc_rc_groupSealCheck(g);
#endif
    }
    if (g && ok) {
        if (g->region->marking) g->sealRound = (int64_t)g->region->swId + 1;
        else g->sealRound = (int64_t)g->region->swId;
    }
    if (g && !ok) {
        g->broken = 1;
        extc_rc_groupBreaks++;
    }
    extc_rc_groupOpenIdx = -1;
    return (int64_t)ok;
}

/* Drop a certificate on purpose (negative tests and diagnostics). */
/* Suspend and resume declared membership around allocations that must not join the
 * group being built (the pressure churn in the middle of construction). */
void extc_rc_groupPause(void) {
    extc_rc_groupOpenIdx = -1;
}
void extc_rc_groupResume(int64_t gid) {
    ExtcRcGroup *g = extc_rc_groupOf(gid);
    extc_rc_groupOpenIdx = g ? (long long)extc_rc_groupIndexOf(g) : -1;
}
void extc_rc_groupBreak(int64_t gid) {
    ExtcRcGroup *g = extc_rc_groupOf(gid);
    if (g && !g->broken) {
        g->broken = 1;
        extc_rc_groupBreaks++;
    }
}

/* Member slots still live (allocated and not swept): the object-level cross-check used by the
 * verification runs. Also what "the group died" means: this count reaching 0. */
int64_t extc_rc_groupLive(int64_t gid) {
    ExtcRcGroup *g = extc_rc_groupOf(gid);
    int64_t n = 0;
    size_t i;
    if (g) {
#if EXTC_RC_GROUP_MODE >= 3
        (void)i;
        n = extc_rc_groupContainerLive(g);   /* occupancy of the container, no member walk */
#else
        for (i = 0; i < g->n; i++) {
            ExtcRcSlab *s = extc_rc_ownSlabMark(g->mem[i]);
            if (s) {
                size_t k = extc_rc_slotOfOff(s, extc_rc_offOf(s, g->mem[i]));
                if (k < s->nslots && (s->occ[extc_rc_word(k)] & extc_rc_bit(k)) != 0) n++;
            }
        }
#endif
    }
    return n;
}

/* Member slots whose address has been handed to some other object since the seal. */
int64_t extc_rc_groupReused(int64_t gid) {
    ExtcRcGroup *g = extc_rc_groupOf(gid);
    int64_t n = 0;
    size_t i;
    if (g) {
#if EXTC_RC_GROUP_MODE >= 3
        (void)i;
        /* a container never hands a member address to a stranger: an empty slab leaves the
         * container as a whole block and is not carved again until the block is reset */
        (void)n;
#else
        int32_t gi = extc_rc_groupIndexOf(g);
        for (i = 0; i < g->n; i++) {
            if (extc_rc_groupFind(g->mem[i]) != gi) n++;
        }
#endif
    }
    return n;
}

/* Per-round liveness of every group in one region, for the reuse account: printed after the round
 * closes so the occupancy of each member slot reflects that round's sweep. */
static void extc_rc_groupRoundDump(ExtcRcRegion *r) {
    size_t i;
    for (i = 0; i < extc_rc_groupN; i++) {
        ExtcRcGroup *g = &extc_rc_groups[i];
        if (g->region != r) continue;
        fprintf(stderr, "[grpr] round=%lld gid=%lld live=%lld reused=%lld sealed=%d broken=%d\n",
                (long long)r->swId, (long long)g->gid, (long long)extc_rc_groupLive(g->gid),
                (long long)extc_rc_groupReused(g->gid), (int)g->sealed, (int)g->broken);
    }
}

/* Member slots marked in the round in flight (0 between rounds: the sweep clears the bits). */
int64_t extc_rc_groupMarked(int64_t gid) {
    ExtcRcGroup *g = extc_rc_groupOf(gid);
    int64_t n = 0;
    size_t i;
    if (g) {
#if EXTC_RC_GROUP_MODE >= 3
        (void)i;
        if (g->region && g->markRound == (int64_t)g->region->swId + 1) n = extc_rc_groupContainerLive(g);
#else
        for (i = 0; i < g->n; i++) {
            ExtcRcSlab *s = extc_rc_ownSlabMark(g->mem[i]);
            if (s) {
                size_t k = extc_rc_slotOfOff(s, extc_rc_offOf(s, g->mem[i]));
                if (k < s->nslots && (s->mark[extc_rc_word(k)] & extc_rc_bit(k)) != 0) n++;
            }
        }
#endif
    }
    return n;
}

__attribute__((unused)) static void extc_rc_groupBreakAt(ExtcRcGroup *g) {
    if (!g->broken) {
        g->broken = 1;
        extc_rc_groupBreaks++;
    }
}

/* A member was handed a reference to something outside its group: the certificate would skip
 * the member's fields next round and lose that target, so the group is demoted at the store,
 * before any later marking round can rely on it. The barrier that called us still shades the
 * new value in the round in flight, so nothing is lost in this round either. */
__attribute__((unused)) static void extc_rc_groupCheckStore(ExtcRcGroup *g, void *v) {
    int32_t vg;
    extc_rc_groupStores++;
    if (!g || !g->sealed) {
        /* still under construction: the seal validates every field */
        return;
    }
    vg = v ? extc_rc_groupFind(v) : -1;
    if (v && vg != extc_rc_groupIndexOf(g)) extc_rc_groupBreakAt(g);
}

__attribute__((unused)) static void extc_rc_groupStoreOwned(void *owner, void *v) {
    int32_t gi = owner ? extc_rc_groupFind(owner) : -1;
    if (gi >= 0) extc_rc_groupCheckStore(&extc_rc_groups[gi], v);
}

__attribute__((unused)) static void extc_rc_groupStoreSlot(void **slot, void *v) {
    ExtcRcSlab *s = slot ? extc_rc_slabOfInterior((void *)slot) : (ExtcRcSlab *)0;
    if (s && s->region) {
        size_t off = (size_t)((char *)slot - EXTC_RC_SLAB_DATA(s));
        if (off / s->ss < s->nslots) {
            size_t base = (off / s->ss) * s->ss;
            int32_t gi = extc_rc_groupFind(EXTC_RC_SLAB_DATA(s) + base);
            if (gi >= 0) extc_rc_groupCheckStore(&extc_rc_groups[gi], v);
        }
    }
}

/* Allocation hook: a reused slot leaves its old group *before* the new object exists. Without
 * this, a group could mark a stranger alive and skip scanning its references. Only members of
 * a live group stay in the address map; everything else leaves a tombstone behind. */
__attribute__((unused)) static void extc_rc_groupAlloc(void *p) {
    int32_t gi = extc_rc_groupFind(p);
    if (gi >= 0) {
        ExtcRcGroup *old = &extc_rc_groups[gi];
        if (old->sealed) extc_rc_groupBreakAt(old);
        extc_rc_groupErase(p);
        /* The member list stays: it is what Live and Reused are asked about after the
         * group is gone. Only groupOpen starts a fresh list. */
    }
    if (extc_rc_groupOpenIdx >= 0) {
        ExtcRcGroup *g = &extc_rc_groups[extc_rc_groupOpenIdx];
        size_t i, fresh = 1;
        for (i = 0; i < g->n; i++) {
            if (g->mem[i] == p) fresh = 0;
        }
        if (fresh) {
            if (g->n == g->cap) {
                size_t want = g->cap ? g->cap * 2 : EXTC_RC_GROUP_CAP0;
                void **grown = (void **)extc_rt_realloc(g->mem, want * sizeof(void *));
                if (!grown) extc_rc_groupOom();
                g->mem = grown;
                g->cap = want;
            }
            g->mem[g->n] = p;
            g->n++;
            extc_rc_groupMemberN++;
            extc_rc_groupAllocs++;
            extc_rc_groupSet(p, (int32_t)extc_rc_groupOpenIdx);
        }
    }
}

/* One dispatch from the marker: 1 means the certificate handled this object, so the marker
 * must not push it. Mode 1 only counts the dispatch and still pushes (the metadata arm). */
static int extc_rc_groupPushSkip(ExtcRcRegion *r, void *o) {
#if EXTC_RC_GROUP_MODE >= 3
    /* the container arms decide on the pop side, where the slab is already in hand: no address
     * lookup on the push path at all */
    (void)r;
    (void)o;
    return 0;
#else
    ExtcRcGroup *g = extc_rc_groupForMark(r, o);
    int hit = 0;
    extc_rc_groupLookups++;
    if (g) {
        extc_rc_groupHits++;
#if EXTC_RC_GROUP_MODE >= 2
        extc_rc_groupSkips++;
        extc_rc_groupAlive(r, g);
        hit = 1;
#endif
    }
    return hit;
#endif
}

static void extc_rc_groupDump(void) {
    long long meta = (long long)(sizeof extc_rc_groupTab + sizeof extc_rc_groups);
    size_t i;
    for (i = 0; i < extc_rc_groupN; i++) meta += (long long)(extc_rc_groups[i].cap * sizeof(void *));
    fprintf(stderr, "[group] mode=%d groups=%lld members=%lld allocs=%lld stores=%lld lookups=%lld hits=%lld skips=%lld bits=%lld breaks=%lld lost=%lld meta=%lld\n",
            (int)EXTC_RC_GROUP_MODE, (long long)extc_rc_groupN, extc_rc_groupMemberN,
            extc_rc_groupAllocs, extc_rc_groupStores, extc_rc_groupLookups, extc_rc_groupHits,
            extc_rc_groupSkips, extc_rc_groupBits, extc_rc_groupBreaks, extc_rc_groupLost, meta);
#if EXTC_RC_GROUP_MODE >= 3
    extc_rc_groupContainerDump();
#endif
    for (i = 0; i < extc_rc_groupN; i++) {
        ExtcRcGroup *g = &extc_rc_groups[i];
        long long lv = 0, ru = 0;
        size_t k2;
#if EXTC_RC_GROUP_MODE >= 3
        (void)k2;
        lv = extc_rc_groupContainerLive(g);   /* the container's occupancy, no member walk */
#else
        for (k2 = 0; k2 < g->n; k2++) {
            ExtcRcSlab *sc = extc_rc_ownSlabMark(g->mem[k2]);
            size_t kk;
            if (!sc) continue;
            kk = extc_rc_slotOfOff(sc, extc_rc_offOf(sc, g->mem[k2]));
            if (kk < sc->nslots && (sc->occ[extc_rc_word(kk)] & extc_rc_bit(kk)) != 0) lv++;
            if (extc_rc_groupFind(g->mem[k2]) != (int32_t)i) ru++;
        }
#endif
        fprintf(stderr, "[grp] gid=%lld live=%lld reused=%lld sealed=%d broken=%d\n",
                (long long)g->gid, lv, ru, (int)g->sealed, (int)g->broken);
    }

}
#else
/* Mode 0: the external names exist as empty definitions, so one workload source compiles
 * against every arm. External linkage keeps them out of the unused-function checks. */
void extc_rc_groupOpen(int64_t gid) {
    (void)gid;
}
int64_t extc_rc_groupSeal(int64_t gid, int64_t count) {
    (void)gid;
    (void)count;
    return 0;
}
void extc_rc_groupBreak(int64_t gid) {
    (void)gid;
}
void extc_rc_groupPause(void) {
}
void extc_rc_groupResume(int64_t gid) {
    (void)gid;
}
int64_t extc_rc_groupLive(int64_t gid) {
    (void)gid;
    return 0;
}
int64_t extc_rc_groupReused(int64_t gid) {
    (void)gid;
    return 0;
}
int64_t extc_rc_groupMarked(int64_t gid) {
    (void)gid;
    return 0;
}
#endif
