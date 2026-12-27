/* Base sweep budget in bitmap words of 64 slots each, before pressure and slab credit. */
#ifndef EXTC_RC_SWEEP_BUDGET
#define EXTC_RC_SWEEP_BUDGET 8
#endif
/* Allocation pacing in 44-alloc.c uses two units. Sweep adds credit for the cursor slab in bitmap words.
 * Mark earns work from the admitted slot stride in bytes, including padding. markWork counts pops, bitmap
 * words and resumed scan units. An advance may overshoot the remaining credit. */
#ifndef EXTC_RC_QUOTA_SHIFT_MARK
#define EXTC_RC_QUOTA_SHIFT_MARK 3         /* Shift the admitted stride to obtain mark credit. */
#endif
#ifndef EXTC_RC_QUOTA_MAX_WORDS
#define EXTC_RC_QUOTA_MAX_WORDS 8192      /* Legacy configuration. The allocation path caps slab credit with SWEEP_FINISH_MAX. */

#endif
#ifndef EXTC_RC_SWEEP_FINISH_MAX
#define EXTC_RC_SWEEP_FINISH_MAX 64       /* Maximum extra sweep words per allocation. Each word covers up to 64 slots. */
#endif
#ifndef EXTC_RC_QUOTA_MAX_MARK
#define EXTC_RC_QUOTA_MAX_MARK (1 << 20)  /* Maximum mark credit per allocation, in work units. */
#endif
/* Time check for mark quotas of at least 4096 units, in microseconds. Zero disables it. The clock is
 * checked after each advance. Frequent expiry can delay sweep and increase retained memory. */
#ifndef EXTC_RC_QUOTA_DEADLINE_US
#define EXTC_RC_QUOTA_DEADLINE_US 800
#endif
#ifndef EXTC_RC_ELIDE_VERIFY
/* 1 = before the O(1) whole-slab reset, re-scan occ/mark/rsbit and count a mismatch instead of resetting; a drifting roll-up would
 * otherwise reset a slab that still holds live objects. Default 0: off. */
#define EXTC_RC_ELIDE_VERIFY 0
#endif
/* Targeted release shares a budget between tracing other roots and descending from the overwritten value.
 * An incomplete mark proves no deaths, so abandon release and clear marks. A partial descent leaves
 * remaining children for a later sweep. */
#ifndef EXTC_RC_RELEASE_BUDGET
#define EXTC_RC_RELEASE_BUDGET 2048
#endif
/* Pressure scales step work. The pause analysis assumes a multiplier no larger than four. */
#ifndef EXTC_RC_SWEEP_PRESSURE_MUL
#define EXTC_RC_SWEEP_PRESSURE_MUL 4
#endif
#if EXTC_RC_SWEEP_PRESSURE_MUL != 1 && EXTC_RC_SWEEP_PRESSURE_MUL != 4
#error "EXTC_RC_SWEEP_PRESSURE_MUL must be 1 or 4 (the pressure factor of thm:pause)"
#endif
static int extc_rc_sweepStep(ExtcRcRegion *r, uint32_t budget);
static void extc_rc_settle(ExtcRcRegion *r);
/* Each macro gets its own `#ifndef`: tuning one (`cc -D...`) must not drag in the others -- a single
 * `#ifndef EXTC_RC_MARK_STEP` around four macros skips the other three whenever any one is defined. */
#ifndef EXTC_RC_SEED_PUSHES
#define EXTC_RC_SEED_PUSHES 256  /* how many **seed slots** one step pushes at most */
#endif
#ifndef EXTC_RC_SEED_WORDS
#define EXTC_RC_SEED_WORDS 512  /* how many rsbit words one step **scans** at most (a separate seed-scan budget: word scanning must not stretch a step; too large and step time drifts with the slab, too small and a long slab is not scanned in one round) */
#endif
#ifndef EXTC_RC_MARK_EVERY
#define EXTC_RC_MARK_EVERY 64        /* every how many allocations marking advances */
#endif
#ifndef EXTC_RC_MARK_WINDOW
#define EXTC_RC_MARK_WINDOW (2 << 20)  /* window cap: past this many bytes of drift, boost (x8) */
#endif
#ifndef EXTC_RC_MARK_STEP
#define EXTC_RC_MARK_STEP 8       /* base step: every allocation point advances at least this many objects */
#endif
#ifndef EXTC_RC_MARK_BATCH_MAX
#define EXTC_RC_MARK_BATCH_MAX 256   /* **ceiling** on one `markAdvance` budget (the last window bound; larger lengthens a step's pause, smaller breaks the prefetch batch) */
#endif
#ifndef EXTC_RC_MARK_STEP_POP_MAX
#define EXTC_RC_MARK_STEP_POP_MAX 512  /* pops one bounded step may take: the compile-time half of the pause contract */
#endif
#ifndef EXTC_RC_MARK_PUSH_STEP
#define EXTC_RC_MARK_PUSH_STEP 2048   /* Child push budget, checked per batch. */
#endif
#ifndef EXTC_RC_MARK_COLD_BYTES
#define EXTC_RC_MARK_COLD_BYTES (16 << 20)   /* Use smaller pop batches above this live-byte threshold to limit cold memory accesses. */
#endif
#ifndef EXTC_RC_MARK_COLD_BATCH
#define EXTC_RC_MARK_COLD_BATCH 32   /* Pop limit for the cold tier, where larger batches can increase latency. */
#endif
#if EXTC_RC_MARK_COLD_BATCH > EXTC_RC_MARK_BATCH_MAX
#error "EXTC_RC_MARK_COLD_BATCH exceeds EXTC_RC_MARK_BATCH_MAX"
#endif
#ifndef EXTC_RC_MARK_STACK_SOFT
#define EXTC_RC_MARK_STACK_SOFT 8192   /* Above this stack depth, drain entries before resuming a large scan. A segment can still push past this threshold. */
#endif
#ifndef EXTC_RC_MARK_BATCH_POP
#define EXTC_RC_MARK_BATCH_POP 200  /* pop this many objects first, prefetch them together, then scan one by one (breaks the LIFO serial pointer chain);
                                    * the batch width also **steers traversal order**: step boundaries move with it, so collects and peak RSS move too;
                                    * the trade-off: wall clock / step total / peak RSS pull against each other */
#endif
#if EXTC_RC_MARK_BATCH_POP > EXTC_RC_MARK_BATCH_MAX
#error "EXTC_RC_MARK_BATCH_POP exceeds EXTC_RC_MARK_BATCH_MAX"
#endif
