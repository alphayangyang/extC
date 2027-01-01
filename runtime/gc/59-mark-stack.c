__attribute__((unused)) static void extc_rc_markPush(ExtcRcRegion *r, void *o) {
#if EXTC_RC_GROUP
    if (!extc_rc_groupPushSkip(r, (void *)((uintptr_t)o & ~(uintptr_t)1))) {
#endif
        if (r->msp == r->mscap) {
            size_t want = r->mscap ? r->mscap * 2 : 1024;
            void **grown = (void **)extc_rt_realloc(r->mstk, want * sizeof(void *));
            if (!grown) extc_rc_oops("mark stack allocation failed");
            r->mstk = grown;
            r->mscap = want;
        }
        r->mstk[r->msp++] = o;
#if EXTC_RC_GROUP
    }
#endif
}
/* Push fast path: when `mstk` still has room, push directly (removes "capacity check + call" from every child object). */
__attribute__((unused)) static inline void extc_rc_markPushFast(ExtcRcRegion *r, void *o) {
#if EXTC_RC_GROUP
    if (!extc_rc_groupPushSkip(r, o)) {
#endif
        __builtin_prefetch(o, 0, 1);
        if (r->msp < r->mscap) r->mstk[r->msp++] = o;
        else extc_rc_markPush(r, o);
#if EXTC_RC_GROUP
    }
#endif
}
/* Forced push: set the low bit. The pop side (`markStep`) sees the low bit and skips the "already marked so continue" dedup,
 * so **an object shaded by the barrier is also scanned once**, and its white children are not missed; the push volume is unchanged, so
 * `wbDebt` and the shade dedup semantics are unchanged word for word from good-17. */
__attribute__((unused)) static void extc_rc_markPushForce(ExtcRcRegion *r, void *o) {
    extc_rc_markPush(r, (void *)((uintptr_t)o | (uintptr_t)1));
}

/* Only a split during a stack drain can interrupt an active cursor. */
__attribute__((unused, noinline)) static void extc_rc_saveScan(ExtcRcRegion *r) {
    ExtcRcScanBlock *b = r->savedScans;
    if (!b || b->used == b->capacity) {
        size_t limit = (SIZE_MAX - sizeof(*b)) / sizeof(b->entries[0]);
        if (b && b->capacity > limit / 2) extc_rc_oops("scan stack overflow");
        size_t cap = b ? 2 * b->capacity : 8;
        ExtcRcScanBlock *next = (ExtcRcScanBlock *)extc_rt_malloc(sizeof(*b) + cap * sizeof(b->entries[0]));
        if (!next) extc_rc_oops("scan stack allocation failed");
        next->prev = b;
        next->capacity = cap;
        next->used = 0;
        r->savedScans = b = next;
    }
    struct ExtcRcCursor *c = &b->entries[b->used++];
    c->obj = r->scanObj;
    c->off = r->scanOff;
    c->desc = r->scanDesc;
}

__attribute__((unused)) static void extc_rc_restoreScan(ExtcRcRegion *r) {
    ExtcRcScanBlock *b = r->savedScans;
    const struct ExtcRcCursor *c = &b->entries[--b->used];
    r->scanObj = c->obj;
    r->scanOff = c->off;
    r->scanDesc = c->desc;
    if (!b->used) {
        r->savedScans = b->prev;
        extc_rt_free(b);
    }
}
