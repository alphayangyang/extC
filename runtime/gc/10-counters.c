/* ---- Per-component counting (EXTC_RC_TIME=1): how many times each reclaim component is called [rt:counters] ---
 *
 * Counts calls, not time. A pair of clock reads bracketing a function body cannot contain it:
 *   - a pair of rdtsc reads per call costs more than the small operation being timed;
 *   - reading once per N calls and subtracting windows measures inclusive time -- several components report the same loop;
 *   - closing on function exit with the cleanup attribute gets scheduled near the declaration by the compiler;
 *   - cpuid serialization is itself expensive enough to swamp the measurement.
 * Time attribution therefore happens outside the program: run A/B on the same program with the whole reclaim on/off, or with one component resolved away.
 * What remains here is exact call counts, to answer which components are really reached and how many times each. */
enum { EXTC_RC_NCOMP = 8 };
static unsigned long long extc_rc_tc[EXTC_RC_NCOMP];
static const char *const extc_rc_tname[EXTC_RC_NCOMP] = {
    "alloc", "storeReg", "storeOwned", "collect", "slabNew", "freeSlot", "regionNew", "reserved" };
static int extc_rc_tinit;
static void extc_rc_treport(void) {
    for (int i = 0; i < EXTC_RC_NCOMP; i++)
        if (extc_rc_tc[i])
            fprintf(stderr, "[rccount] %-11s calls=%llu\n", extc_rc_tname[i], extc_rc_tc[i]);
}
#define EXTC_RC_TICK(k) do { \
    if (!extc_rc_tinit) { extc_rc_tinit = 1; atexit(extc_rc_treport); } \
    extc_rc_tc[k]++; \
} while (0)
