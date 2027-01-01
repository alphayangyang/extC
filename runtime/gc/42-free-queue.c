/* Account the memory a queued slab holds: payload (a huge block's payload is a separate malloc) + bitmaps + per-slot arrays + header. */
__attribute__((unused)) static int64_t extc_rc_fqSlabBytes(const ExtcRcSlab *s) {
    int64_t b;
    if (s->big) b = (int64_t)sizeof(ExtcRcSlab) + (int64_t)s->ss;   /* header struct + separately malloc'd payload */
    else b = (int64_t)EXTC_RC_SLAB_SIZE;                             /* the whole aligned block (header + payload) */
    b += (int64_t)s->nwords * 8 * 3;                                 /* occ / mark / rsbit */
    if (s->hold) b += (int64_t)s->nslots * 2;
    if (s->rscnt) b += (int64_t)s->nslots * 2;
    b += (int64_t)s->nslots * 2;                                     /* tid[] */
    if (s->ttab) b += (int64_t)s->ttabCap * 2;
    return b;
}
/* Both the synchronous and the queued paths have already unregistered the
 * slab. Huge headers are separate allocations. Normal headers live at the
 * start of the aligned block and must be returned with its original size. */
static inline void extc_rc_releaseSlabStorage(ExtcRcSlab *s) {
    extc_rt_free(s->occ);
    extc_rt_free(s->mark);
    extc_rt_free(s->rsbit);
    extc_rt_free(s->hold);
    extc_rt_free(s->rscnt);
    extc_rt_free(s->wmark);
    extc_rt_free(s->tid);
    extc_rt_free(s->ttab);
    extc_rt_free(s->thash);
    if (s->big) {
        extc_rc_bigPayloadRelease(s->data, s->ss);
        extc_rt_free(s);
    } else {
        extc_rt_aligned_free(s, EXTC_RC_SLAB_SIZE, EXTC_RC_SLAB_SIZE);
    }
}

/* Drain queued slabs. maxSlabs <= 0 means no slab limit, deadlineUs <= 0 means no time limit; whichever limit comes first stops the pass. */
__attribute__((unused)) static long long extc_rc_fqDrainCore(long long maxSlabs, long long deadlineUs) {
    long long done = 0;
    long long t0 = deadlineUs > 0 ? extc_rc_pauseNow() : 0;
    while (extc_rc_fqHead) {
        if (maxSlabs > 0 && done >= maxSlabs) break;   /* skip:freeq-budget */
        if (deadlineUs > 0 && extc_rc_pauseNow() - t0 >= deadlineUs * 1000) break;   /* skip:freeq-deadline */
        ExtcRcSlab *s = extc_rc_fqHead;
        extc_rc_fqHead = s->next;
        extc_rc_fqSlabs--;
        extc_rc_fqBytes -= extc_rc_fqSlabBytes(s);
        extc_rc_releaseSlabStorage(s);
        done++;
    }
    if (done > 0) __atomic_fetch_add(&extc_rc_fqDrained, done, __ATOMIC_RELAXED);
    return done;
}
/* Bounded drain at an allocation/settle point: normal budget, or the hard deadline while the queued bytes are over the limit. */
__attribute__((unused)) static void extc_rc_fqDrainAuto(void) {
    /* Closing queue first: it is the precondition for the free queue (a dropped region's slabs must be unlinked from the
     * registry and their cross-region edges undone before their memory goes), and it is budgeted the same way. */
    if (extc_rc_cqHead) extc_rc_cqDrainCore(EXTC_RC_FREE_BUDGET_SLABS, EXTC_RC_FREE_DEADLINE_US);   /* skip:closing-empty */
    if (extc_rc_bdHead) extc_rc_bigTrimStep((size_t)EXTC_RC_BIG_DROP_BYTES);   /* huge payload drop: one budgeted chunk, independent of the free queue */
    if (!extc_rc_fqHead) return;   /* skip:freeq-empty */
    if (extc_rc_fqBytes > (int64_t)EXTC_RC_FREE_QUEUE_BYTES) {
        __atomic_fetch_add(&extc_rc_fqForced, 1, __ATOMIC_RELAXED);
        extc_rc_fqDrainCore(0, EXTC_RC_FREE_HARD_DEADLINE_US);
        return;
    }
    extc_rc_fqDrainCore(EXTC_RC_FREE_BUDGET_SLABS, EXTC_RC_FREE_DEADLINE_US);
}
/* Full drain: the only unbounded entry. Called by a worker/task at exit (and by the driver); the process exit path may leave the queue,
 * in which case the OS reclaims it and [freequeue] reports the leftover. */
__attribute__((unused)) static void extc_rc_freeQueueDrainAll(void) {
    while (extc_rc_cqHead) extc_rc_cqDrainCore(0, 0);   /* the closing queue must become empty too: its regions are dead */
    if (extc_rc_fqHead) extc_rc_fqDrainCore(0, 0);
    /* The slab drain can enqueue more huge blocks. Finish after it, even
     * if the cumulative payload exceeds one batch. */
    while (extc_rc_bdHead) extc_rc_bigTrimStep((size_t)1 << 30);
}
