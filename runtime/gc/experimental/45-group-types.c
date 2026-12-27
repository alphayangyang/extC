
/* ---- Grouped T2 prototype: types and address identity [rt:group] ----
 *
 * Off by default. EXTC_RC_GROUP_MODE selects the arm while compiling the generated C:
 *   0  object-level baseline; no group code is compiled at all (default)
 *   1  group metadata and address-to-group lookups, marking still object-level
 *   2  a sealed group is marked alive as a unit and its members are not scanned
 *
 * This prototype targets controlled workloads only. A group is
 * single-threaded, lives in one T2 region, and is a closed ring whose every reference field
 * points inside the group. Membership and the end of construction are declared by hand
 * (extc_rc_groupOpen / extc_rc_groupSeal).
 *
 * Certificate breaking is handled before it can change a collection decision:
 *   - allocating an address that still belongs to a sealed group breaks the group first
 *     (the slot was reused, so the member no longer is the object the certificate named);
 *   - storing a reference from a member to an object outside the group breaks the group at
 *     that store, before the next marking round can skip the member's fields.
 * A broken group falls back to object-level marking from then on; the prototype never
 * repairs a certificate silently.
 */
#ifndef EXTC_RC_GROUP_MODE
#define EXTC_RC_GROUP_MODE 0
#endif
#if EXTC_RC_GROUP_MODE > 0

#ifndef EXTC_RC_GROUP_MAX
#define EXTC_RC_GROUP_MAX 4096
#endif
#ifndef EXTC_RC_GROUP_MAP_BITS
#define EXTC_RC_GROUP_MAP_BITS 16
#endif
#define EXTC_RC_GROUP_MAP_SIZE ((size_t)1 << EXTC_RC_GROUP_MAP_BITS)
#define EXTC_RC_GROUP_CAP0 64

typedef struct ExtcRcGroup {
    int64_t gid;
    void **mem;
    size_t n, cap;
    ExtcRcRegion *region;
    int64_t sealRound;
    int64_t aliveRound;
    int64_t bits;
    int32_t sealed, broken;
#if EXTC_RC_GROUP_MODE >= 3
    ExtcRcSlab *slabs;      /* dedicated container: every slab here holds members of this group and nothing else */
    int32_t nslabs;         /* size of that container list */
    int64_t markRound;      /* the round whose marker last declared the whole group alive (0 = never) */
    int64_t markRounds;     /* how many rounds the group was marked alive as a unit (the reuse count of the certificate) */
    int64_t liveBytes;      /* payload bytes of live members, recomputed once per round at first touch */
    int64_t releaseRound;   /* the sweep round that gave the container back (0 = still owned) */
#endif
} ExtcRcGroup;

typedef struct ExtcRcGroupMap {
    void *p;
    int32_t gi;
} ExtcRcGroupMap;

static ExtcRcGroup extc_rc_groups[EXTC_RC_GROUP_MAX];
static ExtcRcGroupMap extc_rc_groupTab[EXTC_RC_GROUP_MAP_SIZE];
static size_t extc_rc_groupN;
static long long extc_rc_groupOpenIdx = -1;
static long long extc_rc_groupAllocs, extc_rc_groupLookups, extc_rc_groupHits;
static long long extc_rc_groupSkips, extc_rc_groupBits, extc_rc_groupBreaks, extc_rc_groupLost;
static long long extc_rc_groupMemberN, extc_rc_groupStores;
#if EXTC_RC_GROUP_MODE >= 3
static long long extc_rc_groupSlabN;       /* slabs handed to a container, process-wide */
static long long extc_rc_groupSlabDrops;   /* slabs given back to the size-class chains */
static long long extc_rc_groupEpochMarks;  /* groups marked alive as a unit, summed over rounds */
static long long extc_rc_groupSlabSkips;   /* slabs a certified mark skipped */
static long long extc_rc_groupSlabSweptSkip; /* slabs a certified sweep kept whole */
static long long extc_rc_groupSlabBulk;    /* slabs a certified sweep freed whole */
static long long extc_rc_groupSlabLookups, extc_rc_groupSlabHits;
static long long extc_rc_groupRejects;     /* writes refused because they would break a sealed group */
static long long extc_rc_groupSlabHeld;    /* slabs kept one more round because a live edge arrived after marking */
static long long extc_rc_groupMemSlabs;    /* container slabs alive right now */
static long long extc_rc_groupMemPeak;     /* peak of that live count */
static void extc_rc_groupContainerDump(void);
static char *extc_rc_groupAllocMember(ExtcRcRegion *r, size_t ss, const ExtcRcType *td);
static int extc_rc_groupSlabStart(ExtcRcRegion *r);
static int extc_rc_groupSkipPopped(ExtcRcRegion *r, ExtcRcSlab *sl);
static int extc_rc_groupSkipPoppedObj(ExtcRcRegion *r, void *o);
static void extc_rc_groupStrictStore(void **slot, void *v);
static int64_t extc_rc_groupContainerLive(const ExtcRcGroup *g);
static int extc_rc_groupSealContainer(ExtcRcGroup *g);
#endif
__attribute__((unused)) static long long extc_rc_groupVerifyFails;

__attribute__((unused)) static int32_t extc_rc_groupFind(void *p);
__attribute__((unused)) static void extc_rc_groupSet(void *p, int32_t gi);
__attribute__((unused)) static void extc_rc_groupErase(void *p);
__attribute__((unused)) static ExtcRcGroup *extc_rc_groupForMark(ExtcRcRegion *r, void *o);
__attribute__((unused)) static void extc_rc_groupAlive(ExtcRcRegion *r, ExtcRcGroup *g);
static void extc_rc_groupAlloc(void *p);
static void extc_rc_groupStoreSlot(void **slot, void *v);
static void extc_rc_groupStoreOwned(void *owner, void *v);
static void extc_rc_groupDump(void);
static void extc_rc_groupRoundDump(ExtcRcRegion *r);
static int extc_rc_groupPushSkip(ExtcRcRegion *r, void *o);

/* Address to group index: bounded open-addressing probe, -1 when absent. Only live group
 * members are stored; an erased cell is a tombstone (gi == -2), so a probe chain survives. */
__attribute__((unused)) static int32_t extc_rc_groupFind(void *p) {
    size_t n;
    size_t h = (size_t)((((uintptr_t)p) >> 4) * (uintptr_t)0x9E3779B97F4A7C15ull) & (EXTC_RC_GROUP_MAP_SIZE - 1);
    int32_t gi = -1;
    for (n = 0; n < EXTC_RC_GROUP_MAP_SIZE; n++) {
        ExtcRcGroupMap *e = &extc_rc_groupTab[(h + n) & (EXTC_RC_GROUP_MAP_SIZE - 1)];
        if (!e->p) break;
        if (e->gi == -2 || e->p != p) continue;
        gi = e->gi;
        break;
    }
    return gi;
}

/* Set (or overwrite) one address identity. The first tombstone on the probe path is reused. */
__attribute__((unused)) static void extc_rc_groupSet(void *p, int32_t gi) {
    size_t n, tomb = EXTC_RC_GROUP_MAP_SIZE;
    size_t h = (size_t)((((uintptr_t)p) >> 4) * (uintptr_t)0x9E3779B97F4A7C15ull) & (EXTC_RC_GROUP_MAP_SIZE - 1);
    for (n = 0; n < EXTC_RC_GROUP_MAP_SIZE; n++) {
        size_t k = (h + n) & (EXTC_RC_GROUP_MAP_SIZE - 1);
        ExtcRcGroupMap *e = &extc_rc_groupTab[k];
        if (e->p == p && e->gi != -2) {
            e->gi = gi;
            return;
        }
        if (e->gi == -2 && tomb == EXTC_RC_GROUP_MAP_SIZE) tomb = k;
        if (!e->p) {
            if (tomb != EXTC_RC_GROUP_MAP_SIZE) k = tomb;
            extc_rc_groupTab[k].p = p;
            extc_rc_groupTab[k].gi = gi;
            return;
        }
    }
    extc_rc_groupLost++;
}

/* Drop one address (its slot was reused by a stranger). The cell stays as a tombstone. */
__attribute__((unused)) static void extc_rc_groupErase(void *p) {
    size_t n;
    size_t h = (size_t)((((uintptr_t)p) >> 4) * (uintptr_t)0x9E3779B97F4A7C15ull) & (EXTC_RC_GROUP_MAP_SIZE - 1);
    for (n = 0; n < EXTC_RC_GROUP_MAP_SIZE; n++) {
        ExtcRcGroupMap *e = &extc_rc_groupTab[(h + n) & (EXTC_RC_GROUP_MAP_SIZE - 1)];
        if (!e->p) {
            return;
        }
        if (e->p == p && e->gi != -2) {
            e->gi = -2;
            return;
        }
    }
}

/* The certificate is usable in region r's marking round rid: sealed, unbroken, same region,
 * and sealed in an earlier round (a group finished mid-round waits for the next one). */
__attribute__((unused)) static ExtcRcGroup *extc_rc_groupForMark(ExtcRcRegion *r, void *o) {
    int32_t gi = extc_rc_groupFind(o);
    ExtcRcGroup *g = (ExtcRcGroup *)0;
    if (gi >= 0) {
        ExtcRcGroup *c = &extc_rc_groups[gi];
        if (c->sealed && !c->broken && c->region == r && ((int64_t)r->swId + 1) > c->sealRound) g = c;
    }
    return g;
}

/* Store hooks: called from every reference-store entry point. The owner form knows which
 * object holds the slot; the slot form recovers it from the slab (see the implementation
 * section, which sits after the slab lookup it needs). */
#if EXTC_RC_GROUP_MODE >= 3
/* Container arms check before the write lands: a sealed group covers all of its members, so clearing a reference into it or pointing it outside would make the
 * certificate unsound. The check reads the owner slab only, never the address table. */
#define EXTC_RC_GROUP_STORE(slot, v) extc_rc_groupStrictStore((slot), (void *)(v))
#define EXTC_RC_GROUP_STORE_OWNED(slot, v, owner) extc_rc_groupStrictStore((slot), (void *)(v))
#else
#define EXTC_RC_GROUP_STORE(slot, v) extc_rc_groupStoreSlot((slot), (void *)(v))
#define EXTC_RC_GROUP_STORE_OWNED(slot, v, owner) extc_rc_groupStoreOwned((owner), (void *)(v))
#endif

#else
#define EXTC_RC_GROUP_STORE(slot, v) ((void)0)
#define EXTC_RC_GROUP_STORE_OWNED(slot, v, owner) ((void)0)
#endif
#if EXTC_RC_GROUP_MODE < 3
/* Modes 0-2 have no container: the pop-side hook of the mark scan is a constant zero, and
 * the compiler folds it away. */
static inline int extc_rc_groupSkipPopped(ExtcRcRegion *r, ExtcRcSlab *sl) {
    (void)r;
    (void)sl;
    return 0;
}
static inline int extc_rc_groupSkipPoppedObj(ExtcRcRegion *r, void *o) {
    (void)r;
    (void)o;
    return 0;
}
#endif

/* The workload tags objects with a group id through this symbol; the id table lives with
 * the trace instrument (41-budget). Without the trace the prototype does not need the tag, so
 * a no-op definition keeps one workload source linkable against every arm. */
#if !EXTC_RC_TRACE
int64_t extc_rc_trGidSet(int64_t g) { return g; }
#endif

#if EXTC_RC_GROUP_MODE == 0
/* Mode 0 is the object-level baseline: the hooks exist (one workload source compiles against
 * every arm) and do nothing, so the baseline pays only the calls it would pay anyway. */
static void extc_rc_groupAlloc(void *p) {
    (void)p;
}
static void extc_rc_groupStoreSlot(void **slot, void *v) {
    (void)slot;
    (void)v;
}
static void extc_rc_groupStoreOwned(void *owner, void *v) {
    (void)owner;
    (void)v;
}
static void extc_rc_groupDump(void) {
}
static void extc_rc_groupRoundDump(ExtcRcRegion *r) {
    (void)r;
}
static int extc_rc_groupPushSkip(ExtcRcRegion *r, void *o) {
    (void)r;
    (void)o;
    return 0;
}
#endif
