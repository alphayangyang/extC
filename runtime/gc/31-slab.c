/* ---- rc slab registry: only slots touched by extc_rc_alloc may be counted/marked [rt:slab] ----
 * Never dereference an unverified base derived from a foreign pointer. Register each slab at creation and
 * remove it before release. The direct-mapped cache fronts a linear-probing table keyed by aligned base.
 * Different bases can probe the same cell.
 *
 * Bump slabs also appear in the registry. Their bump slots have no occupancy bit and fail the slot
 * ownership check. */
/* Parallel safety: the registry is published per **generation**. The write side (slab create/release) is serialized under extc_rc_regLock;
 * readers (ownSlab / ownBig / slabOfInterior) are lock-free -- a reader atomically reads the current-generation pointer once, and the
 * (tab, cap, n) it obtained is always self-consistent. Growth = build a new generation then publish it; **old generations survive all readers** (under parallelism another thread may
 * still be probing it; together, a few generations stay under twice the final table). After a probe misses, compare extc_rc_regSeq: if unchanged
 * the key really is not in the table; if changed, the read saw an old generation or an insert not yet published, so retry (see extc_rc_ownFind).
 * The write-side lock is touched only at slab create/release, never per allocation. */
typedef struct ExtcRcReg {
    ExtcRcSlab **tab;
    size_t cap, n;
#ifdef EXTC_RC_HOST_REGISTRY
    struct ExtcRcReg *previous;   /* retired only when the last MIR invocation leaves */
#endif
} ExtcRcReg;
__attribute__((unused)) static ExtcRcReg extc_rc_ownReg0, extc_rc_bigReg0;      /* generation 0 (static) */
__attribute__((unused)) static ExtcRcReg *extc_rc_ownCur = &extc_rc_ownReg0;    /* current generation: published pointer */
static ExtcRcSlab **extc_rc_ownMirTab;   /* hot-path mirror: the current generation's tab (a hint only; a miss falls back to ownFind) */
static size_t extc_rc_ownMirCap;         /* the current generation's cap; stored with RELEASE and read with ACQUIRE, so seeing the new cap implies seeing the new tab */
__attribute__((unused)) static ExtcRcReg *extc_rc_bigCur = &extc_rc_bigReg0;
__attribute__((unused)) static uint32_t extc_rc_regSeq;   /* incremented on every add/remove/generation change: readers use it to detect retries */
__attribute__((unused)) static int extc_rc_regLock;
__attribute__((unused)) static inline void extc_rc_regLockAcq(void) {
    while (__atomic_exchange_n(&extc_rc_regLock, 1, __ATOMIC_ACQUIRE)) { }
}
__attribute__((unused)) static inline void extc_rc_regUnlock(void) {
    __atomic_store_n(&extc_rc_regLock, 0, __ATOMIC_RELEASE);
}
/* The registry's **hit cache** (direct-mapped, fixed capacity): a cell is a hit when it holds exactly a slab base.
 *
 * Why it exists: `ownSlab` is on the hot path of inc/dec/register/marking, and those shapes have only a
 * few slabs, so every probe recomputes on the same few addresses. The hit cache turns the "common" tier into one array read;
 * misses and collisions always fall back to registry probing, so **the result is word-for-word the same as with no cache** (the cache affects speed only, never the decision).
 *
 * Covers normal slabs only: a huge block's payload is malloc'd separately and located through the huge-block table, unrelated to this.
 * A cell stores the slab pointer itself; deletion clears only a cell that still holds exactly this slab,
 * so a cell overwritten by a later slab never wipes someone else's entry, and no cell keeps a released slab. */
#define EXTC_RC_OWNMAP_BITS 12
#define EXTC_RC_OWNMAP_SIZE (1u << EXTC_RC_OWNMAP_BITS)
__attribute__((unused)) static ExtcRcSlab *extc_rc_ownMap[EXTC_RC_OWNMAP_SIZE];
/* One "last block" cache: `ownMap`'s hit path still hashes and indexes (on real shapes that is the
 * bulk of the cache misses). This reuses the last verified slab by **base equality** -- semantically identical to no cache: a hit still passes
 * slot-boundary validation, and a failed check still falls back to `ownBig`. It must be cleared when a slab is released (see `ownDel`). */
/* Last-block cache: **thread-local**. Parallel workers each have their own slab set; sharing it would let one thread
 * treat another thread's region object as a slab of this thread (a wrong decision across the region boundary). */
static _Thread_local ExtcRcSlab *extc_rc_ownHot;
__attribute__((unused)) static size_t extc_rc_ownHashOf(const void *base) {
    return (size_t)(((uintptr_t)base >> EXTC_RC_SLAB_BITS) * 2654435761u)
           & (EXTC_RC_OWNMAP_SIZE - 1);
}

/* Table key: the base address itself for a normal slab; the payload address (s->data) for a huge block. */
__attribute__((unused)) static const void *extc_rc_ownKeyOf(const ExtcRcSlab *s) {
    return s->big ? (const void *)s->data : (const void *)s;
}
/* Probe start cell: a normal slab's key is SLAB_BITS-aligned, a huge block's key is 16-byte aligned by malloc;
 * the two alignments are shifted accordingly, multiplied by the Knuth constant, and the low log2(cap) bits taken (capacity is a power of two). */
__attribute__((unused)) static size_t extc_rc_ownProbeOf(const void *key, int big, size_t cap) {
    uintptr_t h = big ? ((uintptr_t)key >> 4) : ((uintptr_t)key >> EXTC_RC_SLAB_BITS);
    return (size_t)(h * 2654435761u) & (cap - 1);
}
/* Probe: returns the address of "the cell holding this key" or "the empty cell it should occupy when inserted". Load factor <= 1/2, so a probe
 * always meets an empty cell and never wraps a whole lap. */
__attribute__((unused)) static ExtcRcSlab **extc_rc_ownSlotOf(ExtcRcSlab **tab, size_t cap,
                                                              const void *key, int big) {
    size_t i = extc_rc_ownProbeOf(key, big, cap);
    while (tab[i] && extc_rc_ownKeyOf(tab[i]) != key) i = (i + 1) & (cap - 1);
    return &tab[i];
}
/* Rehash: double the capacity (an empty table starts at 64 / 16) and re-probe the current generation's entries into the new table under the new mask.
 * Old generations are **never freed during growth**: under parallelism another thread may still be probing one (a published pointer read before growth).
 * Publishing is done by the caller under the lock (see ownAdd / ownDel); this only builds the new generation. */
__attribute__((unused)) static ExtcRcReg *extc_rc_ownNextReg(ExtcRcReg *cur, int big) {
    size_t oc = cur->cap, nc = oc ? oc * 2 : (big ? 16u : 64u);
    ExtcRcReg *nr = (ExtcRcReg *)extc_rt_calloc(1, sizeof *nr);
    ExtcRcSlab **nt = (ExtcRcSlab **)extc_rt_calloc(nc, sizeof *nt);
    if (!nr || !nt) extc_rc_oops("slab registry allocation failed");
    for (size_t i = 0; i < oc; i++) {
        if (!cur->tab[i]) continue;
        size_t j = extc_rc_ownProbeOf(extc_rc_ownKeyOf(cur->tab[i]), big, nc);
        while (nt[j]) j = (j + 1) & (nc - 1);
        nt[j] = cur->tab[i];
    }
    nr->tab = nt; nr->cap = nc; nr->n = cur->n;
#ifdef EXTC_RC_HOST_REGISTRY
    nr->previous = cur;
#endif
    return nr;
}
/* Backshift after deletion: linear probing has no tombstones, so deleting a cell means moving the later entries of the probe chain back,
 * otherwise a lookup stops early at the hole. Move condition (Knuth): the entry's start cell is not on the circular
 * run from "hole i to its position j", so a lookup starting from its start cell would still meet i first. */
__attribute__((unused)) static void extc_rc_ownErase(ExtcRcSlab **tab, size_t cap,
                                                     size_t i, int big) {
    size_t j = i;
    for (;;) {
        j = (j + 1) & (cap - 1);
        if (!tab[j]) break;
        size_t h = extc_rc_ownProbeOf(extc_rc_ownKeyOf(tab[j]), big, cap);
        int move = (i <= j) ? (h <= i || h > j) : (h <= i && h > j);
        if (move) { tab[i] = tab[j]; i = j; }
    }
    tab[i] = (ExtcRcSlab *)0;
}

__attribute__((unused)) static void extc_rc_ownAdd(ExtcRcSlab *s) {
    extc_rc_regLockAcq();
    if (s->big) {   /* huge blocks are registered by payload address in the second table */
        ExtcRcReg *rg = extc_rc_bigCur;
        if (!rg->cap || (rg->n + 1) * 2 > rg->cap) {
            rg = extc_rc_ownNextReg(rg, 1);
            __atomic_store_n(&extc_rc_bigCur, rg, __ATOMIC_RELEASE);
        }
        *extc_rc_ownSlotOf(rg->tab, rg->cap, s->data, 1) = s;
        rg->n++;
        __atomic_fetch_add(&extc_rc_regSeq, 1, __ATOMIC_RELEASE);
        extc_rc_regUnlock();
        return;
    }
    ExtcRcReg *rg = extc_rc_ownCur;
    if (!rg->cap || (rg->n + 1) * 2 > rg->cap) {
        rg = extc_rc_ownNextReg(rg, 0);
        __atomic_store_n(&extc_rc_ownCur, rg, __ATOMIC_RELEASE);
        __atomic_store_n(&extc_rc_ownMirTab, rg->tab, __ATOMIC_RELAXED);
        __atomic_store_n(&extc_rc_ownMirCap, rg->cap, __ATOMIC_RELEASE);
    }
    *extc_rc_ownSlotOf(rg->tab, rg->cap, s, 0) = s;
    rg->n++;
    extc_rc_ownMap[extc_rc_ownHashOf(s)] = s;   /* hit cache: overwrites a colliding entry, but does not affect the decision */
    __atomic_fetch_add(&extc_rc_regSeq, 1, __ATOMIC_RELEASE);
    extc_rc_regUnlock();
}

__attribute__((unused)) static void extc_rc_ownDel(ExtcRcSlab *s) {
    extc_rc_regLockAcq();
    if (s->big) {
        ExtcRcReg *rg = extc_rc_bigCur;
        if (rg->cap) {
            ExtcRcSlab **slot = extc_rc_ownSlotOf(rg->tab, rg->cap, s->data, 1);
            if (*slot == s) {
                extc_rc_ownErase(rg->tab, rg->cap, (size_t)(slot - rg->tab), 1);
                rg->n--;
            }
        }
        __atomic_fetch_add(&extc_rc_regSeq, 1, __ATOMIC_RELEASE);
        extc_rc_regUnlock();
        return;
    }
    if (extc_rc_ownHot == s) extc_rc_ownHot = (ExtcRcSlab *)0;
    ExtcRcReg *rg = extc_rc_ownCur;
    if (rg->cap) {
        ExtcRcSlab **slot = extc_rc_ownSlotOf(rg->tab, rg->cap, s, 0);
        if (*slot == s) {
            extc_rc_ownErase(rg->tab, rg->cap, (size_t)(slot - rg->tab), 0);
            rg->n--;
        }
    }
    if (extc_rc_ownMap[extc_rc_ownHashOf(s)] == s)
        extc_rc_ownMap[extc_rc_ownHashOf(s)] = (ExtcRcSlab *)0;
    __atomic_fetch_add(&extc_rc_regSeq, 1, __ATOMIC_RELEASE);
    extc_rc_regUnlock();
}

/* Look up a key in the registry: **lock-free reader**. The write side may be rehashing or inserting, so after a probe misses, check extc_rc_regSeq:
 * unchanged means this is the current generation and the key really is not in the table; changed means the read saw an old generation or an insert not yet published
 * so retry. The (tab, cap) obtained from one published-pointer read is always self-consistent, so a "new table with old capacity" out-of-bounds access cannot happen.
 * After the retry bound, take the lock and check once more: only a few dozen races with the write side ever get there. */
/* Keep the miss and generation-retry path out of the inline registry probe. */
__attribute__((unused, noinline)) static ExtcRcSlab *extc_rc_ownFind(const void *key, int big) {
    for (int tries = 0;; tries++) {
        uint32_t seq = __atomic_load_n(&extc_rc_regSeq, __ATOMIC_ACQUIRE);
        ExtcRcReg *rg = __atomic_load_n(big ? &extc_rc_bigCur : &extc_rc_ownCur, __ATOMIC_ACQUIRE);
        if (rg->cap) {
            ExtcRcSlab *s = *extc_rc_ownSlotOf(rg->tab, rg->cap, key, big);
            if (s) return s;   /* skip:reg-hit */
        }
        if (seq == __atomic_load_n(&extc_rc_regSeq, __ATOMIC_ACQUIRE)) return (ExtcRcSlab *)0;   /* skip:reg-settled */
        if (tries >= 32) break;   /* skip:reg-race */
    }
    extc_rc_regLockAcq();
    ExtcRcReg *rg = __atomic_load_n(big ? &extc_rc_bigCur : &extc_rc_ownCur, __ATOMIC_ACQUIRE);
    ExtcRcSlab *s = rg->cap ? *extc_rc_ownSlotOf(rg->tab, rg->cap, key, big) : (ExtcRcSlab *)0;
    extc_rc_regUnlock();
    return s;
}
/* Hot-path mirror: the current generation's (tab, cap) exposed as two globals. A fast probe then needs only two global reads (same as before the concurrency rework),
 * instead of reading the generation pointer and dereferencing it twice. Publication order is tab before cap (cap stored with RELEASE), readers read cap with ACQUIRE,
 * so "seeing the new cap" always means seeing the new tab; on the old cap both the old and new tab fit (a generation only grows), so no out-of-bounds.
 * The mirror is only a **hint**: a probe miss always falls back to extc_rc_ownFind's seq protocol, and reading a stale one never mistakes "not in the table". */
/* Lock-free fast probe: the hot path comes here first. On a miss, use seq to tell "authoritatively absent" from "the write side just moved"; only the latter calls ownFind. */
__attribute__((unused)) static inline ExtcRcSlab *extc_rc_ownProbeFast(const void *key, int big) {
    if (big) {
        ExtcRcReg *rg = __atomic_load_n(&extc_rc_bigCur, __ATOMIC_ACQUIRE);
        if (!rg->cap) return (ExtcRcSlab *)0;   /* skip:lookup-probe */
        return *extc_rc_ownSlotOf(rg->tab, rg->cap, key, 1);
    }
    /* Hot path: two global reads probe one cell (equivalent to before the concurrency rework).
     * A miss has two causes: really not an rc slot (the common case: an arena pointer in a conservative scan), or the write side just inserted/rehashed and was not seen yet.
     * extc_rc_regSeq distinguishes them: unchanged before and after the probe means the miss is authoritative, return 0 directly (no function call);
     * changed, fall back to extc_rc_ownFind's seq retry protocol. */
    uint32_t s0 = __atomic_load_n(&extc_rc_regSeq, __ATOMIC_ACQUIRE);
    size_t cap = extc_rc_ownMirCap;
    ExtcRcSlab *s = cap ? *extc_rc_ownSlotOf(extc_rc_ownMirTab, cap, key, 0) : (ExtcRcSlab *)0;
    if (s || __atomic_load_n(&extc_rc_regSeq, __ATOMIC_ACQUIRE) == s0) return s;   /* skip:lookup-probe */
    return extc_rc_ownFind(key, 0);
}

/* If this pointer lands in a **registered rc slab** and is exactly a slot head, return that slab, else 0.
 *
 * A normal slab uses its own alignment relation (one bitwise AND + one registry probe), so this path has the same instruction count as
 * without huge blocks; only huge blocks (payload not in an aligned block) fall to exact matching in the second table; they have
 * one slot and accept only the slot head. Both paths accept only slot heads: a pointer into an object always returns 0 (the next soundness obligation). */
__attribute__((unused)) static ExtcRcSlab *extc_rc_ownBig(void *p) {
    ExtcRcReg *rg = __atomic_load_n(&extc_rc_bigCur, __ATOMIC_ACQUIRE);
    if (!rg->cap) return (ExtcRcSlab *)0;   /* skip:lookup-probe */
    /* Same protocol as the normal table's fast probe: read seq, probe a cell, read seq again on a miss -- unchanged means
     * "authoritatively absent" (really not a huge block); changed means the write side just inserted/rehashed, so use ownFind's retry.
     * Without this check, under parallelism a **just-registered** huge block could be treated as "not in the table", hence as outside the region
     * (the conservative direction: retain more, never miss a collection), but that is an accidental behavior difference, not the design. */
    uint32_t s0 = __atomic_load_n(&extc_rc_regSeq, __ATOMIC_ACQUIRE);
    ExtcRcSlab *s = *extc_rc_ownSlotOf(rg->tab, rg->cap, p, 1);
    if (!s && __atomic_load_n(&extc_rc_regSeq, __ATOMIC_ACQUIRE) != s0) s = extc_rc_ownFind(p, 1);
    if (!s) return (ExtcRcSlab *)0;   /* skip:lookup-probe */
    return (uintptr_t)s->data == (uintptr_t)p ? s : (ExtcRcSlab *)0;
}

__attribute__((unused)) static inline ExtcRcSlab *extc_rc_ownSlab(void *p) {
    /* NULL maps to base zero, which cannot identify a registered slab or huge payload. */
    void *base = (void *)((uintptr_t)p & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1));
    ExtcRcSlab *hot = extc_rc_ownHot;
    if (hot && (void *)hot == base) {          /* skip:own-hot */
        size_t off = extc_rc_offOf(hot, p);
        size_t k = extc_rc_slotOfOff(hot, off);
        if (k < hot->nslots && k * hot->ss == off) return hot; /* skip:own-hot */
        return extc_rc_ownBig(p);
    }
    ExtcRcSlab *s = extc_rc_ownMap[extc_rc_ownHashOf(base)];
    /* `s` must be nonzero: `base` can be 0 (a small non-pointer integer sitting in a field, which `unlinkChildren` reads
     * as a candidate reference) -- the empty map cell is 0 too, so "equal" is not "hit". */
    if (s && (void *)s == base) {            /* hit: s is exactly slabOf(p) */
        size_t off = extc_rc_offOf(s, p);
        size_t k = extc_rc_slotOfOff(s, off);
        if (k < s->nslots && k * s->ss == off) { extc_rc_ownHot = s; return s; }   /* skip:lookup-probe */
        return extc_rc_ownBig(p);
    }
    {   /* miss/collision: probe the registry (open addressing), semantics identical to "take the candidate then validate" */
        s = extc_rc_ownProbeFast(base, 0);
        if (s) {
            size_t off = extc_rc_offOf(s, p);
            size_t k = extc_rc_slotOfOff(s, off);
            if (k < s->nslots && k * s->ss == off) { extc_rc_ownHot = s; return s; }   /* skip:lookup-probe */
        }
    }
    return extc_rc_ownBig(p);
}
/* A slab-of copy dedicated to the marking step: the body is **word-for-word the same** as the other one, only forced inline.
 *
 * Why copy instead of marking the other one always_inline: that path would inline it at **every** call site,
 * and shapes like cross_region lose two tenths when bloated elsewhere (register pressure); see the
 * corresponding devlog/changelog entry. The marking step is the hottest call site in the runtime, so it alone gets a copy.
 *
 * The two bodies must stay word-for-word identical: tools/check_ownslab_body.py compares them after normalizing the function name,
 * so changing one and forgetting the other turns the battery red. */
__attribute__((unused)) static inline __attribute__((always_inline)) ExtcRcSlab *extc_rc_ownSlabMark(void *p) {
    /* NULL maps to base zero, which cannot identify a registered slab or huge payload. */
    void *base = (void *)((uintptr_t)p & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1));
    ExtcRcSlab *hot = extc_rc_ownHot;
    if (hot && (void *)hot == base) {          /* skip:own-hot */
        size_t off = extc_rc_offOf(hot, p);
        size_t k = extc_rc_slotOfOff(hot, off);
        if (k < hot->nslots && k * hot->ss == off) return hot; /* skip:own-hot */
        return extc_rc_ownBig(p);
    }
    ExtcRcSlab *s = extc_rc_ownMap[extc_rc_ownHashOf(base)];
    /* `s` must be nonzero: `base` can be 0 (a small non-pointer integer sitting in a field, which `unlinkChildren` reads
     * as a candidate reference) -- the empty map cell is 0 too, so "equal" is not "hit". */
    if (s && (void *)s == base) {            /* hit: s is exactly slabOf(p) */
        size_t off = extc_rc_offOf(s, p);
        size_t k = extc_rc_slotOfOff(s, off);
        if (k < s->nslots && k * s->ss == off) { extc_rc_ownHot = s; return s; }   /* skip:lookup-probe */
        return extc_rc_ownBig(p);
    }
    {   /* miss/collision: probe the registry (open addressing), semantics identical to "take the candidate then validate" */
        s = extc_rc_ownProbeFast(base, 0);
        if (s) {
            size_t off = extc_rc_offOf(s, p);
            size_t k = extc_rc_slotOfOff(s, off);
            if (k < s->nslots && k * s->ss == off) { extc_rc_ownHot = s; return s; }   /* skip:lookup-probe */
        }
    }
    return extc_rc_ownBig(p);
}

/* An rc-allocated slot that is **still occupied** is the only thing allowed to be counted/registered/marked. */
__attribute__((unused)) static int extc_rc_owns(void *p) {
    ExtcRcSlab *s = extc_rc_ownSlab(p);
    if (!s) return 0;   /* skip:not-own */
    if (s->region->dead) return 0;   /* skip:dead-region: the slots of a dropped region stop being live at the drop, not at the free */
    size_t k = extc_rc_slotOf(s, p);
    return (s->occ[extc_rc_word(k)] & extc_rc_bit(k)) != 0;
}

/* Slot size: round up in **8-byte** units, at least enough for the 8-byte slot head of the free chain.
 * Not a power of two: power-of-two rounding makes an 80-byte object take a 128-byte slot (+60% internal fragmentation);
 * rounding by 8 means a batch of payloads leaves no remainder per stride (a 24-byte object takes 24 bytes, not 8 more).
 * 8 is **sufficient** granularity: the largest natural alignment in the language is 8 -- the builtin types are only i8..i64 / u8..u64 / f32 / f64 / bool
 * (BUILTIN_NAMES in src/types/types.c), and structs / enums / arrays / references / function pointers / dyn are all built from them
 * (there are no vector or 128-bit kinds in TypeKind in src/ast/ast.h), so no payload needs a larger alignment;
 * slot indexing uses reciprocal multiply and shift (see extc_rc_rcpOf), which does not require a power-of-two stride anyway. */
/* Why force inline: an allocation site often has a constant n (sizeof a type); after inlining the slot stride here is a constant, so
 * `memset(p, 0, ss)` can expand into fixed-length inline stores instead of a libc call per allocation;
 * dynamic-n call sites also save a call/return (criterion: check_slot_unit pins the signature and the slot-size rule). */
__attribute__((unused)) static inline __attribute__((always_inline)) size_t extc_rc_slotSize(size_t n) {
    size_t s = (n + 7) & ~(size_t)7;
    if (s <= 16 && n > 16) extc_rc_oops("slot size overflow");   /* only possible if n itself overflowed */
    return s > 16 ? s : 16;
}

/* Type number: register a descriptor into this slab's small type table and return the per-slot number (see ExtcRcSlab's tid).
 * Deduplicated by **pointer equality** -- a descriptor is a block-scope static const emitted by the allocation site, unique for the whole process
 * and never moves, so one comparison suffices. If the table is full (65k distinct descriptors crammed into one slab) it traps: silently falling back to 0
 * would make marking skip this object's reference fields, hence free it early -- an **unsafe** direction; better to fail loudly on the spot.
 *
 * Deduplicated lookup has two paths: a slab with few descriptors (the common case: one size class usually gets one or two allocation sites) scans linearly;
 * past EXTC_RC_TTAB_LINEAR_MAX a 16-bit open-addressing index is built (descriptor pointer to ttab index),
 * after which every allocation is O(1) and independent of the number of types this slab has seen -- when generic monomorphization crams a thousand allocation sites into
 * one size class, the linear scan becomes dozens of instructions per allocation. */
#define EXTC_RC_TTAB_LINEAR_MAX 8u
__attribute__((unused)) static size_t extc_rc_ttabProbeOf(const ExtcRcType *td, size_t cap) {
    return (size_t)(((uintptr_t)td >> 3) * 2654435761u) & (cap - 1);
}
__attribute__((unused)) static void extc_rc_ttabIndexBuild(ExtcRcSlab *s, size_t cap) {
    uint16_t *nt = (uint16_t *)extc_rt_calloc(cap, sizeof *nt);
    if (!nt) extc_rc_oops("slab type index allocation failed");
    for (uint32_t k = 2; k < s->ttabN; k++) {
        size_t i = extc_rc_ttabProbeOf(s->ttab[k], cap);
        while (nt[i]) i = (i + 1) & (cap - 1);
        nt[i] = (uint16_t)k;
    }
    extc_rt_free(s->thash);
    s->thash = nt;
    s->thashCap = (uint32_t)cap;
}
__attribute__((unused)) static uint16_t extc_rc_typeIdxSlow(ExtcRcSlab *s, const ExtcRcType *td) {
    if (s->thash) {   /* index built: one probe (load factor <= 1/2, so an empty cell exists) */
        size_t i = extc_rc_ttabProbeOf(td, s->thashCap);
        while (s->thash[i]) {
            uint16_t k = s->thash[i];
            if (s->ttab[k] == td) return k;   /* skip:ttab-hit */
            i = (i + 1) & (s->thashCap - 1);
        }
    } else {
        for (uint32_t k = 2; k < s->ttabN; k++) if (s->ttab[k] == td) return (uint16_t)k;
    }
    if (s->ttabN == 0xFFFFu) extc_rc_oops("slab type table overflow");
    if (s->ttabN == s->ttabCap) {
        uint32_t nc = s->ttabCap * 2;
        const ExtcRcType **nt = (const ExtcRcType **)extc_rt_realloc(s->ttab, nc * sizeof *nt);
        if (!nt) extc_rc_oops("slab type table allocation failed");
        s->ttab = nt;
        s->ttabCap = nc;
    }
    uint16_t k = (uint16_t)s->ttabN;
    s->ttab[k] = td;
    s->ttabN++;
    if (!s->thash) {
        if (s->ttabN - 2u > EXTC_RC_TTAB_LINEAR_MAX) extc_rc_ttabIndexBuild(s, 32u);
    } else if (s->ttabN - 2u > s->thashCap / 2u) {
        extc_rc_ttabIndexBuild(s, (size_t)s->thashCap * 2u);
    } else {
        size_t i = extc_rc_ttabProbeOf(td, s->thashCap);
        while (s->thash[i]) i = (i + 1) & (s->thashCap - 1);
        s->thash[i] = k;
    }
    return k;
}
__attribute__((unused)) static inline uint16_t extc_rc_typeIdx(ExtcRcSlab *s, const ExtcRcType *td) {
    if (!td) return 0;   /* data object: no reference fields to walk */   /* skip:no-desc */
    if (td == s->lastTd) return s->lastTid;   /* skip:type-hot */
    /* Number 1 is always the fallback descriptor, bypassing the table lookup. */
    uint16_t k = (uint16_t)(td == EXTC_RC_CONSERVATIVE ? 1u : (uint32_t)extc_rc_typeIdxSlow(s, td));
    s->lastTd = td;   /* filled after the table insert succeeds: consecutive same-type allocations on one slab look up only the first */
    s->lastTid = k;
    return k;
}
/* Number to descriptor. Number 0 is null (no reference fields). Each slot stores only 2 bytes, at the cost of one extra table read here;
 * the table usually has one or two entries, and the mark/release paths walk the pointer fields by descriptor anyway. */
__attribute__((unused)) static inline const ExtcRcType *extc_rc_typeOf(const ExtcRcSlab *s, size_t i) {
    uint16_t k = s->tid[i];
    return k ? s->ttab[k] : (const ExtcRcType *)0;
}

/* Allocate a slab.
 *
 * Slots round to 8 bytes. A slab's **issued capacity** (cap x slot size) is its whole block: the slots run from the header to the end of the
 * block, so a class leaves no hole at the tail (a chunk smaller than the block would hand out only part of it). Alignment and "finding the slab
 * from a pointer is one bitwise AND" still hold, and EXTC_RC_SLAB_CHUNK_MIN is that block size; it doubles up to EXTC_RC_SLAB_SIZE only for a
 * configuration that lowers it. When a slot is too big for one slab
 * to hold two (slot > (EXTC_RC_SLAB_SIZE - header)/2 ~ 64 KiB) it does **not** trap: the header stays, the payload is malloc'd
 * separately and nslots = 1 -- call it a **huge block**. It is not a second reclaim path: bitmaps, per-slot type descriptor,
 * holder count, cross-region registration, marking and sweeping all go through the functions above; the only difference is **where the payload is**
 * (`EXTC_RC_SLAB_DATA`). So a huge block is neither swept as garbage nor missed. */
