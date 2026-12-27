#ifndef EXTC_RC_WORK_BUDGET
#define EXTC_RC_WORK_BUDGET 0
#endif
/* ---- Per-round T2 diagnostics: EXTC_RC_TRACE, default 0 = off [rt:trace] ----
 *
 * Every completed reclamation round prints one [t2round] line to stderr: bytes admitted, live and the
 * trigger line, mark work and its three components (pops, scanned words, resumed segments), the byte quota
 * requested vs actually spent, deadline stops, swept words, freed slots, whole-slab elisions, slabs handed
 * back by the capacity pass, and slabs drained from the deferred free queue. The delivered runtime keeps its
 * instructions: compile the generated C with -DEXTC_RC_TRACE=1 to compile the counters in. They are
 * file-level, so a unit that runs several regions reports the sum per round, not a per-region split. */
/* The switch itself and the managed-byte ledger are declared in the head section, which is emitted first. */
#if EXTC_RC_TRACE
static long long extc_rc_trAlloc0, extc_rc_trDl0, extc_rc_trFq0, extc_rc_trRel0, extc_rc_trBulk0;
static long long extc_rc_trPrevAlloc, extc_rc_trSince, extc_rc_trMarkEnd;
static unsigned long long extc_rc_trWork0;
static long long extc_rc_trQuotaCalls, extc_rc_trQuotaReq, extc_rc_trQuotaUsed;
static long long extc_rc_trPops, extc_rc_trWords, extc_rc_trSeg;
static long long extc_rc_trSweepWords, extc_rc_trFreed, extc_rc_trElide;
static long long extc_rc_trAllocs, extc_rc_trCumAllocPeak;   /* cumulative allocation peak, not occupancy */
static long long extc_rc_trRoundBytes;                        /* bytes admitted while the round is open: must equal m_alloc + s_alloc */
static long long extc_rc_trQuotaOver;                         /* work spent past the requested quota (one advance can overshoot) */
static long long extc_rc_trQuotaGap, extc_rc_trQuotaGapN;     /* quota left unused while marking work remained, and how many assists */
static long long extc_rc_trQuotaPend;                         /* assists that returned while marking work remained */
static long long extc_rc_trQuotaDlGap;                        /* deadline hits that really left a gap */
static long long extc_rc_trQuotaDebtRun, extc_rc_trQuotaDebtWorst;   /* consecutive under-quota gap work, and its longest run */
static ExtcRcRegion *extc_rc_trOpen;                          /* the round in flight, NULL when none is open */
static unsigned long long extc_rc_trOpenWork0;
static long long extc_rc_trOpenAlloc0;
static long long extc_rc_trFreedSlot, extc_rc_trFreedWord, extc_rc_trFreedSlots0;   /* per-slot path, word-wise sweep path, and the round-start value */
static long long extc_rc_trCap0;                              /* capBytes at round start: capacity returned shows as a drop */
/* ---- Group reuse (EXTC_RC_TRACE only): who is in which group, and who the marker visited ---- */
/* The workload announces the group it is building with extc_rc_trGidSet; the allocator registers
 * every object issued while the id is nonzero. The marker records, per group and round, how many
 * distinct members it scanned: that is the object-level marking work the group cost in that round. */
#define EXTC_RC_TR_GID_MAX 4096
#define EXTC_RC_TR_GSHIFT 16
#define EXTC_RC_TR_GSIZE (1u << EXTC_RC_TR_GSHIFT)
typedef struct ExtcRcTrGEntry { void *p; long long gid; long long lastRound; } ExtcRcTrGEntry;
static ExtcRcTrGEntry extc_rc_trG[EXTC_RC_TR_GSIZE];
static long long extc_rc_trGid;
static long long extc_rc_trRoundId;
static long long extc_rc_trCurRegion;
static long long extc_rc_trVisitCount[EXTC_RC_TR_GID_MAX];
static long long extc_rc_trVisitedRound[EXTC_RC_TR_GID_MAX];
static long long extc_rc_trGidObjects[EXTC_RC_TR_GID_MAX];
static long long extc_rc_trVisitedList[EXTC_RC_TR_GID_MAX];
static long long extc_rc_trVisitedN;
static long long extc_rc_trGidLost;   /* probes that hit a completely full table: diagnostics only, never a decision */
static void *extc_rc_trRegionP[16];
static long long extc_rc_trRegionN;
int64_t extc_rc_trGidSet(int64_t g) { long long old = extc_rc_trGid; extc_rc_trGid = (long long)g; return (int64_t)old; }
int64_t extc_rc_trGidGet(void) { return (int64_t)extc_rc_trGid; }
/* Bounds checks here are diagnostics only, not reclamation skips: with the table full the id is simply unknown (-1),
 * and with a gid outside the traced range nothing is recorded. Both directions only lose measurements, never objects. */
__attribute__((unused)) static long long extc_rc_trRegionIdOf(void *p) {
    long long i, id = -1;
    for (i = 0; i < extc_rc_trRegionN; i++) if (extc_rc_trRegionP[i] == p) return i + 1;
    if (extc_rc_trRegionN < 16) {
        extc_rc_trRegionP[extc_rc_trRegionN] = p;
        extc_rc_trRegionN++;
        id = extc_rc_trRegionN;
    }
    return id;
}
__attribute__((unused)) static void extc_rc_trGidRegister(void *p) {
    unsigned h, n;
    long long g = extc_rc_trGid;
    /* The probe is bounded and every allocation updates the address identity, including id 0.
     * A freed slot can be carved again for an object outside every group; leaving the old id in the
     * table would attribute the new object to the old group and inflate the measured marking work. */
    h = (unsigned)(((uintptr_t)p >> 4) & (uintptr_t)(EXTC_RC_TR_GSIZE - 1));
    for (n = 0; n < EXTC_RC_TR_GSIZE; n++) {
        ExtcRcTrGEntry *e = &extc_rc_trG[h];
        if (!e->p) {
            if (g > 0 && g < EXTC_RC_TR_GID_MAX) { e->p = p; e->gid = g; e->lastRound = -1; extc_rc_trGidObjects[g]++; }
            break;
        }
        if (e->p == p) {
            if (g > 0 && g < EXTC_RC_TR_GID_MAX) e->gid = g; else e->gid = 0;
            break;
        }
        h = (h + 1) & (EXTC_RC_TR_GSIZE - 1);
    }
    if (n >= EXTC_RC_TR_GSIZE) extc_rc_trGidLost++;
}
__attribute__((unused)) static void extc_rc_trMarkVisit(void *o) {
    unsigned h, n;
    if (o) {
        h = (unsigned)(((uintptr_t)o >> 4) & (uintptr_t)(EXTC_RC_TR_GSIZE - 1));
        for (n = 0; n < EXTC_RC_TR_GSIZE; n++) {
            ExtcRcTrGEntry *e = &extc_rc_trG[h];
            long long g;
            if (!e->p) break;
            if (e->p != o) { h = (h + 1) & (EXTC_RC_TR_GSIZE - 1); continue; }
            g = e->gid;
            if (g > 0 && g < EXTC_RC_TR_GID_MAX) {
                if (e->lastRound != extc_rc_trRoundId) {
                    e->lastRound = extc_rc_trRoundId;
                    if (extc_rc_trVisitedRound[g] != extc_rc_trRoundId) {
                        extc_rc_trVisitedRound[g] = extc_rc_trRoundId;
                        extc_rc_trVisitedList[extc_rc_trVisitedN++] = g;
                    }
                    extc_rc_trVisitCount[g]++;
                }
            }
            break;
        }
    }
}
__attribute__((unused)) static void extc_rc_trGroupDump(long long round, int openRound) {
    long long i;
    for (i = 0; i < extc_rc_trVisitedN; i++) {
        long long g = extc_rc_trVisitedList[i];
        fprintf(stderr, "[t2grp] region=%lld round=%lld gid=%lld objects=%lld registered=%lld open=%d\n",
                extc_rc_trCurRegion, round, g, extc_rc_trVisitCount[g], extc_rc_trGidObjects[g], openRound);
    }
    if (extc_rc_trGidLost > 0) fprintf(stderr, "[t2gid] lost=%lld\n", extc_rc_trGidLost);
}
/* Starting a round forgets the previous round list, not the whole table: only visited groups have state to clear. */
__attribute__((unused)) static void extc_rc_trRoundReset(void) {
    long long i;
    for (i = 0; i < extc_rc_trVisitedN; i++) {
        long long g = extc_rc_trVisitedList[i];
        extc_rc_trVisitedRound[g] = 0;
        extc_rc_trVisitCount[g] = 0;
    }
    extc_rc_trVisitedN = 0;
}
#define EXTC_RC_TR_REGISTER(p) extc_rc_trGidRegister(p)
#define EXTC_RC_TR_VISIT(o) extc_rc_trMarkVisit(o)
#else
#define EXTC_RC_TR_REGISTER(p) ((void)0)
#define EXTC_RC_TR_VISIT(o) ((void)0)
#endif
