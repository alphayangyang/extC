#if EXTC_RC_PALLOC
/* ---- P_alloc: collector time per allocation request (`EXTC_RC_PALLOC`, diagnostic build) ----
 * A request window opens at every allocation entry and closes at the next one, so every markStep/sweepStep duration that
 * extc_rc_stepNote records between two allocations lands in exactly one window: the window sum is what that allocation
 * request paid for collection. Sub-steps only -- round-boundary finish/settle work belongs to the round, not to a request.
 * Buckets are 256 ns wide over 0..1.048576 ms (4096 buckets) plus a doubling tail; max is exact. One [palloc] line at exit.
 * Runtime prerequisite: EXTC_RC_PAUSE=1 (step durations are sampled only while the pause probe is armed). The whole block is
 * emission-gated by the compiler switch EXTC_RC_PALLOC, so a default generated file is byte-identical to before. */
#define EXTC_RC_PA_GRAIN 256
#define EXTC_RC_PA_BUCKETS 4096
#define EXTC_RC_PA_TAIL 8
static long long extc_rc_paB[EXTC_RC_PA_BUCKETS];
static long long extc_rc_paTail[EXTC_RC_PA_TAIL];
static long long extc_rc_paN, extc_rc_paMax, extc_rc_paOver, extc_rc_paSum;
static int extc_rc_paOpen, extc_rc_paArmed;
static void extc_rc_paFlush(void) {
    long long d = extc_rc_paSum;
    long long base = (long long)EXTC_RC_PA_GRAIN * EXTC_RC_PA_BUCKETS;
    extc_rc_paSum = 0;
    extc_rc_paOpen = 0;
    if (d <= 0) return;   /* no collector work in this window: not an allocation that triggered GC */
    extc_rc_paN++;
    if (d > extc_rc_paMax) extc_rc_paMax = d;
    if (d < base) { extc_rc_paB[d / EXTC_RC_PA_GRAIN]++; return; }
    {
        int k = 0, hit = 0;
        while (k < EXTC_RC_PA_TAIL - 1) {
            if (d < (base << (k + 1))) { extc_rc_paTail[k]++; hit = 1; break; }
            k++;
        }
        if (!hit) extc_rc_paOver++;   /* past the 134 ms tail bucket */
    }
}
static long long extc_rc_paPct(long long perMille) {   /* upper edge of the bucket holding the percentile, ns */
    long long target = (extc_rc_paN * perMille + 999) / 1000;
    long long acc = 0;
    long long base = (long long)EXTC_RC_PA_GRAIN * EXTC_RC_PA_BUCKETS;
    long long i;
    if (target < 1) target = 1;
    for (i = 0; i < EXTC_RC_PA_BUCKETS; i++) {
        acc += extc_rc_paB[i];
        if (acc >= target) return (i + 1) * (long long)EXTC_RC_PA_GRAIN;
    }
    for (i = 0; i < EXTC_RC_PA_TAIL - 1; i++) {
        acc += extc_rc_paTail[i];
        if (acc >= target) return base << (i + 1);
    }
    return extc_rc_paMax;
}
static void extc_rc_paDump(void) {
    if (extc_rc_paOpen) extc_rc_paFlush();
    if (extc_rc_paN <= 0) return;
    fprintf(stderr, "[palloc] n=%lld p50_ns=%lld p99_ns=%lld p999_ns=%lld max_ns=%lld over=%lld grain_ns=%d\n",
            extc_rc_paN, extc_rc_paPct(500), extc_rc_paPct(990), extc_rc_paPct(999),
            extc_rc_paMax, extc_rc_paOver, EXTC_RC_PA_GRAIN);
}
static inline void extc_rc_paStep(long long d) {
    if (extc_rc_paOpen) extc_rc_paSum += d;
}
static inline void extc_rc_paReq(void) {
    if (!extc_rc_paArmed) { extc_rc_paArmed = 1; atexit(extc_rc_paDump); }
    if (extc_rc_paOpen) extc_rc_paFlush();
    extc_rc_paOpen = 1;
}
#endif
__attribute__((unused)) static inline void extc_rc_stepNote(long long d) {
    extc_rc_stepTotal += d; extc_rc_stepN++;
#if EXTC_RC_PALLOC
    extc_rc_paStep(d);
#endif
    if (d > extc_rc_stepMax) extc_rc_stepMax = d;
    extc_rc_stepB[extc_rc_stepBucket(d)]++;
    if (d > 10000) extc_rc_stepGt10++;
    if (d > 50000) extc_rc_stepGt50++;
    if (d > 64000) extc_rc_stepGt64++;
}
/* Independent duration histograms for the three coarse channels (`regionFree` / targeted `releaseOld` / the step taken at a trigger).
 * Each has its own buckets: the step histogram mixes mark/sweep hot-path slices, so the effect of the region-drop and
 * release budgets cannot be read off it. Channels use the same clock as steps (see extc_rc_chanClock): CPU time when EXTC_RC_STEP_CPU is on and the CPU clock exists, the wall clock otherwise. */
#define EXTC_RC_CHAN_N 4
static long long extc_rc_chN[EXTC_RC_CHAN_N], extc_rc_chTotal[EXTC_RC_CHAN_N], extc_rc_chMax[EXTC_RC_CHAN_N];
static long long extc_rc_chB[EXTC_RC_CHAN_N][EXTC_RC_STEP_NB];   /* same 15 buckets as [histo] */
static long long extc_rc_chWorkMax[EXTC_RC_CHAN_N], extc_rc_chWorkSum[EXTC_RC_CHAN_N];   /* units of the channel: free() calls, released slots, reclaimed slots, dropped bytes */
__attribute__((unused)) static inline long long extc_rc_chanClock(void) {
    return (extc_rc_stepCpu && extc_rc_cpuClock()) ? extc_rc_cpuNow() : extc_rc_pauseNow();
}
/* Sample both clocks before bookkeeping. PAUSE=2 adds attribution without
 * changing the selected clock. Only STEP_CPU caps CPU time by elapsed time. */
static inline long long extc_rc_stepSpan(long long c0, long long t0, int useCpu,
                                         long long *wall, long long *cpu) {
    long long t1 = extc_rc_pauseNow();
    long long c1 = c0 >= 0 ? extc_rc_cpuNow() : -1;
    *wall = t1 >= t0 ? t1 - t0 : 0;
    *cpu = c0 >= 0 && c1 >= c0 ? c1 - c0 : -1;
    return useCpu && *cpu >= 0 && *cpu < *wall ? *cpu : *wall;
}
__attribute__((unused)) static inline void extc_rc_chanNote(int ch, long long d, long long work) {
    extc_rc_chWorkSum[ch] += work; if (work > extc_rc_chWorkMax[ch]) extc_rc_chWorkMax[ch] = work;
    extc_rc_chN[ch]++; extc_rc_chTotal[ch] += d;
    if (d > extc_rc_chMax[ch]) extc_rc_chMax[ch] = d;
    extc_rc_chB[ch][extc_rc_stepBucket(d)]++;
}
