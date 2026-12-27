/* ---- Marking: start from roots and this region's registration bitmap, walk the region in steps [rt:mark] --------------------------------
 *
 * Walk only objects inside the region: stop at the region boundary and do not write the other region's mark bits -- leaving objects of another region marked would make it
 * skip them in its next sweep and free things that are still live; anything outside the region is treated as live.
 *
 * A pointer must pass owns before slabOf: roots and fields can both hold board/pool/stack/C pointers, and applying the mask
 * directly would read unrelated memory. */
/** @brief Start a mark round: clear the stack, push roots, push cross-region seeds. */
__attribute__((unused)) static void extc_rc_markBegin(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    r->msp = 0;
    extc_rc_discardScans(r);
    for (size_t i = 0; i < nroots; i++) {
        if (!roots[i] || !extc_rc_owns(roots[i])) continue;
#if EXTC_RC_REGCLS && !EXTC_RC_GROUP
        /* A NOSCAN region has no reference field anywhere in it, so a root object needs no scan: blacken
         * it in place (extc_rc_markBlackInPlace) instead of queueing it for the pop that would find
         * nothing. This is the cold entry point -- once per round, not per child -- so the class test is
         * outside the scan loop that tools/check_mark_batch.py pins. */
        if (r->cls == EXTC_RC_REGCLS_NOSCAN) { extc_rc_markBlackInPlace(r, roots[i]); continue; }
#endif
        extc_rc_markPush(r, roots[i]);
    }
#ifdef EXTC_MIR_PIN_SEEDS
    if (r->marking) {
        extc_rc_pinLockAcq();
        r->pinNext = 0;
        r->pinEnd = extc_rc_pinN ? extc_rc_pinCap : 0;
        extc_rc_pinUnlock();
    } else extc_rc_pinSeed(r);   /* standalone traversal */
#elif !defined(EXTC_MIR_ROOTS)
    extc_rc_pinSeed(r);
#endif
    r->seedSlab = r->slabs;   /* seeds are now pushed **in steps**: here only the cursor is set */
    r->seedWord = 0;
    r->seedBits = 0;   /* "remaining bits of the current word" for the unified budget: cleared at round start */
    r->seedsDone = (r->slabs == NULL) || !r->seedAny;   /* no seed ever registered, so there is nothing to push and the whole scan is skipped */
}
/** @brief Stepped marking: scan at most budget objects; returns how many were scanned this round (empty stack = marking done). */
/* Both paths use the same object-processing macro. Shallow stacks can deduplicate immediately. Batches
 * overlap memory accesses at the cost of delaying deduplication. */
#ifndef EXTC_RC_MARK_SHALLOW
#define EXTC_RC_MARK_SHALLOW 64
#endif
#ifndef EXTC_RC_MARK_SHALLOW_WARM_ONLY
#define EXTC_RC_MARK_SHALLOW_WARM_ONLY 1   /* Keep batching for cold live sets even when the stack is shallow. */
#endif
/* A split scan saves the object and next scan position in the region. The cursor is independent of the
 * mark stack. Barrier pushes must survive a resume, and marking cannot finish while a cursor remains
 * pending.
 *
 * SCAN_CHUNK limits a segment. Smaller chunks give more yield points but repeat setup. SCAN_STEP_WORDS
 * controls how many complete segments a step may attempt. */
#ifndef EXTC_RC_SCAN_CHUNK
#define EXTC_RC_SCAN_CHUNK 8192
#endif
#if EXTC_RC_SCAN_CHUNK < 1
#error "EXTC_RC_SCAN_CHUNK must be >= 1"
#endif
/* Resume at most max(1, floor(SCAN_STEP_WORDS / SCAN_CHUNK)) segments per step. Even a chunk larger than
 * the allowance can run once. */
#ifndef EXTC_RC_SCAN_STEP_WORDS
#define EXTC_RC_SCAN_STEP_WORDS 8192
#endif
#if EXTC_RC_SCAN_STEP_WORDS < 1
#error "EXTC_RC_SCAN_STEP_WORDS must be >= 1"
#endif
#define EXTC_RC_SEG_PER_STEP ((EXTC_RC_SCAN_STEP_WORDS / EXTC_RC_SCAN_CHUNK) > 1 ? (EXTC_RC_SCAN_STEP_WORDS / EXTC_RC_SCAN_CHUNK) : 1)
/* Check elapsed time within a segment and between segments. The check interval permits overshoot. Zero
 * disables the deadline. */
#ifndef EXTC_RC_SEG_DEADLINE_US
#define EXTC_RC_SEG_DEADLINE_US 40
#endif
#ifndef EXTC_RC_SEG_CHECK_WORDS
#define EXTC_RC_SEG_CHECK_WORDS 512
#endif
#if EXTC_RC_SEG_CHECK_WORDS < 1
#error "EXTC_RC_SEG_CHECK_WORDS must be >= 1"
#endif
#define EXTC_RC_MARK_CHILD(_child) do { \
    void *child = (_child); \
    if (child) { \
        int _dup = 0; \
        uintptr_t _cb = (uintptr_t)child & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1); \
        if (_cb == (uintptr_t)s) {   /* same block: jump by the dedup bit of "the slot containing this address" */ \
            size_t _off = extc_rc_offOf(s, child); \
            size_t _ci = extc_rc_slotOfOff(s, _off); \
            if (_ci < s->nslots) { \
                size_t _cw = extc_rc_word(_ci); \
                _dup = (int)((s->mark[_cw] & extc_rc_bit(_ci)) != 0);   /* dedup only looks at the mark bit */ \
            } \
        } \
        if (!_dup) extc_rc_markPushFast(r, child);   /* already black: the pop side is also blocked by the same bit */ \
    } \
} while (0)
#define EXTC_RC_MARK_SCAN(_rawIn) do { \
    uintptr_t _raw = (_rawIn); \
        void *o = (void *)(_raw & ~(uintptr_t)1);   /* low bit = "must scan" tag set by the barrier */ \
        int _force = (int)(_raw & (uintptr_t)1); \
        ExtcRcSlab *s = (lastS && ((uintptr_t)o & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1)) == (uintptr_t)lastS) \
                          ? lastS : (ExtcRcSlab *)0; \
        size_t i = 0; \
        int _haveK = 0;   /* the same-block check already computed the slot number, so do not compute it again below */ \
        if (s) { \
            size_t _off = extc_rc_offOf(s, o); \
            size_t _k = extc_rc_slotOfOff(s, _off); \
            if (_k < s->nslots && _k * s->ss == _off) { i = _k; _haveK = 1; } \
            else s = (ExtcRcSlab *)0; \
        } \
        if (!s) s = extc_rc_ownSlabMark(o); \
        if (s) lastS = s; \
        if (!s || s->region != r) continue;        /* outside the region / not rc: treat as live and stop */ \
        if (!_haveK) i = extc_rc_slotOf(s, o); \
        uint64_t bit = extc_rc_bit(i); \
        size_t wi = extc_rc_word(i);   /* occ and mark share a word: compute the coordinate once (every object is scanned once) */ \
        if (!_force && (s->mark[wi] & bit)) continue;   /* forced entries are still scanned */ \
        if (!(s->occ[wi] & bit)) continue;   /* a free slot is not an object */ \
        if (!_force) { s->mark[wi] |= bit; s->nMark++; }   /* the shader counted a forced entry when it queued it: count the bit once */ \
        marked++; \
        EXTC_RC_TR_VISIT(o); \
        r->markedBytes += (int64_t)s->ss; \
        const ExtcRcType *t = extc_rc_typeOf(s, i); \
        if (t == EXTC_RC_CONSERVATIVE) {           /* fallback: treat every word in the slot as a candidate pointer */ \
            size_t words = s->ss / sizeof(void *); \
            /* Charged against the step **scan allowance** (_scanLeft), not only against the object length: a slot that is large but \
             * below the chunk (a 2-64 KiB array of references) is scanned inline once per pop, so one step could scan \
             * budget x words words. Now the total inline words in a step is <= EXTC_RC_SCAN_CHUNK whatever the shape, and the \
             * cursor carries the rest. */ \
            if (words > _scanLeft) { \
                if (r->scanObj) extc_rc_saveScan(r); \
                r->scanObj = o; r->scanOff = 0; r->scanDesc = 0; _split = 1; \
                continue; \
            } \
            _scanLeft -= words; \
            for (size_t w2 = 0; w2 < words; w2++) { \
                void *child = ((void **)o)[w2]; \
        if (child) { \
            uintptr_t _cb = (uintptr_t)child & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1); \
            if (_cb == (uintptr_t)s) {   /* same block: jump by the dedup bit of "the slot containing this address" */ \
                size_t _off = extc_rc_offOf(s, child); \
                size_t _ci = extc_rc_slotOfOff(s, _off); \
                if (_ci < s->nslots) { \
                    uint64_t _cbit = extc_rc_bit(_ci); \
                    size_t _cw = extc_rc_word(_ci);   /* dedup only looks at the mark bit */ \
                    if (s->mark[_cw] & _cbit) continue;   /* already black: the pop side is also blocked by the same bit */ \
                } \
            } \
            extc_rc_markPushFast(r, child); \
        } \
            } \
            continue; \
        } \
        if (!t) continue;                          /* no reference fields, so no pointers to walk */ \
        if (t->stride) {   /* repeated map: exactly the reference fields of every element, charged as scanned units */ \
            size_t en = extc_rc_descElems(t, s->ss); \
            size_t units = en * (size_t)t->nptr; \
            if (units > _scanLeft) { \
                if (r->scanObj) extc_rc_saveScan(r); \
                r->scanObj = o; r->scanOff = 0; r->scanDesc = 2; _split = 1; \
                continue; \
            } \
            _scanLeft -= units; \
            for (size_t e2 = 0; e2 < en; e2++) \
                for (uint32_t k2 = 0; k2 < t->nptr; k2++) \
                    EXTC_RC_MARK_CHILD(*(void **)((char *)o + extc_rc_descOffset(t, e2, k2))); \
            continue; \
        } \
        const uint32_t *_op = t->off; const uint32_t *_oend = _op + t->nptr;   /* obligation 4: walk by the object's own descriptor */ \
        for (; _op < _oend; ++_op) { \
            void *child = *(void **)((char *)o + *_op); \
        if (child) { \
            uintptr_t _cb = (uintptr_t)child & ~(uintptr_t)(EXTC_RC_SLAB_SIZE - 1); \
            if (_cb == (uintptr_t)s) {   /* same block: jump by the dedup bit of "the slot containing this address" */ \
                size_t _off = extc_rc_offOf(s, child); \
                size_t _ci = extc_rc_slotOfOff(s, _off); \
                if (_ci < s->nslots) { \
                    uint64_t _cbit = extc_rc_bit(_ci); \
                    size_t _cw = extc_rc_word(_ci);   /* dedup only looks at the mark bit */ \
                    if (s->mark[_cw] & _cbit) continue;   /* already black: the pop side is also blocked by the same bit */ \
                } \
            } \
            extc_rc_markPushFast(r, child); \
        } \
        } \
} while (0)

__attribute__((unused)) static size_t extc_rc_markResume(ExtcRcRegion *r) {
    /* Resume at scanOff without popping the mark stack. Split guards produce kind 0 for conservative words and
     * kind 2 for flattened reference fields of repeated descriptors. Both save the exact number walked on a
     * deadline stop. The kind 1 reader walks the remaining descriptor fields without chunking. Return the work
     * actually done. */
    void *o = r->scanObj;
    ExtcRcSlab *s = extc_rc_ownSlabMark(o);
    if (!s || s->region != r) { r->scanObj = (void *)0; r->scanDesc = 0; return 0; }   /* skip:rt-invalid-cursor */
    size_t walked = 0;
    size_t _off = extc_rc_offOf(s, o);
    size_t _i = extc_rc_slotOfOff(s, _off);
    const ExtcRcType *t = _i < s->nslots ? extc_rc_typeOf(s, _i) : (const ExtcRcType *)0;
    if (r->scanDesc == 2) {   /* repeated descriptor: the cursor is a reference-field index over the whole block */
        if (!t || t == EXTC_RC_CONSERVATIVE || t->stride == 0 || t->nptr == 0) { r->scanObj = (void *)0; r->scanDesc = 0; return 0; }   /* skip:rt-invalid-repeat */
        size_t en = extc_rc_descElems(t, s->ss) * (size_t)t->nptr;   /* reference fields in the block */
        size_t st = (size_t)r->scanOff;
        if (st > en) st = en;
        size_t e2 = st / (size_t)t->nptr, k2 = st % (size_t)t->nptr;
        size_t end = st + (size_t)EXTC_RC_SCAN_CHUNK;
        if (end > en) end = en;
#if EXTC_RC_SEG_DEADLINE_US > 0
        long long _segt0 = extc_rc_pauseNow();
        for (size_t u = st; u < end; u++) {
            if (u != st && (u - st) % (size_t)EXTC_RC_SEG_CHECK_WORDS == 0
                && extc_rc_pauseNow() - _segt0 >= (long long)EXTC_RC_SEG_DEADLINE_US * 1000) break;
            EXTC_RC_MARK_CHILD(*(void **)((char *)o + extc_rc_descOffset(t, e2, (uint32_t)k2)));
            walked++;
            if (++k2 == (size_t)t->nptr) { k2 = 0; e2++; }
        }
#else
        for (size_t u = st; u < end; u++) {
            EXTC_RC_MARK_CHILD(*(void **)((char *)o + extc_rc_descOffset(t, e2, (uint32_t)k2)));
            walked++;
            if (++k2 == (size_t)t->nptr) { k2 = 0; e2++; }
        }
#endif
        if (st + walked < en) { r->scanObj = o; r->scanOff = (uint32_t)(st + walked); }
        else { r->scanObj = (void *)0; r->scanDesc = 0; }
        return walked;
    }
    if (r->scanDesc) {   /* descriptor scan: the cursor is a field number in the object own offset array */
        if (!t || t == EXTC_RC_CONSERVATIVE) { r->scanObj = (void *)0; r->scanDesc = 0; return 0; }   /* skip:rt-invalid-descriptor */
        size_t en = (size_t)t->nptr, st = (size_t)r->scanOff;
        if (st > en) st = en;
        for (size_t k = st; k < en; k++) {
            EXTC_RC_MARK_CHILD(*(void **)((char *)o + t->off[k]));
            walked++;
        }
        if (st + walked < en) { r->scanObj = o; r->scanOff = (uint32_t)(st + walked); }
        else { r->scanObj = (void *)0; r->scanDesc = 0; }
        return walked;
    }
    size_t words = s->ss / sizeof(void *);
    size_t st = (size_t)r->scanOff;
    size_t en = st + (size_t)EXTC_RC_SCAN_CHUNK;
    if (en > words) en = words;
#if EXTC_RC_SEG_DEADLINE_US > 0
    long long _segt0 = extc_rc_pauseNow();
    for (size_t w2 = st; w2 < en; w2++) {
        if (w2 != st && (w2 - st) % (size_t)EXTC_RC_SEG_CHECK_WORDS == 0
            && extc_rc_pauseNow() - _segt0 >= (long long)EXTC_RC_SEG_DEADLINE_US * 1000) break;
        EXTC_RC_MARK_CHILD(((void **)o)[w2]);
        walked++;
    }
#else
    for (size_t w2 = st; w2 < en; w2++) {
        EXTC_RC_MARK_CHILD(((void **)o)[w2]); walked++;
    }
#endif
    en = st + walked;   /* a capped segment carries the exact walked word count in the cursor and the return value */
    if (en < words) { r->scanObj = o; r->scanOff = (uint32_t)en; }
    else r->scanObj = (void *)0;
    return walked;
}
#ifdef EXTC_MIR_DEFER_SEEDS
static size_t gc_seed_slice(ExtcRcRegion *r, size_t budget);
#endif
__attribute__((unused)) static size_t extc_rc_markStep(ExtcRcRegion *r, size_t budget) {
#ifdef EXTC_MIR_DEFER_SEEDS
    if (r->marking && gc_seed_slice(r, budget)) return 0;   /* skip:rt-seed-slice */
#endif
    long long _mf0 = extc_rc_pauseOn > 1 ? extc_rc_minflt() : -1;   /* PAUSE=2: fault baseline, read before the clock starts */
    int _usecpu = extc_rc_stepCpu && extc_rc_pauseOn > 0 && extc_rc_cpuClock();   /* EXTC_RC_STEP_CPU: CPU clock only when the probe says it exists */
    long long _c0 = (_usecpu || extc_rc_pauseOn > 1) ? extc_rc_cpuNow() : -1;   /* CPU-time baseline (also wall - CPU = preemption at PAUSE=2) */
    long long _mt0 = 0; int _hot = 0;   /* diagnostics: slice timing + whether this step is a **bounded hot-path** step */
    if (extc_rc_pauseOn > 0) { _mt0 = extc_rc_pauseNow(); _hot = budget <= (size_t)EXTC_RC_MARK_BATCH_MAX * (size_t)EXTC_RC_SWEEP_PRESSURE_MUL; }   /* wall baseline always: the CPU channel takes min(CPU, wall), see extc_rc_stepSpan */
    /* Cap ordinary pop budgets even under pressure. The full-drain sentinel bypasses this clamp. */
    if (budget < (size_t)0xffffffff && budget > (size_t)EXTC_RC_MARK_STEP_POP_MAX) budget = (size_t)EXTC_RC_MARK_STEP_POP_MAX;
    size_t _b0 = budget;   /* the budget as given (a drain is 0xffffffff, and after `budget--` it cannot be restored) */
    size_t marked = 0, pops = 0;   /* `marked` really-marked count; `pops` popped count (including duplicates/early exits) */
    size_t pushes = 0, seedPushes = 0, words = 0, seg = 0;   /* work done: slots pushed (seed vs all) + rsbit words scanned + pointer words walked by a resumed segment */
    size_t _scanLeft = (size_t)EXTC_RC_SCAN_CHUNK;   /* this step inline scan allowance: conservative word scans and repeated descriptor
                                                     * scans (one unit per reference field) charge it, and a scan that would exceed it
                                                     * leaves a cursor instead, so one step inline scanning is <= EXTC_RC_SCAN_CHUNK
                                                     * units whatever the shape */
    /* Resume the saved cursor without popping the stack. A barrier may have pushed a forced revisit since the
     * previous step. */
    /* Above the soft limit we drain mstk. If a popped object also needs a split,
     * save the current cursor first. Restore it only after the inner scan finishes,
     * without charging another visit or consuming another segment in this step. */
    if (r->scanObj && (size_t)r->msp <= (size_t)EXTC_RC_MARK_STACK_SOFT) {
        size_t _resumeSp = r->msp;
#if EXTC_RC_SEG_PER_STEP > 1
        /* Share the start time across segments. Check elapsed time at segment boundaries
         * in addition to the periodic checks inside markResume. */
#if EXTC_RC_SEG_DEADLINE_US > 0
        long long _stept0 = extc_rc_pauseNow();
#endif
        for (int _s = 0; _s < EXTC_RC_SEG_PER_STEP; _s++) {
            size_t _w = extc_rc_markResume(r);
            seg += _w;
            if (_w == 0 || !r->scanObj) break;
            if ((size_t)r->msp > (size_t)EXTC_RC_MARK_STACK_SOFT) break;
#if EXTC_RC_SEG_DEADLINE_US > 0
            if (extc_rc_pauseNow() - _stept0 >= (long long)EXTC_RC_SEG_DEADLINE_US * 1000) break;
#endif
        }
#else
        seg = extc_rc_markResume(r);   /* one segment: <= EXTC_RC_SCAN_CHUNK units walked */
#endif
        if (!r->scanObj && r->savedScans) extc_rc_restoreScan(r);
        pushes += r->msp - _resumeSp;
        pops++;
        budget = 0;
        _b0 = 0;
    }
#if EXTC_RC_WORK_BUDGET > 0
    /* Unified total: seed scanning/pushing and walking all deduct from this one counter, so this step's total work <= W (guaranteed by construction). */
    size_t wleft = _b0 < (size_t)EXTC_RC_WORK_BUDGET ? _b0 : (size_t)EXTC_RC_WORK_BUDGET;
#define EXTC_RC_MS_WALK (r->msp && wleft > 0)
#else
#define EXTC_RC_MS_WALK (r->msp)
#endif
    ExtcRcSlab *lastS = (ExtcRcSlab *)0;   /* local same-slab cache */
    int _split = 0;   /* this step saw a large-object segment, so end the step now (see the end of the MARK_SCAN section) */
    if (!r->seedsDone) {   /* stepped seed push: each step pushes at most SEED_PUSHES slots and scans at most SEED_WORDS words */
#if EXTC_RC_WORK_BUDGET > 0
        wleft = extc_rc_seedBudget(r, wleft, &pushes, &words);
#else
        while (pushes < EXTC_RC_SEED_PUSHES && words < EXTC_RC_SEED_WORDS && r->seedSlab) {
            ExtcRcSlab *ss = r->seedSlab;
            uint64_t sb = ss->rsbit[r->seedWord] & ss->occ[r->seedWord];
            while (sb) {
                uint32_t b = (uint32_t)__builtin_ctzll(sb);
                sb &= sb - 1;
                extc_rc_markPush(r, EXTC_RC_SLAB_DATA(ss) + ((size_t)r->seedWord * 64 + b) * ss->ss);
                pushes++;
            }
            r->seedWord++;
            if (r->seedWord >= ss->nwords) { r->seedSlab = ss->next; r->seedWord = 0; }
            words++;
        }
#endif
        if (!r->seedSlab) r->seedsDone = 1;
        seedPushes = pushes;   /* the seed phase is over: its push count is the bound [work] reports (no per-slot counter needed) */
    }
    /* Pop at most EXTC_RC_MARK_BATCH_POP objects first, prefetch them together, then scan one by one.
     * Why: popping one at a time LIFO is a **serial pointer chain** -- the next object depends on the previous step's payload read,
     * so a whole cache-miss latency lands on one object; collecting a batch first lets this batch's payload misses
     * overlap in flight, so latency is amortized. The **pop order is unchanged** (first popped is scanned first); only the scan is deferred until the batch is popped. */
    while (EXTC_RC_MS_WALK && budget > 0 && !_split) {
        if ((size_t)r->msp <= (size_t)EXTC_RC_MARK_SHALLOW && budget > 0
#if EXTC_RC_MARK_SHALLOW_WARM_ONLY
            && (int64_t)r->live <= (int64_t)EXTC_RC_MARK_COLD_BYTES   /* roof picks the path: a warm pop is a cache hit (batch fixed cost is pure loss), a cold pop is a DRAM miss (batching overlaps it) */
#endif
#if EXTC_RC_WORK_BUDGET > 0
            && wleft > 0
#endif
           ) {
            size_t _spS = r->msp, _popsS = pops;
            do {
                void *_one = r->mstk[--r->msp];
                budget--; pops++;
#if EXTC_RC_WORK_BUDGET > 0
                wleft--;
#endif
#if EXTC_RC_GROUP
                if (EXTC_RC_GROUP_MODE < 4 || !extc_rc_groupSkipPoppedObj(r, (void *)((uintptr_t)_one & ~(uintptr_t)1))) {
                    EXTC_RC_MARK_SCAN((uintptr_t)_one);
                }
#else
                EXTC_RC_MARK_SCAN((uintptr_t)_one);
#endif
            } while (r->msp > 0 && (size_t)r->msp <= (size_t)EXTC_RC_MARK_SHALLOW && budget > 0 && !_split
#if EXTC_RC_WORK_BUDGET > 0
                     && wleft > 0
#endif
                    );
            /* Each shallow pop consumes a stack entry even when its child replaces it. */
            pushes += (r->msp + (pops - _popsS)) - _spS;
            if (pushes > (size_t)EXTC_RC_MARK_PUSH_STEP) _split = 1;
            continue;
        }
        uintptr_t _batch[EXTC_RC_MARK_BATCH_POP]; size_t _nb = 0;
        /* Compute this batch's limit once, then pop: a batch averages fewer than 2 objects, and re-testing
         * four conditions and decrementing budget and quota per pop does not amortize the fixed cost; the limit is the min of four quantities,
         * computed once. Budget/quota are deducted once by _nb after the whole batch is popped. */
        size_t _lim = EXTC_RC_MARK_BATCH_POP;
        if (budget < _lim) _lim = budget;
#if EXTC_RC_WORK_BUDGET > 0
        if (wleft < _lim) _lim = wleft;
#endif
        void **_stk = r->mstk; size_t _sp = r->msp;   /* hoist the stack head into a local: the pop loop does not keep re-reading r */
        if (_sp < _lim) _lim = _sp;
        while (_nb < _lim) {
            _batch[_nb] = (uintptr_t)_stk[--_sp];
            __builtin_prefetch((void *)(_batch[_nb] & ~(uintptr_t)1), 0, 1);   /* prefetch while collecting: saves one loop pass */
            _nb++;
        }
        r->msp = _sp;   /* put it back: scanning this batch pushes children and changes r->msp */
        budget -= _nb; pops += _nb;
#if EXTC_RC_WORK_BUDGET > 0
        wleft -= _nb;   /* 1 popped object = 1 unit (the children it pushes count inside this one object) */
#endif
        size_t _b = 0;
        for (; _b < _nb && !_split; _b++) {
#if EXTC_RC_GROUP
            if (EXTC_RC_GROUP_MODE < 4 || !extc_rc_groupSkipPoppedObj(r, (void *)(_batch[_b] & ~(uintptr_t)1))) {
                EXTC_RC_MARK_SCAN(_batch[_b]);
            }
#else
            EXTC_RC_MARK_SCAN(_batch[_b]);
#endif
        }
if (r->msp > _sp) pushes += (size_t)(r->msp - _sp);   /* fan-out of this batch counts against the step push cap (one compare per ~200 pops) */
if (pushes > (size_t)EXTC_RC_MARK_PUSH_STEP) _split = 1;   /* the step stops by push volume too, not only by pop volume: one object with many reference fields cannot push unboundedly */
        if (_split) {   /* segmentation cut the step short: stack entries in this batch **not yet scanned** must be pushed back (they were already popped from the mark stack;
                         * dropping them would miss reachable objects). The cursor entry is not on the stack, so there is no
                         * "continuation entry buried" problem -- just push back and the next step's entry continues from the cursor. */
            while (_nb > _b) {
                --_nb;
                uintptr_t _raw = _batch[_nb];
                if (_raw & (uintptr_t)1) extc_rc_markPushForce(r, (void *)(_raw & ~(uintptr_t)1));
                else extc_rc_markPush(r, (void *)(_raw & ~(uintptr_t)1));
            }
        }
    }
    if (extc_rc_pauseOn > 0) {
        long long _wraw, _craw;
        long long _d = extc_rc_stepSpan(_c0, _mt0, _usecpu, &_wraw, &_craw);
        long long _faults = extc_rc_faultDelta(_mf0);
        extc_rc_stepNote(_d);
if (seg > 0) {   /* resumed-segment step: its duration is the chunk acceptance criterion */
    extc_rc_segN++; extc_rc_segPops += (long long)pops; if (_d > extc_rc_segMax) extc_rc_segMax = _d;
    extc_rc_segB[extc_rc_stepBucket(_d)]++;
    if (_d > 10000) extc_rc_segGt10++;
    if (_d > 50000) extc_rc_segGt50++;
    if (_d > 64000) extc_rc_segGt64++;
    { size_t _u = (size_t)(_d / 1000); extc_rc_segFine[_u < (size_t)EXTC_RC_SEG_FINE_US ? _u : (size_t)EXTC_RC_SEG_FINE_US]++; }
}
        extc_rc_topNote(0, extc_rc_why, _d, -1, (long long)words, (long long)seg, (long long)pops, 0, 0,
                        _faults,
                        (long long)r->thr, (long long)extc_rc_mmaxEff(r), (long long)(r->scale > 0 ? r->scale : 1), extc_rc_pressure(r),
                        _craw);
        /* `EXTC_RC_SLOWSTEP=<us>`: print **every** slow step above the threshold with its components, so a long tail can be told apart in one run
         * as "outside interference" (components at the cap, time 10-800x) or "a genuinely heavy object/allocation" (components large too).
         * Off by default. */
        if (extc_rc_slowUs > 0 && _d > extc_rc_slowUs) {
            if (extc_rc_slowRingOn) {
                if (extc_rc_slowRingN < EXTC_RC_SLOW_RING) extc_rc_slowRing[extc_rc_slowRingN++] = _d;
                else extc_rc_slowRingOver++;
            } else
            fprintf(stderr, "[slow] step_n=%lld kind=mark why=%s dur_us=%.1f wall_us=%.1f cpu_us=%.1f pops=%lld marked=%lld words=%lld seg=%lld pushes=%lld mscap=%lld msp=%lld budget=%lld\n",
                    extc_rc_stepN, extc_rc_why, _d / 1000.0, _wraw / 1000.0, _craw / 1000.0, (long long)pops, (long long)marked, (long long)words, (long long)seg,
                    (long long)pushes, (long long)r->mscap, (long long)r->msp, (long long)_b0);
        }
        if (_d > extc_rc_worstNs) {   /* worst step: keep every field (kind/why/budget/walk/scan/push) */
            extc_rc_worstNs = _d; extc_rc_worstKind = "mark"; extc_rc_worstWhy = extc_rc_why;
            extc_rc_worstBudget = (long long)_b0; extc_rc_worstPops = (long long)pops;
            extc_rc_worstMarked = (long long)marked; extc_rc_worstWords = (long long)words;
            extc_rc_worstSeg = (long long)seg;
            extc_rc_worstPushes = (long long)pushes;
            extc_rc_worstSwWords = -1; extc_rc_worstSwFreed = -1;
        }
        if (!_hot) {   /* unbounded step: listed separately, it does not enter the bounded `[work]` bounds */
            extc_rc_wUbN++;
            if (strcmp(extc_rc_why, "settle") == 0) extc_rc_ubSettleN++;
            else if (strcmp(extc_rc_why, "collect") == 0) extc_rc_ubCollectN++;
            else if (strcmp(extc_rc_why, "release") == 0) extc_rc_ubReleaseN++;
            else extc_rc_ubOtherN++;
            /* `EXTC_RC_TRACE_UB=1`: print every unbounded drain together with **the step number at the time**, so "once per round inside a hot loop"
             * and "once at process exit" can be told apart directly by step number (not by reasoning). */
            if (getenv("EXTC_RC_TRACE_UB"))
                fprintf(stderr, "[ubtrace] step_n=%lld kind=mark why=%s walk=%lld scan=%lld push=%lld budget=%lld\n",
                        extc_rc_stepN, extc_rc_why, (long long)marked, (long long)words,
                        (long long)pushes, (long long)_b0);
            if ((long long)marked > extc_rc_wUbWalkMax) extc_rc_wUbWalkMax = (long long)marked;
            if ((long long)words > extc_rc_wUbScanMax) extc_rc_wUbScanMax = (long long)words;
            if ((long long)pushes > extc_rc_wUbPushMax) extc_rc_wUbPushMax = (long long)pushes;
            if ((long long)seg > extc_rc_wUbSegMax) extc_rc_wUbSegMax = (long long)seg;
        }
    }
    if (_hot) extc_rc_workNote(marked, words, seedPushes, seg, (size_t)EXTC_RC_SCAN_CHUNK - _scanLeft);   /* push_max is the **seed** bound; the whole-step total is in [wbudget] push_max */
    if (extc_rc_pauseOn > 0) {   /* mark stack high-water mark: `mscap` only grows, so a sample is the peak */
        if ((long long)r->mscap > extc_rc_mscapMax) extc_rc_mscapMax = (long long)r->mscap;
        if ((long long)r->msp > extc_rc_mspMax) extc_rc_mspMax = (long long)r->msp;
        if ((long long)pops > extc_rc_popMax) extc_rc_popMax = (long long)pops;   /* clock-free: a count of objects, not a time */
        if ((long long)pushes > extc_rc_pushMax) extc_rc_pushMax = (long long)pushes;   /* clock-free: children pushed in one step */
        extc_rc_popsTot += (long long)pops;
    }
    r->markWork += (unsigned long long)(pops + words + seg);   /* per-region work accounting (bounded by the step budget) */
#if EXTC_RC_TRACE
    extc_rc_trPops += (long long)pops; extc_rc_trWords += (long long)words; extc_rc_trSeg += (long long)seg;
#endif
    return marked;
}
/** @brief Single-pass full marking (callers such as `releaseOld` keep their existing semantics). */
__attribute__((unused)) static size_t extc_rc_mark(ExtcRcRegion *r, void *const *roots, size_t nroots) {
    if (r->noSweep || r->marking || r->sweeping) return 0;   /* skip:nosweep skip:rt-mark-busy */
    extc_rc_markBegin(r, roots, nroots);
    size_t marked = 0;
    while (extc_rc_pending(r)) marked += extc_rc_markStep(r, 0xffffffffu);
    return marked;
}
