/* ---- Pause attribution (`EXTC_RC_PAUSE`): the top-K slowest steps with their context [rt:pause] ----
 *
 * `max_us` alone cannot say **why** a step was slow: a 200 us sweep step that freed 64 slots and a 200 us mark step that popped 256
 * slots look the same in `[worst]`. This table keeps the eight slowest steps of the run (O(K) update, only while the switch is on)
 * together with the work they did and, at `EXTC_RC_PAUSE=2`, that step's minor-fault delta (process-wide, read before and
 * after; PAUSE=1 never reads it, so the measurement does not add fault pressure). `first` marks the first sweep step of a round --
 * the one that touches slabs' cold pages first. `coll` counts collect triggers so far, `step` is the global step number: who, when and
 * how much in one grep-able line. */
#ifndef EXTC_RC_TOP_K
#define EXTC_RC_TOP_K 8
#endif
static struct ExtcRcTopStep {
    long long   ns;
    long long   freed;
    long long   words;
    long long   seg;     /* words walked by the resumed large-object segment (the pre-seg accounting blind spot: words++ only ran in the seed scan) */
    long long   pops;
    long long   coll;
    long long   step;
    long long   minflt;
    long long   thr;     /* trigger line in force at this step (bytes) */
    long long   mmax;    /* effective memory wall at this step (bytes, 0 = no cap yet) */
    long long   scale;   /* learned sweep scale at this step */
    int         pressure;/* 1 = the step ran under EXTC_RC_SWEEP_PRESSURE_MUL */
    long long   cpu;     /* thread CPU time of the step: wall minus CPU is preemption/IO, not GC work */
    const char *why;
    int         kind;    /* 0 = mark, 1 = sweep */
    int         first;   /* first sweep step of its round */
    int         trans;   /* sweep only: how many slab boundaries this step crossed (cold metadata pages) */
} extc_rc_top[EXTC_RC_TOP_K];
static int extc_rc_topN;
static long long extc_rc_pauseN;   /* number of collect triggers so far (defined with the pause counters below) */
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/resource.h>
#endif
/* Keep process-wide fault accounting outside the timed interval. */
static long long extc_rc_minflt(void) {
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0) return usage.ru_minflt;   /* skip:fault-sample */
#endif
    return -1;
}
static long long extc_rc_faultDelta(long long before) {
    if (before < 0) return -1;   /* skip:fault-missing */
    long long after = extc_rc_minflt();
    return after < before ? -1 : after - before;
}
/** @brief Record one step in the top-K table (only called while `EXTC_RC_PAUSE` is on). */
static void extc_rc_topNote(int kind, const char *why, long long ns, long long freed, long long words, long long seg, long long pops,
                            int first, int trans, long long minflt, long long thr, long long mmax, long long scale, int pressure, long long cpu) {
    int pos;
    if (extc_rc_topN < EXTC_RC_TOP_K) {
        pos = extc_rc_topN++;
    } else {
        int mi = 0;
        for (int i = 1; i < EXTC_RC_TOP_K; i++) if (extc_rc_top[i].ns < extc_rc_top[mi].ns) mi = i;
        if (ns <= extc_rc_top[mi].ns) return;   /* skip:top-not-slower */
        pos = mi;
    }
    extc_rc_top[pos].ns = ns; extc_rc_top[pos].freed = freed; extc_rc_top[pos].words = words;
    extc_rc_top[pos].seg = seg;
    extc_rc_top[pos].pops = pops; extc_rc_top[pos].coll = extc_rc_pauseN; extc_rc_top[pos].step = extc_rc_stepN;
    extc_rc_top[pos].minflt = minflt; extc_rc_top[pos].cpu = cpu; extc_rc_top[pos].why = why;
    extc_rc_top[pos].thr = thr; extc_rc_top[pos].mmax = mmax; extc_rc_top[pos].scale = scale; extc_rc_top[pos].pressure = pressure;
    extc_rc_top[pos].kind = kind; extc_rc_top[pos].first = first; extc_rc_top[pos].trans = trans;
}
#ifndef EXTC_RC_ASSIST_CAP
#define EXTC_RC_ASSIST_CAP 512   /* per-step assist cap: however much debt there is, a step must not become a full mark */
#endif
