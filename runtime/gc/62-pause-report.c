#include <time.h>
/* EXTC_RC_PAUSE=1: accumulate the duration of every **real sweep** (coarse: take the clock before and after), printed at process exit.
 * The accounting matches the prototype/reclaim/sim.c pauses (max + total + count). If the platform exposes a monotonic clock use
 * it, otherwise fall back to ISO C `clock()` (CPU time, which underestimates time blocked on page faults/IO). Off by default. */
static long long extc_rc_pauseMax, extc_rc_pauseTotal, extc_rc_pauseN;
static int extc_rc_pauseOn = -1;
#if defined(CLOCK_MONOTONIC)
#define EXTC_RC_PAUSE_CLK "wall"   /* pauseNow uses CLOCK_MONOTONIC */
#else
#define EXTC_RC_PAUSE_CLK "clock"   /* pauseNow fell back to ISO C clock(): process CPU time, microsecond granularity */
#endif
static long long extc_rc_pauseNow(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec t;
    t.tv_sec = 0; t.tv_nsec = 0;
    (void)clock_gettime(CLOCK_MONOTONIC, &t);   /* on failure leave 0: the reading is 0 rather than skipped */
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
#else
    return (long long)clock() * 1000000000LL / (CLOCKS_PER_SEC ? CLOCKS_PER_SEC : 1);
#endif
}
/* Thread CPU time (PAUSE=2 or STEP_CPU): wall time minus this is preemption/IO, not GC work. -1 when unavailable. */
static long long extc_rc_cpuNow(void) {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    struct timespec t;
    t.tv_sec = 0; t.tv_nsec = 0;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0) return -1;   /* skip:cpu-clock-error */
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
#else
    return -1;   /* no thread CPU clock: the field stays -1 (unknown) rather than being faked by wall time */
#endif
}
__attribute__((unused)) static void extc_rc_pauseDump(void) {
    /* Which clock each line used: "[histo]"/"[top]"/"[chan]"/"[step]" follow EXTC_RC_STEP_CPU when the CPU clock exists (else cpu=unavailable and they stay on the fallback); "[pause]" is the monotonic wall clock, or ISO C clock() when CLOCK_MONOTONIC is hidden. */
    fprintf(stderr, "[clock] step=%s pause=%s chan=%s%s\n",
            (extc_rc_stepCpu && extc_rc_cpuClock()) ? "cpu" : "wall", EXTC_RC_PAUSE_CLK,
            (extc_rc_stepCpu && extc_rc_cpuClock()) ? "cpu" : "wall",
            (extc_rc_cpuReq && !extc_rc_cpuClock()) ? " cpu=unavailable" : "");
    fprintf(stderr, "[pause] collects=%lld max_us=%.1f total_us=%.1f\n",
            extc_rc_pauseN, extc_rc_pauseMax / 1000.0, extc_rc_pauseTotal / 1000.0);
#if EXTC_RC_TRACE
    /* The round that never finished before exit: its allocations and work are outside every [t2round] line. */
    if (extc_rc_trOpen) {
        ExtcRcRegion *_o = extc_rc_trOpen;
        fprintf(stderr, "[t2open] n=%lld phase=%s alloc=%lld work=%llu free_bytes=%lld mgt_cur=%lld mgt_peak=%lld round_adm=%lld\n",
                (long long)_o->swId + 1, _o->marking ? "marking" : "sweeping",
                (long long)(_o->allocBytes - extc_rc_trOpenAlloc0),
                (unsigned long long)(_o->markWork - extc_rc_trOpenWork0),
                (long long)_o->swFreed, extc_rc_trMgtCur, extc_rc_trMgtPeak, extc_rc_trRoundBytes);
    }
    if (extc_rc_trOpen) extc_rc_trGroupDump(extc_rc_trRoundId, 1);
    fprintf(stderr, "[t2mgt] cur=%lld peak=%lld cum_alloc_peak=%lld\n", extc_rc_trMgtCur, extc_rc_trMgtPeak, extc_rc_trCumAllocPeak);
#endif
    fprintf(stderr, "[step] n=%lld max_us=%.1f total_us=%.1f over16=%lld over64=%lld over256=%lld over1ms=%lld\n",
            extc_rc_stepN, extc_rc_stepMax / 1000.0, extc_rc_stepTotal / 1000.0,
            extc_rc_stepSumFrom(5), extc_rc_stepSumFrom(7), extc_rc_stepSumFrom(9), extc_rc_stepSumFrom(11));
    /* Per-bucket counts: 15 buckets named by **upper bound** (1/2/4/8/16/32/64/128/256/512 us, 1/4/16/64 ms, > 64 ms). over1ms counts the strictly-above-1 ms buckets (b4ms and up), not the last bucket, so it cannot drift. */
    fprintf(stderr, "[histo] n=%lld", extc_rc_stepN);
    {
        int _b;
        for (_b = 0; _b < EXTC_RC_STEP_NB; _b++) fprintf(stderr, " %s=%lld", extc_rc_stepBNames[_b], extc_rc_stepB[_b]);
        fprintf(stderr, " gt10us=%lld gt50us=%lld gt64us=%lld", extc_rc_stepGt10, extc_rc_stepGt50, extc_rc_stepGt64);
    }
    fprintf(stderr, "\n");
fprintf(stderr, "[segsteps] n=%lld pops_tot=%lld max_us=%.1f", extc_rc_segN, extc_rc_segPops, extc_rc_segMax / 1000.0);
{ int _b; for (_b = 0; _b < EXTC_RC_STEP_NB; _b++) fprintf(stderr, " %s=%lld", extc_rc_stepBNames[_b], extc_rc_segB[_b]); }
{ fprintf(stderr, " gt10us=%lld gt50us=%lld gt64us=%lld", extc_rc_segGt10, extc_rc_segGt50, extc_rc_segGt64); }
{ int _u; for (_u = 16; _u <= EXTC_RC_SEG_FINE_US; _u++) if (extc_rc_segFine[_u]) fprintf(stderr, " us%d=%lld", _u, extc_rc_segFine[_u]); }
fprintf(stderr, "\n");
    if (extc_rc_slowRingOn) {   /* EXTC_RC_SLOWSTEP_RING: one distribution instead of one line per slow step */
        long long _i, _n = extc_rc_slowRingN, _sum = 0, _mx = 0;
        if (_n > 0) {
            qsort(extc_rc_slowRing, (size_t)_n, sizeof(long long), extc_rc_slowCmp);
            for (_i = 0; _i < _n; _i++) _sum += extc_rc_slowRing[_i];
            _mx = extc_rc_slowRing[_n - 1];
        }
        fprintf(stderr, "[slowdist] n=%lld overflow=%lld p50_us=%.1f p90_us=%.1f p99_us=%.1f max_us=%.1f total_us=%.1f\n",
                _n, extc_rc_slowRingOver,
                _n > 0 ? extc_rc_slowRing[(_n - 1) * 50 / 100] / 1000.0 : 0.0,
                _n > 0 ? extc_rc_slowRing[(_n - 1) * 90 / 100] / 1000.0 : 0.0,
                _n > 0 ? extc_rc_slowRing[(_n - 1) * 99 / 100] / 1000.0 : 0.0,
                _mx / 1000.0, _sum / 1000.0);
    }
    /* Top-K slowest steps with context: kind/why/work/collect/step/first/minflt (see the table comment above markStep).
     * Printed in **descending** duration order (insertion keeps the set, this orders it for reading). */
    {
        int _k, _j, _ord[EXTC_RC_TOP_K];
        for (_k = 0; _k < extc_rc_topN; _k++) _ord[_k] = _k;
        for (_k = 1; _k < extc_rc_topN; _k++) {
            int _v = _ord[_k];
            for (_j = _k - 1; _j >= 0 && extc_rc_top[_ord[_j]].ns < extc_rc_top[_v].ns; _j--) _ord[_j + 1] = _ord[_j];
            _ord[_j + 1] = _v;
        }
        for (_k = 0; _k < extc_rc_topN; _k++) {
            int _i = _ord[_k];
            fprintf(stderr, "[top] rank=%d kind=%s why=%s dur_us=%.1f cpu_us=%.1f freed=%lld words=%lld seg=%lld pops=%lld coll=%lld step=%lld first=%d trans=%d minflt=%lld thr=%lld mmax=%lld scale=%lld pressure=%d chunk=%d\n",
                    _k + 1, extc_rc_top[_i].kind ? "sweep" : "mark", extc_rc_top[_i].why, extc_rc_top[_i].ns / 1000.0,
                    extc_rc_top[_i].cpu / 1000.0,
                    extc_rc_top[_i].freed, extc_rc_top[_i].words, extc_rc_top[_i].seg, extc_rc_top[_i].pops, extc_rc_top[_i].coll,
                    extc_rc_top[_i].step, extc_rc_top[_i].first, extc_rc_top[_i].trans, extc_rc_top[_i].minflt, extc_rc_top[_i].thr, extc_rc_top[_i].mmax, extc_rc_top[_i].scale, extc_rc_top[_i].pressure, EXTC_RC_SCAN_CHUNK);
        }
    }
    /* regionFree cost probe: free() calls and slab count of the worst single drop (bound: 9/10 per slab + classes + 3). */
        fprintf(stderr, "[regionfree] n=%lld max_frees=%lld max_slabs=%lld sync_us=%.1f queue_us=%.1f\n",
                extc_rc_rfN, extc_rc_rfFreesMax, extc_rc_rfSlabsMax, extc_rc_rfSyncMax / 1000.0, extc_rc_rfQueueMax / 1000.0);
    /* Deferred-free queue: bytes/slabs still queued, lifetime totals, and the leftover at process exit (the OS reclaims it). */
    fprintf(stderr, "[freequeue] slabs_bytes=%lld slabs=%lld drained_total=%lld forced=%lld max_depth=%lld max_deferred_us=%.1f left_slabs=%lld left_bytes=%lld\n",
            (long long)extc_rc_fqBytes, extc_rc_fqSlabs, extc_rc_fqDrained, extc_rc_fqForced, extc_rc_fqMaxSlabs, extc_rc_rfQueueMax / 1000.0,
            extc_rc_fqSlabs, (long long)extc_rc_fqBytes);
    /* Closing queue: dropped regions whose slabs are not undone yet, and how many slabs it has handed to the free queue. */
    fprintf(stderr, "[closing] regions_pending=%lld slabs_moved=%lld cap_regions=%d" "\n",
            extc_rc_cqN, extc_rc_cqSlabs, EXTC_RC_CQ_MAX_REGIONS);
    /* Slab-level elision: how many slabs were reset whole, how many slots that retired, and how many slabs fell back to the word loop. */
    fprintf(stderr, "[sweepelide] bulk_reset=%lld bulk_slots=%lld swept=%lld mis=%lld\n",
            extc_rc_seBulkReset, extc_rc_seBulkSlots, extc_rc_seSwept, extc_rc_elideMismatch);
    /* Physical step ceiling: configured deadline and how many quota loops it stopped (memory bound needs this not to keep growing). */
    fprintf(stderr, "[quota] deadline_us=%d max_mark=%d shift=%d checks=%lld hits=%lld hits_round=%lld\n", EXTC_RC_QUOTA_DEADLINE_US, EXTC_RC_QUOTA_MAX_MARK, EXTC_RC_QUOTA_SHIFT_MARK, extc_rc_quotaChecks, extc_rc_quotaDeadlineHits, extc_rc_quotaHitsRound);
    /* Independent per-channel duration histograms (same clock as "[histo]"/"[top]"): regionFree / targeted releaseOld / collect trigger. */
    {
        static const char *const _chn[EXTC_RC_CHAN_N] = { "regionfree", "release", "trigger-step", "bigdrop" };
        int _c;
        for (_c = 0; _c < EXTC_RC_CHAN_N; _c++) {
            fprintf(stderr, "[chan] name=%s n=%lld max_us=%.1f total_us=%.1f work_max=%lld work_sum=%lld",
                    _chn[_c], extc_rc_chN[_c], extc_rc_chMax[_c] / 1000.0, extc_rc_chTotal[_c] / 1000.0,
                    extc_rc_chWorkMax[_c], extc_rc_chWorkSum[_c]);
            {
                int _b;
                for (_b = 0; _b < EXTC_RC_STEP_NB; _b++) fprintf(stderr, " %s=%lld", extc_rc_stepBNames[_b], extc_rc_chB[_c][_b]);
            }
            fprintf(stderr, "\n");
        }
    }
    /* Per-step **work** (deterministic) -- next to `[step]` wall clock: wall clock is affected by preemption, work is not. */
    fprintf(stderr, "[pages] rel_bytes=%lld blocks=%lld rel_mb=%.2f\n", extc_rc_pageRel, extc_rc_pageTrimN, (double)extc_rc_pageRel / 1048576.0);
    fprintf(stderr, "[return] steps=%lld rel_slabs=%lld page_mb=%.2f page_blocks=%lld cap_mb=%.2f live_mb=%.2f\n", extc_rc_retN, extc_rc_slabRel, (double)extc_rc_pageRel / 1048576.0, extc_rc_pageTrimN, (double)extc_rc_capMax / 1048576.0, (double)extc_rc_capLiveMax / 1048576.0);
#if EXTC_RC_WEAK
    fprintf(stderr, "[weak] of=%lld hit=%lld miss=%lld\n", extc_rc_weakOf, extc_rc_weakHit, extc_rc_weakMiss);
#endif
#if EXTC_RC_EXT_OK
    fprintf(stderr, "[extent] arenas=%d va_mb=%lld res_mb=%lld calls=%lld fails=%lld\n", extc_rc_extNArena, extc_rc_extVaBytes >> 20, extc_rc_extLive >> 20, extc_rc_extCalls, extc_rc_extFails);
#endif
    fprintf(stderr, "[work] n=%lld walk_max=%lld scan_max=%lld push_max=%lld seg_max=%lld walk_cap=%lld walk_gtcap=%lld walk_gt16=%lld walk_gt64=%lld walk_gt256=%lld scan_gt16=%lld scan_gt64=%lld scan_gt256=%lld push_gt16=%lld push_gt64=%lld push_gt256=%lld thr_max=%lld mmax=%lld scale_max=%lld pressure_steps=%lld M_max=%lld pressure=%d mult=%d thr=%lld maxreq=%lld res=%lld M_max_now=%lld M_max_implicit=%d cold_steps=%lld cons_max=%lld\n",
            extc_rc_wN, extc_rc_wWalkMax, extc_rc_wScanMax, extc_rc_wPushMax, extc_rc_wSegMax,
            (long long)EXTC_RC_MARK_BATCH_MAX * (long long)EXTC_RC_SWEEP_PRESSURE_MUL, extc_rc_wWalkGtCap,
            extc_rc_wWalkO16, extc_rc_wWalkO64, extc_rc_wWalkO256,
            extc_rc_wScanO16, extc_rc_wScanO64, extc_rc_wScanO256,
            extc_rc_wPushO16, extc_rc_wPushO64, extc_rc_wPushO256, extc_rc_thrMax, (long long)extc_rc_mmax, extc_rc_scaleMax, extc_rc_pressureN,
            (long long)extc_rc_mmaxUsed, (extc_rc_pressureN > 0 ? 1 : 0), EXTC_RC_SWEEP_PRESSURE_MUL, (long long)extc_rc_thrNow,
    (long long)extc_rc_maxReqNow, (long long)extc_rc_resNow,
            (long long)extc_rc_mmaxNow, (extc_rc_mmax <= 0 ? 1 : 0), extc_rc_markColdN, extc_rc_wConsMax);
    /* Measurement for the unified budget: `tot_max` = the largest single-step walk+scan+push (should be <= W);
     * `assist_max` = the share taken by `wbDebt` assistance in that step (also counted in the same total). */
    fprintf(stderr, "[wbudget] W=%d tot_max=%lld assist_max=%lld mscap_max=%lld msp_max=%lld pop_max=%lld push_max=%lld pops_tot=%lld\n",
            EXTC_RC_WORK_BUDGET, extc_rc_wTotMax, extc_rc_wAssistMax,
            extc_rc_mscapMax, extc_rc_mspMax, extc_rc_popMax, extc_rc_pushMax, extc_rc_popsTot);
    /* Components of the **worst step**: for kind=mark look at pops/marked/words/pushes; for kind=sweep look at
     * sweep_words/freed. `why` is the entry label, so it is obvious who ran an unbounded drain. */
    fprintf(stderr, "[worst] kind=%s why=%s budget=%lld dur_us=%.1f pops=%lld marked=%lld words=%lld seg=%lld pushes=%lld sweep_words=%lld freed=%lld chunk=%d\n",
            extc_rc_worstKind, extc_rc_worstWhy, extc_rc_worstBudget, extc_rc_worstNs / 1000.0,
            extc_rc_worstPops, extc_rc_worstMarked, extc_rc_worstWords, extc_rc_worstSeg, extc_rc_worstPushes,
            extc_rc_worstSwWords, extc_rc_worstSwFreed, EXTC_RC_SCAN_CHUNK);
    /* **Unbounded steps** (those not bounded by BATCH_MAX) get their work listed separately -- the `[work]` line above only covers bounded steps,
     * where an unbounded drain is invisible (this is exactly the blind spot the Lead caught).
     * The four settle_n/collect_n/release_n/other_n fields are **entry labels of unbounded mark drains** (from extc_rc_why), not channels:
     * regionFree never calls markStep and releaseOld always steps <= MARK_BATCH_MAX, so neither can appear here -- see [regionfree] and [chan] for those two. */
    fprintf(stderr, "[ubwork] mark_n=%lld walk_max=%lld scan_max=%lld push_max=%lld seg_max=%lld sweep_n=%lld sw_words_max=%lld sw_freed_max=%lld settle_n=%lld collect_n=%lld release_n=%lld other_n=%lld\n",
            extc_rc_wUbN, extc_rc_wUbWalkMax, extc_rc_wUbScanMax, extc_rc_wUbPushMax, extc_rc_wUbSegMax,
            extc_rc_wUbSwN, extc_rc_wUbSwWordsMax, extc_rc_wUbSwFreedMax,
            extc_rc_ubSettleN, extc_rc_ubCollectN, extc_rc_ubReleaseN, extc_rc_ubOtherN);
    /* R4 barrier participant count (**for information**, not a criterion): 0 = every dropped region did a -1;
     * >0 = some region was not dropped by `regionDrop` (legal: digraph has no drop point and memory is returned at process exit).
     * The real criterion is the **pairing self-check** in `finish`/`abort`: a missed decrement triggers `extc_rc_oops` (rc!=0 + `trap:`). */
    fprintf(stderr, "[guard] r4_wb_open=%d\n", (int)extc_rc_wb);
}
__attribute__((unused)) static void extc_rc_pauseArm(void) {
    if (extc_rc_pauseOn < 0) {
        {   /* 1 = timing/counters; 2 = also read minor faults for the top-K attribution dump */
            const char *_pz = getenv("EXTC_RC_PAUSE");
            extc_rc_pauseOn = _pz ? (atoi(_pz) >= 2 ? 2 : 1) : 0;
        }
        {   /* EXTC_RC_STEP_CPU=1: step/histogram/top/channel durations use the thread CPU clock; default is the wall clock */
            const char *_sc = getenv("EXTC_RC_STEP_CPU");
            extc_rc_stepCpu = (_sc && _sc[0] && _sc[0] != '0') ? 1 : 0;
            extc_rc_cpuReq = extc_rc_stepCpu;
            (void)extc_rc_cpuClock();   /* probe once: without the CPU clock the durations stay wall/clock, never 0 */
            if (!extc_rc_cpuOk) extc_rc_stepCpu = 0;
        }
        {   /* slow-step threshold (us); unset => -1 (off). Validate before converting:
             * atof("abc") is 0 and 1e300*1000 falls outside long long (that conversion is undefined),
             * so anything that is not a finite positive number of microseconds turns the probe off. */
            const char *_ss = getenv("EXTC_RC_SLOWSTEP");
            double _sv = (_ss && *_ss) ? atof(_ss) : -1.0;
            if (_sv > 0.0 && _sv <= 1e15) extc_rc_slowUs = (long long)(_sv * 1000.0);
            else {
                extc_rc_slowUs = -1;
                if (_ss && *_ss) fprintf(stderr, "[slow] ignored EXTC_RC_SLOWSTEP=%s (want 0 < us <= 1e15)\n", _ss);
            }
        }
        {   /* EXTC_RC_SLOWSTEP_RING=1: aggregate slow steps instead of printing one line each */
            const char *_sr = getenv("EXTC_RC_SLOWSTEP_RING");
            extc_rc_slowRingOn = (_sr && _sr[0] && _sr[0] != '0') ? 1 : 0;
        }
        if (extc_rc_pauseOn) atexit(extc_rc_pauseDump);
    }
}
