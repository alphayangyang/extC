/* MIR T2 adapter. The classic collector owns every slab, mark cursor and
 * incoming edge. A suspended caller contributes addresses, never stale values. */
struct GcRegion {
    ExtcRcRegion *rc;
    int64_t deadline; /* cumulative slot bytes, zero when no start is pending */
#ifdef EXTC_MIR_GC_STATS
    size_t deferred, boundary, forced;
#endif
};

#if !EXTC_RC_SWEEP_FREE
/* Root slots in the current expression may be block temporaries. Consume
 * those before returning to the mutator. Only compiler-certified storage
 * and published caller frames may survive a poll. */
#ifndef EXTC_MIR_SEED_BUDGET
#define EXTC_MIR_SEED_BUDGET 64
#endif
#if EXTC_MIR_SEED_BUDGET < 1
#error "root seed budget must be positive"
#endif

static inline void gc_seed_value(ExtcRcRegion *r, void *v) {
    if (!v || !extc_rc_owns(v)) return;
#if EXTC_RC_REGCLS
    if (r->cls == EXTC_RC_REGCLS_NOSCAN) {
        extc_rc_markBlackInPlace(r, v);
        return;
    }
#endif
    extc_rc_markPush(r, v);
}

#ifdef EXTC_MIR_DEFER_SEEDS
static inline void gc_seed_charge(ExtcRcRegion *r, size_t used) {
    r->markWork += used;
#ifdef EXTC_MIR_GC_STATS
    r->seedWork += used;
    ++r->seedSlices;
    if (used > r->seedPeak) r->seedPeak = used;
#endif
}

#endif

static void gc_seed_current(ExtcRcRegion *r, GcRoots roots) {
    size_t used = 0;
#ifdef EXTC_MIR_WIDE_SEEDS
    /* The compiler supplies a contiguous suffix of stable addresses. */
    roots.count -= roots.wideCount;
    r->wideCount = roots.wideCount;
#ifdef EXTC_MIR_RETAIN_ROOTS
    r->wideKeeper = roots.keeper;
    if (r->wideKeeper) ++*r->wideKeeper;
#endif
    if (roots.wideCount)
        memcpy(r->wideRoots, roots.slots + roots.count, roots.wideCount * sizeof(GcRoot));
#endif
    for (size_t k = 0; k < roots.count; ++k) {
        GcRoot slot = roots.slots[k];
        size_t width;
        for (size_t j = 0;;) {
            gc_seed_value(r, gc_root_at(slot, j, &width));
            ++used;
            if (++j == width) break;
        }
    }
    r->markWork += used;
#ifdef EXTC_MIR_GC_STATS
    r->seedWork += used;
    if (used > r->eagerPeak) r->eagerPeak = used;
#endif
}

#ifdef EXTC_MIR_FRAME_SEEDS
/* Stop exactly at the frame boundary. Pop must not pull in any older
 * frame. Even a forwarded empty frame consumes one unit of work. */
static size_t gc_frame_slice(ExtcRcRegion *r, size_t budget) {
    GcFrame *frame = r->rootFrame;
    size_t used = 0;
    while (r->rootIndex < frame->roots.count && used < budget) {
        GcRoot slot = frame->roots.slots[r->rootIndex];
        size_t width;
        gc_seed_value(r, gc_root_at(slot, r->rootOffset, &width));
        ++used;
        if (++r->rootOffset == width) {
            ++r->rootIndex;
            r->rootOffset = 0;
        }
    }
    if (r->rootIndex == frame->roots.count) {
        r->rootFrame = frame->prev;
        r->rootIndex = 0;
    }
    return used ? used : 1;
}

static void gc_leave_frame(Arena *home, GcFrame *frame) {
    if (!home->gc) return;
    ExtcRcRegion *r = home->gc->rc;
    while (r->rootFrame == frame) {
#ifdef EXTC_MIR_FRAME_TAILS
        /* The ordinary prefix may point into the call expression. Only the
         * certified suffix can be handed off, including a partial first slot. */
        GcRoots roots = frame->roots;
        if (r->rootIndex >= roots.count - roots.wideCount && r->rootIndex < roots.count) {
            size_t count = roots.count - r->rootIndex;
            if (count > (SIZE_MAX - sizeof(GcTail)) / sizeof(GcRoot))
                trap_text("<mir-gc>", 0, "root tail too large");
            GcTail *t = extc_owned(1, sizeof *t + count * sizeof(GcRoot), false);
            if (!t) trap_text("<mir-gc>", 0, "root tail allocation failed");
            t->index = 0;
            t->count = count;
            t->offset = r->rootOffset;
            memcpy(t->slots, roots.slots + r->rootIndex, count * sizeof(GcRoot));
#ifdef EXTC_MIR_RETAIN_ROOTS
            t->keeper = roots.keeper;
            if (t->keeper) ++*t->keeper;
#endif
            t->next = r->tails;
            r->tails = t;
            r->rootIndex = r->rootOffset = 0;
            r->rootFrame = frame->prev;
            break;
        }
#endif
        gc_seed_charge(r, gc_frame_slice(r, EXTC_MIR_SEED_BUDGET));
#ifdef EXTC_MIR_GC_STATS
        ++r->popSlices;
#endif
    }
}
#endif

#ifdef EXTC_MIR_DEFER_SEEDS
static size_t gc_seed_slice(ExtcRcRegion *r, size_t budget) {
    if (budget > EXTC_MIR_SEED_BUDGET) budget = EXTC_MIR_SEED_BUDGET;
#if EXTC_RC_WORK_BUDGET > 0
    if (budget > EXTC_RC_WORK_BUDGET) budget = EXTC_RC_WORK_BUDGET;
#endif
    size_t used = 0;
#ifdef EXTC_MIR_WIDE_SEEDS
    while (r->wideCount && used < budget) {
        size_t width;
        size_t n = gc_wide_seed(r, r->wideRoots[r->wideCount - 1], r->wideOffset,
                                budget - used, &width);
        used += n;
        r->wideOffset += n;
        if (r->wideOffset == width) {
            --r->wideCount;
            r->wideOffset = 0;
#ifdef EXTC_MIR_RETAIN_ROOTS
            if (!r->wideCount) {
                gc_keeper_drop(r->wideKeeper);
                r->wideKeeper = NULL;
            }
#endif
        }
    }
#endif
#ifdef EXTC_MIR_FRAME_SEEDS
#ifdef EXTC_MIR_FRAME_TAILS
    while (r->tails && used < budget) {
        GcTail *t = r->tails;
        size_t width;
        size_t n = gc_wide_seed(r, t->slots[t->index], t->offset, budget - used, &width);
        used += n;
        t->offset += n;
        if (t->offset == width) {
            t->offset = 0;
            if (++t->index == t->count) gc_tail_drop(&r->tails);
        }
    }
#endif
    while (r->rootFrame && used < budget)
        used += gc_frame_slice(r, budget - used);
#endif
#ifdef EXTC_MIR_PIN_SEEDS
    if (r->pinNext < r->pinEnd && used < budget) {
        extc_rc_pinLockAcq();
        while (r->pinNext < r->pinEnd && used < budget) {
            ExtcRcPin *p = &extc_rc_pins[r->pinNext++];
            if (p->rg == r) gc_seed_value(r, p->v);
            ++used;
        }
        extc_rc_pinUnlock();
    }
#endif
    if (used) gc_seed_charge(r, used);
    return used;
}
#endif

/* A start can wait only after measuring a live set. Never borrow from
 * the reserve of an explicit wall. A zero cap restores immediate polling. */
#ifndef EXTC_MIR_GC_DEFER_BYTES
#define EXTC_MIR_GC_DEFER_BYTES (8 * 1024 * 1024)
#endif
#if EXTC_MIR_GC_DEFER_BYTES < 0 || EXTC_MIR_GC_DEFER_BYTES > INT64_MAX
#error "invalid GC deferral budget"
#endif
static bool gc_try_defer(GcRegion *g, int64_t slot) {
    ExtcRcRegion *r = g->rc;
    if (!r->sweeps || r->live <= 0 || extc_rc_mmax > 0 || extc_rc_pressure(r)) return false;
    int64_t wall = extc_rc_mmaxEff(r);
    int64_t room = wall - wall / 8 - r->bytes;
    if (room > r->live) room = r->live;
    if (room > EXTC_MIR_GC_DEFER_BYTES) room = EXTC_MIR_GC_DEFER_BYTES;
    if (room < slot || room > INT64_MAX - r->allocBytes) return false;
    g->deadline = r->allocBytes + room;
#ifdef EXTC_MIR_GC_STATS
    ++g->deferred;
#endif
    return true;
}

/* A pending request never renews itself. There is no sweep between
 * scheduling and starting, so occupied and cumulative bytes grow together.
 * extc_rc_alloc alone advances active rounds. */
static inline int gc_due(Arena *home, size_t size) {
    GcRegion *g = home->gc;
    ExtcRcRegion *r = g->rc;
    int64_t slot = (int64_t)extc_rc_slotSize(size);
    if (g->deadline)
        return !home->caller || slot > g->deadline - r->allocBytes;
    if (!extc_rc_shouldSweep(r) || r->marking || r->sweeping) return 0;
    return !home->caller || !gc_try_defer(g, slot);
}

/* Below threshold, with no scheduled start, gc_due cannot request a new
 * root snapshot. A direct call with one possible poll needs no frame.
 * An existing round keeps its original cursor and receives its usual
 * allocation assist. First use and deferred boundaries publish normally. */
static inline GC_OPTIONAL bool gc_needs_frame(const Arena *home) {
    const GcRegion *g = home->gc;
    return !g || g->deadline || g->rc->bytes > g->rc->thr;
}

/* Give the C optimizer a small, constant-size specialization of the real
 * allocator. A miss has no effects: the caller checks gc_due and polls
 * before issuing the same request through the out-of-line copy. Never
 * duplicate the slot/ledger updates or skip an active round's assist. */
static inline GC_OPTIONAL __attribute__((always_inline))
void *gc_try_alloc(Arena *home, size_t n, const ExtcRcType *td) {
#if EXTC_RC_ALLOC_INLINE && !EXTC_RC_LAZY_FREE && !EXTC_RC_GROUP && EXTC_RC_ROUND_CAP_ENFORCE
    if (gc_needs_frame(home)) return NULL;
    ExtcRcRegion *r = home->gc->rc;
    size_t ss = extc_rc_slotSize(n);
    size_t ac = ss / 8;
    if (ac >= sizeof r->allocHot / sizeof *r->allocHot || !r->part ||
        r->noSweep || r->sweeping || r->marking ||
        ss > (uint64_t)(INT64_MAX - r->allocBytes) ||
        ss > (uint64_t)(r->roundAdmLimit - r->allocBytes)) return NULL;
    ExtcRcSlab *s = r->allocHot[ac];
    if (!s || (s->freelist < 0 && s->bump >= s->nslots) ||
        (td && td != s->lastTd)) return NULL;
    return extc_rc_alloc(r, n, td);
#else
    (void)home; (void)n; (void)td;
    return NULL;
#endif
}

static GC_OPTIONAL __attribute__((noinline))
void *gc_cold_alloc(ExtcRcRegion *r, size_t n, const ExtcRcType *td) {
    return extc_rc_alloc(r, n, td);
}

static void gc_poll(Arena *home, GcRoots roots, bool boundary) {
    ExtcRcRegion *r = home->gc->rc;
#ifdef EXTC_MIR_GC_STATS
    if (boundary) ++home->gc->boundary;
    else if (home->gc->deadline) ++home->gc->forced;
#else
    (void)boundary;
#endif
    home->gc->deadline = 0;
    if (r->marking || r->sweeping || !extc_rc_shouldSweep(r) || !extc_rc_roundOk(r)) {
        extc_rc_maybeCollect(r, NULL, 0);
        return;
    }
    extc_rc_begin(r, NULL, 0);
    gc_seed_current(r, roots);
#ifdef EXTC_MIR_FRAME_SEEDS
    r->rootFrame = home->caller;
#endif
    extc_rc_timedStep(r, NULL, 0);
}

/* gc_push has just published the current frame, including live arguments.
 * A returned value may not yet have a named root immediately after a call.
 * Settle before the next call instead, once per distinct pending home. */
static inline GC_OPTIONAL void gc_boundary(Arena **homes, size_t n) {
    for (size_t k = 0; k < n; ++k) {
        Arena *a = homes[k];
        if (a->gc && a->gc->deadline) gc_poll(a, (GcRoots){0}, true);
    }
}

#endif

/* Trap cleanup runs after the Arena's stack frame is gone. Only the
 * independently owned handle can be retained by the activation registry. */
static void gc_dispose(void *handle) {
    ExtcRcRegion *r = ((GcRegion *)handle)->rc;
    /* On trap, extc_discard owns every linked allocation independently.
     * Their order is unspecified, so never follow a retained pointer. */
#ifdef EXTC_MIR_RETAIN_ROOTS
    r->wideKeeper = NULL;
#endif
#ifdef EXTC_MIR_FRAME_TAILS
    r->tails = NULL;
#endif
    extc_rc_regionFree(r);
}

/* regionFree has already invalidated ownership, retired pins and bumped
 * the shade generation. Only reclaim an entire, isolated bump-only arena
 * with no pending unlink work. Leave all other drops to the normal drain. */
static inline ExtcRcRegion *gc_fresh_region(size_t size) {
#if EXTC_RC_RECYCLE_SLAB && EXTC_RC_FREE_DEFER && EXTC_RC_NOCOUNT && !EXTC_RC_WEAK && !EXTC_RC_GROUP
    ExtcRcRegion *r = extc_rc_cqHead;
    if (r && r == extc_rc_cqTail && !extc_rc_fqHead && !extc_rc_bdHead &&
        r->dead && r->rid == -1 && r->part && !r->foreign && !r->seedAny && !r->noSweep &&
        !r->mstk && !r->scale && !r->markStartAlloc && !r->sweeps && !r->swId && size) {
        ExtcRcSlab *s = r->slabs;
        if (s && !s->next && !s->big && !s->wmark && !s->rscnt &&
            s->ss == extc_rc_slotSize(size) && s->bump <= 64 && s->bump == s->nLive &&
            !s->nMark && r->allocBytes == (int64_t)(s->ss * s->bump)) {
            extc_rc_cqHead = extc_rc_cqTail = NULL;
            --extc_rc_cqN;
            /* No holes or previous rounds. All issued slots fit in word
             * zero. alloc writes tid and clears payload on every issue.
             * The descriptor table contains only static MIR constants. */
            s->occ[0] = 0;
            s->nLive = s->bump = 0;
            r->bytes = r->allocBytes = 0;
            r->owe = r->part = 0;
            r->dead = 0;
            return r;
        }
    }
#else
    (void)size;
#endif
    return extc_rc_regionNew(-1);
}

static inline ExtcRcRegion *gc_region_for(Arena *home, size_t size) {
    if (!home->gc) {
        GcRegion *g;
#ifdef EXTC_MIR_HANDLE_CACHE
        if (extc_storage && extc_storage->gcSpare) {
            g = extc_storage->gcSpare;
            extc_storage->gcSpare = NULL;
            *g = (GcRegion){0};
        } else
#endif
        {
            g = extc_owned(1, sizeof *g, true);
            if (!g) trap_text("<mir-gc>", 0, "region handle allocation failed");
        }
        g->rc = gc_fresh_region(size);
        extc_on_discard(g, gc_dispose);
#if EXTC_RC_SWEEP_FREE
        /* Reserve the proven maximum before the first counted assignment.
         * No growing work list or fallible allocation on the release path. */
        g->rc->cstk = extc_rt_malloc(2 * GC_HOLDER_BOUND * sizeof(void *));
        if (!g->rc->cstk) trap_text("<mir-gc>", 0, "cascade allocation failed");
        g->rc->cscap = GC_HOLDER_BOUND;
#endif
        home->gc = g;
    }
    return home->gc->rc;
}

static inline GC_OPTIONAL ExtcRcRegion *gc_region(Arena *home) {
    return gc_region_for(home, 0);
}

#if !EXTC_RC_SWEEP_FREE
/* Clearing a managed local can disconnect a previously live graph.
 * Cancel only the adaptive backoff after fruitless sweeps. Keep the
 * ordinary threshold, wall and allocation-credit checks; never collect
 * from a store, or change an in-flight round. */
static inline GC_OPTIONAL void gc_root_detach(const void *old) {
    ExtcRcSlab *s = old ? extc_rc_ownSlab((void *)old) : NULL;
    if (!s) return;
    ExtcRcRegion *r = s->region;
    if (r->scale > 1 && !r->marking && !r->sweeping) {
        r->scale = 0;
        extc_rc_thrUpd(r);
    }
}

/* The typed assignment follows all leaf barriers. Within one region the
 * two shades are sufficient and the old value is already available typed.
 * Registration across regions needs the actual slot address for wmark. */
static inline GC_OPTIONAL void gc_store(const void *owner, void *field,
                                       const void *old, const void *value) {
    if (GC_CROSS) {
        /* Account now, commit once with the typed assignment or memmove.
         * Neither source nor destination may change during a bulk prepass. */
        extc_rc_updateEdge((void **)field, (void *)value, (void *)owner, 0);
    } else {
        extc_rc_shade((void *)old);
        extc_rc_shade((void *)value);
    }
}
#endif
#undef GC_OPTIONAL

static void gc_drop(GcRegion *g) {
    if (!g) return;
#ifdef EXTC_MIR_GC_STATS
    ExtcRcRegion *r = g->rc;
    fprintf(stderr, "[mir-rc] rounds=%zu freed=%zu allocated_bytes=%lld cap_bytes=%lld"
                    " deferred=%zu boundary=%zu forced=%zu eager_peak=%zu seed_work=%llu seed_slices=%zu seed_peak=%zu pop_slices=%zu"
#ifdef EXTC_RC_SEGMENT_UNLINK
                    " unlink_yields=%zu"
#endif
                    "\n",
            r->sweeps, r->freedSlots, (long long)r->allocBytes, (long long)r->capBytes,
            g->deferred, g->boundary, g->forced, r->eagerPeak, r->seedWork, r->seedSlices, r->seedPeak, r->popSlices
#ifdef EXTC_RC_SEGMENT_UNLINK
            , r->unlinkYields
#endif
            );
#endif
    extc_rc_regionFree(g->rc);
#ifdef EXTC_MIR_HANDLE_CACHE
    /* Cache the empty wrapper only. The collector has already retired the
     * region. A trap must never dispose it a second time. A new owner
     * reinstalls gc_dispose after gc_fresh_region succeeds. */
    if (extc_storage && !extc_storage->gcSpare) {
        extc_on_discard(g, NULL);
        g->rc = NULL;
        extc_storage->gcSpare = g;
        return;
    }
#endif
    extc_disown(g);
}

/* Published registries have lock-free readers. Only the final host
 * invocation can retire table storage, after all its slabs are gone.
 * Serialize entry with that transition, including reentrant hosts. */
static size_t gc_invocations;

static void gc_start(void) {
    extc_rc_regLockAcq();
    ++gc_invocations;
    extc_rc_regUnlock();
}

static void gc_retire_tables(ExtcRcReg **current, ExtcRcReg *initial) {
    ExtcRcReg *table = *current;
    *current = initial;
    while (table != initial) {
        ExtcRcReg *previous = table->previous;
        extc_rt_free(table->tab);
        extc_rt_free(table);
        table = previous;
    }
}

/* Only the program boundary may drain without a per-step budget. */
static void gc_shutdown(void) {
    extc_rc_freeQueueDrainAll();
    extc_rc_regLockAcq();
    if (!--gc_invocations && !extc_rc_ownCur->n && !extc_rc_bigCur->n) {
        extc_rc_ownMirTab = NULL;
        extc_rc_ownMirCap = 0;
        gc_retire_tables(&extc_rc_ownCur, &extc_rc_ownReg0);
        gc_retire_tables(&extc_rc_bigCur, &extc_rc_bigReg0);
        if (!extc_rc_pinN) {
            extc_rt_free(extc_rc_pins);
            extc_rc_pins = NULL;
            extc_rc_pinCap = 0;
        }
    }
    extc_rc_regUnlock();
#ifdef EXTC_MIR_GC_STATS
    fprintf(stderr, "[mir-rc-end] links=%lld unlinks=%lld\n",
            (long long)extc_rc_rsIncN, (long long)extc_rc_rsDecN);
#endif
}
