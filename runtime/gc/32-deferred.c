/* ---- Deferred free of dropped regions (EXTC_RC_FREE_DEFER) ----
 * Mark the region dead before publishing it to the thread-local closing queue. Closing removes outgoing
 * edges and registry entries before the free queue can release storage. The owner drains on allocation and
 * settle, then drains fully at thread exit.
 *
 * Dead payload still contributes to RSS. Queue thresholds increase drain work. They do not impose a hard
 * limit on retained bytes. */
#ifndef EXTC_RC_FREE_DEFER
#define EXTC_RC_FREE_DEFER 1              /* 1 = queue a dropped region's slabs and free them under a budget; 0 = free synchronously (old behaviour) */
#endif
#ifndef EXTC_RC_FREE_BUDGET_SLABS
#define EXTC_RC_FREE_BUDGET_SLABS 8       /* normal drain: at most this many slabs per pass */
#endif
#ifndef EXTC_RC_FREE_DEADLINE_US
#define EXTC_RC_FREE_DEADLINE_US 40       /* normal drain also stops after this long (whichever comes first). Sized as a **pause**,
                                          * not for throughput: the queue is drained again at the next allocation or round close, so a
                                          * shorter pass only lets the queue run longer, it does not lose work */
#endif
#ifndef EXTC_RC_FREE_QUEUE_BYTES
#define EXTC_RC_FREE_QUEUE_BYTES (8 << 20)  /* queue byte limit; above it the drain uses the hard deadline until it falls back */
#endif
#ifndef EXTC_RC_FREE_HARD_DEADLINE_US
#define EXTC_RC_FREE_HARD_DEADLINE_US 50  /* forced drain bound (queue over EXTC_RC_FREE_QUEUE_BYTES): one pass stops after this long;
                                            * a drain pass is itself a pause and the sweep close calls this drain, so a millisecond here
                                            * would land inside a mutator step. The bound matches the ordinary free-deadline class */
#endif
#ifndef EXTC_RC_CQ_MAX_REGIONS
#define EXTC_RC_CQ_MAX_REGIONS 32         /* pending drops before regionFree takes one bounded inline step (the backlog stays bounded) */
#endif
__attribute__((unused)) static _Thread_local ExtcRcSlab *extc_rc_fqHead;   /* slabs of this thread waiting for free() */
__attribute__((unused)) static _Thread_local long long extc_rc_fqSlabs, extc_rc_fqMaxSlabs;
__attribute__((unused)) static _Thread_local int64_t extc_rc_fqBytes, extc_rc_fqMaxBytes;
__attribute__((unused)) static _Thread_local ExtcRcRegion *extc_rc_cqHead, *extc_rc_cqTail;   /* dropped regions whose slabs are not undone yet */
__attribute__((unused)) static _Thread_local long long extc_rc_cqN, extc_rc_cqSlabs;          /* regions pending / slabs handed to the free queue so far */
__attribute__((unused)) static long long extc_rc_fqDrained, extc_rc_fqForced;   /* cross-thread totals: __atomic_* on increment */
__attribute__((unused)) static long long extc_rc_rfSyncFrees, extc_rc_rfSyncSlabs, extc_rc_rfSyncMax, extc_rc_rfQueueMax;
__attribute__((unused)) static long long extc_rc_elideMismatch;   /* [sweepelide] mis= / [elide] verify-mode mismatches */
__attribute__((unused)) static void extc_rc_fqDrainAuto(void);
__attribute__((unused)) static inline long long extc_rc_chanClock(void);
__attribute__((unused)) static inline void extc_rc_chanNote(int ch, long long d, long long work);
__attribute__((unused)) static long long extc_rc_cqDrainCore(long long maxSlabs, long long deadlineUs);
