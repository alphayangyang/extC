/* ---- reclaim runtime: bitmap slab + holder counts + regional sweep [rt:head] ----
 * Local allocations can rewind with their scope. Counted stores maintain incoming references. Regional
 * tracing starts from roots and registered incoming edges. The numbered obligations below are referenced
 * throughout the collector.
 *
 * 1. Fresh storage may contain free-list metadata. Only an overwrite may read an old reference.
 * 2. Cross-region registrations must survive a sweep while their edges remain.
 * 3. Saturated counts are sticky. They cannot establish death.
 * 4. Trace each slot with its own layout. Never set another region's mark bits during a local traversal.
 * 5. Clear the registration bit before reusing a slot.
 * 6. A mask gives a candidate slab base. Check ownership before dereferencing it for an arbitrary pointer.
 * Huge payloads have a separate lookup.
 * 7. For an unknown host, storeRefUnknown records a pin by slot address. If registration fails, disable
 * sweep in the target region because the root set may be incomplete. */

/* Legacy and standalone collector probes use the C allocator. MIR already
 * supplies these names with its selected implementation. */
#ifndef EXTC_RT_STORAGE
#ifdef EXTC_CUSTOM_STORAGE
#error "EXTC_CUSTOM_STORAGE requires MIR storage support"
#endif
#define extc_rt_malloc malloc
#define extc_rt_calloc calloc
#define extc_rt_realloc realloc
#define extc_rt_free free
#ifdef _WIN32
#include <malloc.h>
#define extc_rt_aligned_alloc(alignment, bytes) _aligned_malloc((bytes), (alignment))
#define extc_rt_aligned_free(p, bytes, alignment) _aligned_free(p)
#else
#define extc_rt_aligned_alloc aligned_alloc
#define extc_rt_aligned_free(p, bytes, alignment) free(p)
#endif
#endif

/* ---- Diagnostics switch: declared here because the managed-byte ledger is maintained in the slab and free paths, which are emitted before the budget section [rt:trace] ----
 * Never on in a delivered build: compile the generated C with -DEXTC_RC_TRACE=1. Every counter it adds is file-level, so a
 * unit that runs several regions reports the sum. */
#ifndef EXTC_RC_TRACE
#define EXTC_RC_TRACE 0
#endif
#if EXTC_RC_TRACE
static long long extc_rc_trMgtCur, extc_rc_trMgtPeak;   /* issued slot bytes across every region: no slab slack, no allocator metadata, no malloc header */
#endif
#ifndef EXTC_RC_SLAB_BITS
#define EXTC_RC_SLAB_BITS 19   /* Log2 of slab size in bytes. Larger slabs amortize metadata across more slots. */
#endif
#ifndef EXTC_RC_FLOOR
#define EXTC_RC_FLOOR ((int64_t)1 << 20)
#endif
/* ---- Round admission cap [rt:roundcap] ----
 * At begin, freeze max(previous live, floor)/2 unless a positive byte override is set. allocBytes -
 * markStartAlloc covers both marking and sweeping. It includes retained allocations.
 *
 * Classic defaults to reporting excess admissions. MIR T2 enables enforcement. With enforcement enabled, a crossing request waits for the
 * round to close before admission. One allocation may drain many slices. The cap limits bytes admitted
 * during a round, not the duration of the allocating call or total RSS. */
#ifndef EXTC_RC_ROUND_CAP
#define EXTC_RC_ROUND_CAP 0            /* 0 = max(previous live, EXTC_RC_FLOOR)/2; >0 = absolute cap in bytes (test/diagnostic) */
#endif
#ifndef EXTC_RC_ROUND_CAP_ENFORCE
#define EXTC_RC_ROUND_CAP_ENFORCE 0    /* 0 = detect and report only; 1 = close/block so admitted <= cap */
#endif
#ifndef EXTC_RC_SCALE_MAX
#define EXTC_RC_SCALE_MAX ((int64_t)1 << 40)
#endif
/* An empty sweep increases the scale. thrUpd still applies the memory wall after scaling. */
#ifndef EXTC_RC_SCALE_MUL
#define EXTC_RC_SCALE_MUL ((int64_t)4)
#endif
#ifndef EXTC_RC_HOLD_SAT
#define EXTC_RC_HOLD_SAT 65535u
#endif
/* Per-component counting is off by default: the counting entry point is a no-op so no call site pays an increment.
 * The next section redefines it as a real increment when counting. */
#if !EXTC_RC_TIME
#define EXTC_RC_TICK(k) do { } while (0)
#endif
