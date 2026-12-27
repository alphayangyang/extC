/* Slice pause accounting: the cost of each `markStep` / `sweepStep` (active while `EXTC_RC_PAUSE=1`).
 * `max_us` has a **long tail** (preemption/scheduling makes two runs of the same build differ by several times), so a window criterion uses
 * **over-threshold step count / quantile proxy** (the threshold buckets below); `max` is reference only, or a fallback upper bound. */
/* [segsteps] uses whole microseconds to resolve resumed scans inside coarse step buckets. */
#ifndef EXTC_RC_SEG_FINE_US
#define EXTC_RC_SEG_FINE_US 256
#endif
static long long extc_rc_stepMax, extc_rc_stepTotal, extc_rc_stepN;
static long long extc_rc_stepGt10, extc_rc_stepGt50, extc_rc_stepGt64;   /* exact counts strictly above 10/50/64 us: those are the decision lines, and the log2 bucket edges fall elsewhere, so bucket sums can only bound them */
static long long extc_rc_markColdN;   /* bounded steps whose budget the cold tier cut (live set past the cache) */
#define EXTC_RC_STEP_NB 15   /* step duration buckets: upper edges 1/2/4/8/16/32/64/128/256/512 us, then 1/4/16/64 ms, and > 64 ms; a bucket name is its **upper bound** */
static long long extc_rc_stepB[EXTC_RC_STEP_NB];
static long long extc_rc_segN, extc_rc_segPops, extc_rc_segMax, extc_rc_segB[EXTC_RC_STEP_NB];   /* resumed-segment steps (seg>0): count, pops sum, max ns, same 15 duration buckets as [histo] */
static long long extc_rc_segGt10, extc_rc_segGt50, extc_rc_segGt64;   /* same exact over-threshold counts for resumed-segment steps */
static long long extc_rc_segFine[EXTC_RC_SEG_FINE_US + 1];   /* seg-step durations by whole microsecond; last bucket = overflow (>= 256 us) */
static const char *const extc_rc_stepBNames[EXTC_RC_STEP_NB] = { "b1us", "b2us", "b4us", "b8us", "b16us", "b32us", "b64us", "b128us", "b256us", "b512us", "b1ms", "b4ms", "b16ms", "b64ms", "bge64ms" };
static long long extc_rc_pauseNow(void);
static long long extc_rc_cpuNow(void);
static void extc_rc_pauseArm(void);   /* arming is lazy; regionFree/collect time themselves only after it ran */
static int extc_rc_pauseOn;
static int extc_rc_stepCpu;   /* EXTC_RC_STEP_CPU: time each step with the thread CPU clock (GC work, not scheduler noise) */
static int extc_rc_cpuOk = -1;   /* CPU-clock probe: -1 = not probed, 1 = usable, 0 = unavailable (strict ISO C hides the POSIX clock ids) */
static int extc_rc_cpuReq;        /* EXTC_RC_STEP_CPU was requested, for the [clock] line */
__attribute__((unused)) static int extc_rc_cpuClock(void) {   /* 1 when the thread CPU clock can be used as a time source */
    if (extc_rc_cpuOk < 0) extc_rc_cpuOk = extc_rc_cpuNow() >= 0 ? 1 : 0;
    return extc_rc_cpuOk;
}
/* Per-step **work** (deterministic, independent of scheduling): objects walked / `rsbit` words scanned / seeds pushed.
 * Counts only **bounded hot-path steps**: `budget <= EXTC_RC_MARK_BATCH_MAX * EXTC_RC_SWEEP_PRESSURE_MUL` -- the pressure
 * multiplier is part of the admitted step size (it is the policy, not an unbounded drain), so those steps stay in this
 * population and are bounded by `walk_cap`; contract drains (budget=inf) are unlimited by design.
 * `walk_max/scan_max/push_max` plus the `>16/>64/>256` threshold buckets give the distribution; `walk_gtcap` counts steps
 * above the admitted cap (a bounded run keeps it at 0). */
static long long extc_rc_wN, extc_rc_wWalkMax, extc_rc_wScanMax, extc_rc_wPushMax, extc_rc_wSegMax;
static long long extc_rc_wWalkO16, extc_rc_wWalkO64, extc_rc_wWalkO256, extc_rc_wWalkGtCap;
static long long extc_rc_wScanO16, extc_rc_wScanO64, extc_rc_wScanO256;
static long long extc_rc_wPushO16, extc_rc_wPushO64, extc_rc_wPushO256;
/* **Per-part attribution of the worst step** (`EXTC_RC_PAUSE=1`): records the entry/budget/counters of the step that took longest.
 * Purpose: decide whether the worst slice is "walk/scan/push stacked" or "one part hitting its budget"; `why` names the entry
 * (`step` hot path / `settle` settling / `collect` contract / `release` targeted release / `finish` finish /
 * `alloc` allocation point) -- an unbounded drain (budget=inf) appeared only as one timing line under `[step]`, hiding who triggered it. */
__attribute__((unused)) static const char *extc_rc_why = "?";
static long long extc_rc_worstNs, extc_rc_worstBudget, extc_rc_worstPops, extc_rc_worstMarked;
static long long extc_rc_worstWords, extc_rc_worstPushes, extc_rc_worstSwWords, extc_rc_worstSwFreed;
static long long extc_rc_worstSeg;   /* worst mark step: words walked by resumed large-object segments (0 for sweep steps) */
static const char *extc_rc_worstWhy = "-";
static const char *extc_rc_worstKind = "-";
/* **Unbounded steps** (mark: budget > BATCH_MAX; sweep: drain path) are listed separately: they are not bounded by work, but must
 * be visible in `[work]`, otherwise "unbounded" reads as "this step did no work". */
static long long extc_rc_wUbN, extc_rc_wUbWalkMax, extc_rc_wUbScanMax, extc_rc_wUbPushMax, extc_rc_wUbSegMax;
static long long extc_rc_wUbSwN, extc_rc_wUbSwWordsMax, extc_rc_wUbSwFreedMax;
/* Unbounded mark drains are counted by **entry**: `settle`/`collect`/`release`/other. The criterion asks
 * "who triggered an unbounded drain inside a hot loop", so the entry dimension matters more than the total. */
static long long extc_rc_ubSettleN, extc_rc_ubCollectN, extc_rc_ubReleaseN, extc_rc_ubOtherN;
/* Per-step **total** (walk+scan+push, the observed form of the unified budget) and the **assist share** (how much of this budget
 * the `wbDebt` debt boost took). `extc_rc_stepAssist` is written by the allocation/settle entries before calling `markStep`. */
static long long extc_rc_wTotMax, extc_rc_wAssistMax;
static long long extc_rc_slowUs = -1;   /* `EXTC_RC_SLOWSTEP=<us>`: log every slow step (-1 = not probed) */
/* `EXTC_RC_SLOWSTEP_RING=1`: at a low threshold the one-line-per-step output is what makes the probe
 * unusable -- stderr I/O slows the run being timed and invalidates its own timing. In this mode slow-step
 * durations go into a fixed ring instead, and one distribution is printed at exit (bounded memory, no
 * per-step I/O). Without the variable the per-step lines are unchanged. */
#define EXTC_RC_SLOW_RING 4096
static long long extc_rc_slowRing[EXTC_RC_SLOW_RING];
static long long extc_rc_slowRingN, extc_rc_slowRingOver;
static int extc_rc_slowRingOn;
static int extc_rc_slowCmp(const void *_a, const void *_b) {
    long long _x = *(const long long *)_a, _y = *(const long long *)_b;
    return (_x > _y) - (_x < _y);
}
/* Track peak stack depth separately. Scan and push counts omit copies when the stack grows. */
static long long extc_rc_mscapMax, extc_rc_mspMax;
/* **Inline scan allowance** high-water mark (deterministic): the number of conservative words one bounded step scanned inline, always
 * <= EXTC_RC_SCAN_CHUNK. A shape with many large reference arrays scans one inline once per pop, so this count is what makes
 * the bound checkable without a clock. */
static long long extc_rc_wConsMax;
/* Step **pop / push** high-water marks over all bounded steps (hot and cold alike) and the pop total: the clock-free
 * form of the pause bound. pops is capped by EXTC_RC_MARK_STEP_POP_MAX (and by the cold batch); pushes are capped by
 * EXTC_RC_MARK_PUSH_STEP plus at most one batch of descriptor fan-out. pops_tot is the denominator of the de-noised
 * per-pop cost (total step time / total pops), which does not divide one host stall by the pop count of a small step. */
static long long extc_rc_popMax, extc_rc_pushMax, extc_rc_popsTot;
__attribute__((unused)) static size_t extc_rc_stepAssist;
__attribute__((unused)) static inline void extc_rc_workNote(size_t walk, size_t scan, size_t push, size_t seg, size_t cons) {
    extc_rc_wN++;
    if ((long long)seg > extc_rc_wSegMax) extc_rc_wSegMax = (long long)seg;
    if ((long long)walk > extc_rc_wWalkMax) extc_rc_wWalkMax = (long long)walk;
    if ((long long)scan > extc_rc_wScanMax) extc_rc_wScanMax = (long long)scan;
    if ((long long)push > extc_rc_wPushMax) extc_rc_wPushMax = (long long)push;
    if ((long long)cons > extc_rc_wConsMax) extc_rc_wConsMax = (long long)cons;   /* deterministic: a count, not a time */
    if ((long long)(walk + scan + push) > extc_rc_wTotMax) extc_rc_wTotMax = (long long)(walk + scan + push);
    if ((long long)extc_rc_stepAssist > extc_rc_wAssistMax) extc_rc_wAssistMax = (long long)extc_rc_stepAssist;
    if (walk > 16) extc_rc_wWalkO16++;
    if (walk > 64) extc_rc_wWalkO64++;
    if (walk > 256) extc_rc_wWalkO256++;
    if ((long long)walk > (long long)EXTC_RC_MARK_BATCH_MAX * (long long)EXTC_RC_SWEEP_PRESSURE_MUL) extc_rc_wWalkGtCap++;
    if (scan > 16) extc_rc_wScanO16++;
    if (scan > 64) extc_rc_wScanO64++;
    if (scan > 256) extc_rc_wScanO256++;
    if (push > 16) extc_rc_wPushO16++;
    if (push > 64) extc_rc_wPushO64++;
    if (push > 256) extc_rc_wPushO256++;
}
static inline int extc_rc_stepBucket(long long d) {   /* ns -> bucket: bucket i means d <= edges[i]; 15 log2-spaced buckets resolve the 16-64 us range and the 1-64 ms tail */
    static const long long edges[EXTC_RC_STEP_NB - 1] = {   /* bucket upper bounds in ns, strictly increasing; the last bucket is the > 64 ms overflow */
        1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000, 256000, 512000, 1000000, 4000000, 16000000, 64000000
    };
    int i = 0;
    while (i < EXTC_RC_STEP_NB - 1 && d > edges[i]) i++;
    return i;
}
static inline long long extc_rc_stepSumFrom(int from) {   /* number of steps in bucket from or above */
    long long s = 0; int i;
    for (i = from; i < EXTC_RC_STEP_NB; i++) s += extc_rc_stepB[i];
    return s;
}
