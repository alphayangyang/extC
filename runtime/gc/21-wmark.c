/* ---- Cross-region edge bitmap for large slots [rt:wmark] ----
 * Releasing a slot that holds cross-region references must undo each of those edges at the source: the released object stops being a
 * source for them. When the type descriptor is EXTC_RC_CONSERVATIVE (more reference fields than the descriptor cap, or fields at offsets
 * the compiler could not enumerate) that undo scans **every word of the slot**, so the cost follows the slot stride: an 8 MiB payload that
 * holds a handful of references costs a million word probes inside one step, and a step is indivisible -- the batch, chunk and deadline
 * bounds cannot cut unlinkChildren in half.
 * The bitmap records, per 64-byte group of a slot, that a cross-region value was stored into this group at least once. It is written by the
 * same branch that registers the edge, so it is a superset of the true set (a same-region store never clears a group), and it is read only
 * on the release path: the 8 words of a group whose bit is clear cannot hold a cross-region value and are skipped.
 * Cost per release is (number of set groups x 8 probes) plus one pass over the bitmap (stride/4096 words), i.e. O(stride/512) bytes
 * instead of O(stride) words. EXTC_RC_WMARK_MIN_BYTES is the stride below which the full scan is cheap enough to keep.
 * Soundness rests on the registration rule itself: an edge that was never registered is an edge the target does not know about, which is
 * an error before this bitmap exists. When a store registers an edge but cannot name the owning slot (extc_rc_storeRefOwnedReg, the
 * whole-value copy entries), it marks its region wmUnsafe and that region falls back to the full scan.
 */
#ifndef EXTC_RC_WMARK
#define EXTC_RC_WMARK 1                /* 0 = never allocate the bitmap: the pre-bitmap behaviour, for A/B */
#endif
#ifndef EXTC_RC_WMARK_MIN_BYTES
#define EXTC_RC_WMARK_MIN_BYTES 4096   /* Scan smaller strides in full. */
#endif
struct ExtcRcSlab {
    ExtcRcSlab   *next;      /* this region's slab chain */
    ExtcRcSlab   *prev;      /* previous slab in the region chain: lets a dead slab be unlinked in O(1) (see extc_rc_slabShrink) */
    ExtcRcRegion *region;    /* back pointer: a count reaching zero updates the region's occupied bytes */
    uint64_t     *occ;       /* occupancy bitmap */
    uint64_t     *mark;      /* mark bitmap (holds only this round's bits before and after each sweep of the region) */
    uint64_t     *rsbit;     /* cross-region registration bitmap: this slab's slots are pointed at from another region */
    uint16_t     *hold;      /* per slot: exact holder count */
    uint16_t     *rscnt;     /* per slot: cross-region **in-edge** count (accounted on the source side). The bitmap cell is
                              * a cache of at-least-one-live-edge-from-another-region: 0 to 1 sets the bit, 1 to 0 clears it;
                              * when the source object dies or its region is dropped the edge is withdrawn at the source, so the bit does not stay
                              * sticky (a sticky bit would make every round's new objects permanent seeds, so memory grows linearly). */
    uint16_t     *tid;       /* per slot: type number (0 = no descriptor; 1 = fallback; >=2 = ttab index) */
    const ExtcRcType **ttab; /* this slab's type table: number to descriptor, deduplicated by pointer equality, grows on demand */
    uint32_t      ttabN, ttabCap;
    uint16_t     *thash;     /* type-number hash index: descriptor pointer to ttab index (0 = empty). A slab with few
                              * descriptors does not build it (a linear scan is faster); it is built past EXTC_RC_TTAB_LINEAR_MAX. */
    uint32_t      thashCap;  /* index capacity (a power of two; 0 = not built) */
    const ExtcRcType *lastTd; /* the last descriptor that landed in this slab: consecutive allocations of one type on one slab are the norm,
                              * and a hit skips the type table lookup (hash probe included). Filled only after this slab's table insert succeeds. */
    uint16_t      lastTid;   /* type number paired with lastTd */
    char         *data;      /* start of the slot payload: in the slab's own block normally, separately malloc'd for a huge block */
    int           big;       /* 1 = huge block: the payload is not in the slab and there is only 1 slot (see extc_rc_slabNew) */
    int64_t       freelist;  /* head of the **reuse** chain (holds only released slots): a slot number, -1 = empty.
                              * The chain's next slot number lives in each slot's tid[] (slot number + 1, 0 = end), not in the payload --
                              * a released slot is cold, and writing an 8-byte header pointer into the payload pulls in the whole cache line (RFO).
                              * See extc_rc_freeSlot. */
    uint32_t      bump;      /* cursor over never-issued slots: [0, bump) issued, [bump, nslots) not yet */
    size_t        ss;        /* slot stride (a multiple of 8, not a power of two): slot lookup from a pointer uses it */
    uint64_t      rcp;       /* reciprocal of the slot stride (extc_rc_rcpOf): multiply and shift divides exactly */
    size_t        bigMax;    /* [rt:bigslack] a huge block only: the ceiling this payload may grow to in place (bytes). 0 for a normal
                              * block, whose capacity is the block itself. Filled by the payload allocation: the request when the reserve
                              * policy is off, and the reserved ceiling when it is on (see EXTC_RC_EXT_SLACK). */
    uint32_t      nslots, nwords;
    uint32_t      swEpoch;   /* the sweep round that last finished this slab (= the region's swId):
                              * marking an allocation black only considers positions the cursor has not reached, and this decides it. */
    ExtcRcSlab   *availNext; /* next block on this size class's has-a-free-slot chain (valid when avail=1); the head is in r->clsBkt */
    ExtcRcSlab   *availPrev; /* previous block on the size class chain (same reason: O(1) unlink) */
    int           avail;     /* 1 = already on this size class's chain (stops the same block being pushed twice, see extc_rc_classPush) */
    uint32_t      nLive;     /* occupied slots (occ bitmap popcount), maintained incrementally so the whole-slab reset reads it in O(1);
                              * it is the byte count of the block and therefore only ever changes on allocate and on release. */
    uint32_t      nMark;     /* roll-up of marked slots in this round (= popcount of the mark bitmap for this slab). Zero means no
                              * reachable object lies in the block, which is the O(1) test the whole-slab reset uses; it is maintained
                              * wherever a mark bit is set or cleared (allocation while marking or sweeping, the shade barrier, the
                              * mark scan, the sweep word clear, the narrowed release and the bulk reset). */
    uint32_t      nfree;     /* EXTC_RC_LAZY_FREE holes: slots whose occupancy bit is clear that are not necessarily on the reuse
                              * chain. It gates reuse of never-issued slots and is overwritten from the occupancy bitmap by the rebuild. */
    int64_t       pgLive;     /* nLive at the last finished pass: an unchanged block has no new empty page to release, so the pass skips it */
    int32_t       pgNext;     /* resume page of a pass the budget cut short; -1 = no pass in progress */
    uint64_t     *wmark;     /* [rt:wmark] per slot, one bit per 64-byte group: a cross-region value was stored into this group.
                              * NULL when the stride is below EXTC_RC_WMARK_MIN_BYTES. The release pass reads it and zeroes it, so a
                              * reused slot starts clean. */
    uint32_t      wmW;       /* bitmap words per slot (= ceil(stride/4096)): one bit per 64-byte group */
#if EXTC_RC_GROUP
    int32_t       gidx;     /* container owner: 1 + group index for a slab whose slots were handed to a declared group, 0 = ordinary slab.
                              * Keeping it on the slab makes ownership one field read from a pointer the collector already holds; the group prototype
                              * does not need an address-to-group table for a slab that belongs to one. */
    struct ExtcRcSlab *gnext; /* Next slab in experimental/47-group-container.c. */
#endif
#if EXTC_RC_WEAK
    uint64_t      wgen;      /* [rt:weak] slab serial: a weak reference remembers which slab it was taken in, because a freed
                              * block is handed back at the **same address** -- the address alone cannot say which slab it is. */
    uint32_t     *ver;       /* [rt:weak] per slot version, allocated the first time a weak reference is taken in this slab
                              * (NULL until then, so a program with no weak reference pays nothing here). It changes whenever the
                              * slot is released: the next object to occupy the slot is a different object to old references. */
#endif
};
#if EXTC_RC_WEAK
/* [rt:weak] Slab serials: process-wide, never reused, and cheap to read. Inside the guard, so a
     * program that takes no weak reference emits exactly the text it emitted before. */
static uint64_t extc_rc_weakSlabGen;
static long long extc_rc_weakOf, extc_rc_weakHit, extc_rc_weakMiss;
#endif

/* Hash bucket node for the size-class to has-a-free-slot slab chain. The allocation path uses it to get the next usable block in O(1):
 * a linear search of the r->slabs chain for a same-size slab with a free slot degrades with the live block count -- 32 million allocations
 * over about 8000 blocks made every allocation O(live slabs), quadratic overall.
 * Entries are only added, never removed (the whole batch is freed when the region is destroyed), so no tombstones. */
typedef struct ExtcRcClass {
    size_t             ss;    /* slot stride (the key) */
    ExtcRcSlab        *head;  /* chain of this class's slabs that may still have a free slot; full blocks stay on it (lazy pop) */
    struct ExtcRcClass *next; /* next size class in the same hash bucket */
} ExtcRcClass;

struct ExtcRcRegion {
    ExtcRcSlab *slabs;
    ExtcRcSlab *bumpSlab;    /* parse region: the slab bump is currently in */
    ExtcRcSlab *allocHot[32]; /* caches the most recent allocatable slab by size class (slot stride / 8); a miss goes to clsBkt */
    ExtcRcClass *clsBkt[EXTC_RC_CLS_BUCKETS]; /* size class to has-a-free-slot slab chain (see extc_rc_classSlot) */
    char       *bump, *bump_end;
    int64_t     bytes;       /* occupied payload bytes, accounted in O(1) */
    int64_t     allocBytes;  /* **monotonic** allocated bytes: the credit base for the full traversal */
    int64_t     visitedBytes;/* allocBytes at the last O(live set) traversal */
    int64_t     roundVisitedBytes;/* round-start credit: consumed only at round start/end, untouched by targeted frees */
    int64_t     live;        /* live bytes after the last sweep: the trigger uses twice this */
    int64_t     roundCap;    /* [rt:roundcap] cap on bytes admitted while the round in flight (set by begin; 0 = check off) */
    int64_t     roundAdmEnd; /* [rt:roundcap] bytes the last completed round admitted while in flight (the D_round ledger) */
    int64_t     thr;         /* cached pressure threshold: `max(2 * live, floor) * scale` */
    int64_t     maxReq;      /* admission by request size: biggest single request (slot stride) ever seen; the trigger line reserves it */
    int64_t     floor;       /* lower bound of memory pressure */
    int64_t     scale;       /* self-learned: multiplier from consecutive empty sweeps; 0 = not learned */
    size_t      sweeps, freedSlots;
    /* Stepped (interruptible) sweep cursor: which slab and word it reached; how many slots this round freed. */
    int32_t     sweeping;
    int32_t     swPad_;
    ExtcRcSlab *swSlab;
    uint32_t    swWord;
#ifdef EXTC_RC_SEGMENT_UNLINK
    size_t unlinkOff;   /* next field in the first unfinished dead slot of swWord */
    size_t unlinkYields;
#endif
    uint32_t    swId;        /* sweep round number: incremented by every sweepBegin */
    size_t      swFreed;
    int32_t     swFirst;     /* pause attribution: the next sweep step is the first of its round (cold-page first-touch proxy) */
    int64_t     capBytes;   /* payload capacity of every block in the chain: the page pass runs only when capacity clearly exceeds occupancy */
    ExtcRcSlab *trimCur;     /* capacity pass cursor: next block to consider (NULL = the pass over this chain is done) */
    int32_t     marking;     /* incremental marking in flight (the barrier is on and the sweep yields) */
    int32_t     markDone;    /* diagnostic: the mark stack was empty when marking completed (no reader; kept for probes) */
    int32_t     roundCapOn;  /* [rt:roundcap] roundCap applies to the round in flight (begin sets it; sweepStep/abort clear it) */
    int32_t     roundCapFired; /* [rt:roundcap] detect mode: this round already counted as over-cap (one report per round) */
    int64_t     roundAdmLimit; /* [rt:roundcap] detect hot-path limit: markStartAlloc + roundCap in flight, INT64_MAX otherwise */
    unsigned long long markWork; /* cumulative mark work units (pops + scanned words + segmented words): the byte quota reads a per-region delta, not a file-level static */
    int64_t     markedBytes;  /* payload marked this round: written into live when marking completes */
    int32_t     markTick;     /* batched progress: one step every N allocations */
    int64_t     markStartAlloc;
    size_t      wbDebt;      /* new gray objects shaded this round: the allocation site repays with interest (assist) */
#ifdef EXTC_MIR_FRAME_SEEDS
    GcFrame *rootFrame;
    size_t rootIndex;
#endif
#ifdef EXTC_MIR_WIDE_SEEDS
    GcRoot wideRoots[EXTC_MIR_WIDE_SEEDS];
    size_t wideCount, wideOffset;
#ifdef EXTC_MIR_RETAIN_ROOTS
    size_t *wideKeeper;
#endif
#ifdef EXTC_MIR_FRAME_TAILS
    GcTail *tails;
#endif
#endif
#ifdef EXTC_MIR_FRAME_SEEDS
    size_t rootOffset;
#endif
#ifdef EXTC_MIR_PIN_SEEDS
    size_t pinNext, pinEnd;
#endif
#ifdef EXTC_MIR_GC_STATS
    size_t seedSlices, seedPeak, popSlices, eagerPeak;
    unsigned long long seedWork;
#endif
    ExtcRcSlab *seedSlab;   /* seed scan cursor: pushes in steps (mark start does not scan the whole region at once) */
    uint32_t    seedWord;
    uint64_t    seedBits;    /* unified budget: bits of the current word **not yet pushed**; the cursor stays on the same word (0 while W=0) */
    int32_t     seedsDone;
    int32_t     seedAny;     /* whether any bit of `rsbit` in this region was ever set (a seed was registered), so the cursor is worth walking;
                              * with no bit ever set the whole rsbit scan is skipped (the 1024 words of an empty slab would be wasted work) */
    int32_t     foreign;    /* whether any slot of this region was ever written a **cross-region** value (a foreign pointer). If none,
                              * the old value read by an overwrite can only be null or same-region, so the old-value registration lookup can be skipped (the new value still must be looked up).
                              * Set monotonically, never cleared: better to look up too often than to miss a withdrawal. */
    int32_t     rid;
    int32_t     cls;         /* per-region class: EXTC_RC_REGCLS_CYCLIC (0, the general path -- also every
                              * region of a unit the emitter could not classify), EXTC_RC_REGCLS_ACYCLIC (1) or
                              * EXTC_RC_REGCLS_NOSCAN (2: no object of this region has a reference field, so the marker
                              * blackens a root/seed in place instead of pushing it for a scan that would find
                              * nothing). Fixed at creation from extc_rc_regCls[rid]; nothing writes it afterwards.
                              * */
    int32_t     noSweep;     /* a cross-region in-edge whose host cannot be traced, so this region is exempt from sweeping (rather collect less) */
    int32_t     wmUnsafe;    /* [rt:wmark] a cross-region edge was registered here without naming the owning slot, so no slot of this
                              * region may trust its bitmap: the release falls back to the full source scan. Set monotonically. */
    int32_t     part;        /* this region **took part in rc** (it allocated an object or hosted an assignment) */
    int32_t     owe;         /* an inner frame allocated into this region after the pressure line was crossed, so **the frame that owns it**
                              * owes one sweep (subset B). Settled in extc_rc_checkOwed. */
    void      **mstk;        /* mark stack (region-private, not global) */
    size_t      msp, mscap;
#if !EXTC_RC_NOCOUNT
    void      **cstk;        /* work list for the count-zero cascade: pairs of (slab, slot), drained in place after a count reaches zero */
    size_t      csp, cscap;  /* number of pairs on the list and its capacity in pairs */
#endif
    /* Keep continuations separate from barrier pushes on mstk. At every step boundary
     * a nonempty saved stack implies scanObj is set, so all existing completion checks
     * still see the pending work. scanOff is the next word or reference field. */
    struct ExtcRcScanBlock *savedScans;
    /* Active cursor. */
    void       *scanObj;
    uint32_t    scanOff;
    int32_t     scanDesc;   /* cursor kind: 0 = conservative word index, 1 = descriptor field index, 2 = repeated-descriptor reference-field index (set by the split guards in MARK_SCAN, read by markResume) */
    int32_t     dead;        /* region dropped: its slots have ceased to be live, but its slabs are still on this thread's closing queue.
                              * owns() answers 0 for the whole region, so a write through a stale pointer cannot resurrect a slot; the
                              * memory itself stays valid until the drain reaches it (the same window ownDel -> free had before). */
    int32_t     cqPad_;
    ExtcRcRegion *cqNext;    /* next dropped region on this thread's closing queue (extc_rc_cqHead) */
    uint32_t    scanPad_;
};

#define EXTC_RC_SLAB_SIZE ((size_t)1 << EXTC_RC_SLAB_BITS)
#define EXTC_RC_SLAB_HDR  ((sizeof(ExtcRcSlab) + 63) & ~(size_t)63)
/* A slab's **issued capacity** is its whole block: the block is filled with slots down to the header, so no size class leaves a hole at the
 * tail of its block (a 48 B slot fits 10,922). EXTC_RC_SLAB_CHUNK_MIN therefore **is** the block size; the
 * doubling loop in extc_rc_slabNew only matters for a configuration that lowers it.
 * See extc_rc_slabNew for details. */
#define EXTC_RC_SLAB_CHUNK_MIN EXTC_RC_SLAB_SIZE
#define EXTC_RC_SLAB_SLOTS_MIN ((size_t)1024)
/* The reuse chain's next slot number is encoded in each slot's tid[] (uint16: slot number + 1, 0 = end), so a slot number must be below this
 * bound. A whole 512 KiB block of 16 B slots asks for 32,766, so the invariant is written as a criterion against configuration drift (the guard is in slabNew). */
#define EXTC_RC_REUSE_MAX_SLOT 0xFFFEu
/* Start of the slot payload. A normal slab's payload is in its own EXTC_RC_SLAB_SIZE block (alignment means finding the slab from an object pointer is one
 * bitwise AND, and the block is the alignment unit); a **huge block**'s payload is malloc'd separately and its start is recorded in the slab header. Both share one macro, so
 * bitmaps / counts / registration / descriptors / marking / sweeping all have a single code path. */
#define EXTC_RC_SLAB_DATA(s) ((s)->data)

/* Grow by linking blocks so a split never copies older continuations. */
typedef struct ExtcRcScanBlock {
    struct ExtcRcScanBlock *prev;
    size_t used, capacity;
    struct ExtcRcCursor {
        void *obj;
        uint32_t off;
        int32_t desc;
    } entries[];
} ExtcRcScanBlock;
