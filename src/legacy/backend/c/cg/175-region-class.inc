/**
 * @file 175-region-class.inc
 * @brief Per-region mixed specialisation: decide, per arena level, what kind of objects a region
 *        can hold, so the runtime can treat the regions of one program differently.
 *
 * A unit is either "acyclic" (the whole program provably cannot form a reference cycle, so the
 * collector can run without sweeping -- the event tier) or it is not (`unitAllAcyclic` in
 * `210-criterion-d.inc`). That is a **unit-wide** verdict, and it is the right one for turning
 * the sweeping machinery off, because a cycle can only be broken by a sweep and one cyclic
 * region is enough to need it. It is the wrong granularity for everything else: a program that
 * keeps one linked list (cyclic) and a million `struct point`s (no reference field at all) pays
 * the **object scan** of the pointer-free region for nothing.
 *
 * This section classifies each arena level (`rid`: the value handed to `extc_rc_regionOf` and
 * stored in `ExtcRcRegion.rid`) into one of three classes, from the **allocation points** that
 * can land a value in that level's region:
 *
 *   - `EXTC_REGCLS_CYCLIC` (0): some object there may take part in a reference cycle, or nothing
 *     is known about the level. The runtime scans it exactly as it always did.
 *   - `EXTC_REGCLS_ACYCLIC` (1): every object there has a cycle-free type, but some have
 *     reference fields. Recorded and reported; the runtime keeps the general scan (see
 *     "Soundness boundaries" below for why this buys no shortcut yet).
 *   - `EXTC_REGCLS_NOSCAN` (2): **no** object there has a reference field, so the marker can
 *     blacken it where it finds it instead of pushing it for a scan that would find nothing.
 *
 * What the NOSCAN class buys: `markBegin`'s root loop and `pinSeed` (the two cold, per-round
 * entry points) call `extc_rc_markBlackInPlace` instead of `markPush`, which writes the mark bit,
 * counts `nMark`/`markedBytes`/`markWork` exactly as the pop side would, and returns -- no mark
 * stack traffic, and no pop (slab lookup + slot arithmetic + descriptor lookup). Equivalence with
 * the general path is exact: for such an object the pop side reaches `if (!t) continue;`
 * (`rt/60-mark.inc`) after doing nothing but those same account updates, and an object with no
 * reference field has no children to push.
 *
 * Where the class comes from: each governed allocation point (`new`, `new T[n]`, `alloc<T>(n)` --
 * the three places that call `rcAllocCore`) records its arena level and its allocated type. A
 * level is NOSCAN only when **every** recorded point at that level has `RC_NO_REFS` (the same
 * predicate that decides the allocation descriptor is `(const ExtcRcType *)0`), so the two cannot
 * disagree. "May take part in a cycle" is `planTypeGraphAcyclic` (the checker's type graph,
 * Feature #2 part A): a type whose graph edge set cannot reach itself.
 *
 * Soundness boundaries (each is a decision, not an oversight):
 *   - **A level with no recorded allocation point is CYCLIC.** Silence is not evidence: a callee
 *     that allocates with a caller-supplied home arena (`ARENA_HOME`, -1) puts objects into a region
 *     whose own code has no `new` at that level.
 *   - **`ARENA_HOME` (-1), level 0 and level 1 share one verdict.** `ARENA_HOME` resolves to
 *     `(*__extc_home)`, which the entry function sets to `&__extc_a[1]` -- the storage level 1 names
 *     -- so inside one frame one region can receive objects recorded under either id, and only the
 *     call that creates the region fixes its class. An unset level reads as 0, so 0 joins the group,
 *     and a coroutine frame has the same alias as `frame->arena1`. The group is table slot 32
 *   - **A thread-local (parallel) function disables the table.** On the `parallel::run` chain every
 *     level allocates into the one thread-local arena, so a level no longer names a region.
 *   - **A sharded or otherwise dynamiced rid disables the whole table.** With
 *     `EXTC_RC_NSHARD > 1` the region id is `lvl * nShard + k` at run time, so a compile-time
 *     level index no longer names the region that gets the objects; the table is then emitted as
 *     all-CYCLIC (`cgRegClsEmit` returns 0 entries). Same for a level outside the bitmap.
 *   - **The ACYCLIC class is not used to skip a scan.** A region whose objects are all acyclic can
 *     still be reached from a cycle in *another* region (a cross-region edge into it is recorded in
 *     `rsbit`, but nothing makes those in-edges all dead), so "cannot host a cycle" does not imply
 *     "cannot be garbage", and it does not let either the sweep or the sweep-elision relax. What it
 *     would take is per-region holder counting, and a store site cannot name the region of the
 *     object it writes into at compile time (a `ref` parameter's arena is decided by the caller),
 *     so that would add a runtime region lookup to every store -- rejected, not deferred.
 *   - **No per-child fast path.** The scan loop is pinned by `tools/check_mark_batch.py`; a
 *     per-child class test would add a branch to the one loop whose shape buys the latency. The
 *     specialisation therefore sits only at the cold entry points.
 *
 * Diagnostics: `EXTC_DBG_REGIONCLS=1` prints one `[regcls]` line per classified level plus a
 * summary at the end of the pass (see `cgRegClsEmit`), and changes no output.
 */

/* The three classes. Their numeric values are what the emitted table carries and what
 * `extc_rc_regionNew` compares against, so they are part of the product, not an internal enum:
 * 0 means "the runtime does nothing special", which is also the value a zero-initialised region
 * and every unknown level get. */
#define EXTC_REGCLS_CYCLIC  0
#define EXTC_REGCLS_ACYCLIC 1
#define EXTC_REGCLS_NOSCAN  2

/** @brief The number of numeric arena levels the class table describes (0..31). */
#define EXTC_REGCLS_LEVELS 32
/** @brief The table slot of the `ARENA_HOME` (-1) group, next to the 32 numeric levels. */
#define EXTC_REGCLS_HOME_SLOT EXTC_REGCLS_LEVELS
/** @brief The number of entries in the emitted table (32 levels plus the home group). */
#define EXTC_REGCLS_N (EXTC_REGCLS_LEVELS + 1)

/**
 * @brief The bit that stands for one arena level in the accumulate bitmaps.
 *
 * `ARENA_HOME` is -1 and cannot be a bit index, so it gets the one bit above the numeric levels;
 * `uint64_t` because the group needs 33 of them.
 *
 * @param lvl  The arena level, possibly `ARENA_HOME`.
 * @return     The bit for that level.
 */
static uint64_t cgRegClsBit(int lvl) {
    return lvl < 0 ? ((uint64_t)1 << EXTC_REGCLS_HOME_SLOT) : ((uint64_t)1 << lvl);
}

/**
 * @brief The bits whose verdicts one table slot has to share.
 *
 * `ARENA_HOME`, 0 and 1 name one address inside a frame (see the file comment), so a slot cannot
 * answer for itself without answering for the other two; every other level stands alone.
 *
 * @param lvl  The arena level, possibly `ARENA_HOME`.
 * @return     The bit mask of the group the level belongs to.
 */
static uint64_t cgRegClsGroup(int lvl) {
    if (lvl < 0 || lvl == 0 || lvl == 1)
        return cgRegClsBit(ARENA_HOME) | cgRegClsBit(0) | cgRegClsBit(1);
    return cgRegClsBit(lvl);
}

/**
 * @brief Record one governed allocation point for the class of its arena level.
 *
 * Called from the three sites that reach `rcAllocCore` (`exNew` for one `T`, `exNew` for `new
 * `T[n]`, and `alloc<T>(n)`), with the **allocated** type -- for a block that is the element type,
 * because the slot layout the marker sees is one element repeated.
 *
 * Three separate bits per level, not one class written on the spot: the class is a conjunction
 * over every point at the level, so the first point cannot decide it. `rcRegSeen` is what keeps a
 * level with no point at all out of the NOSCAN class.
 *
 * @param g    The generator; `rcRegSeen`/`rcRegPtr`/`rcRegCyc` are accumulated in it.
 * @param lvl  The arena level the allocation goes to (`planArenaLevel` of the site).
 * @param t    The allocated type (an element type for a block); NULL means "not known", which is
 *             classified conservatively.
 */
static void cgRegClsNote(CG *g, int lvl, Type *t) {
    if (!g->rc.reclaim) return;
    if (lvl != ARENA_HOME && (lvl < 0 || lvl >= EXTC_REGCLS_LEVELS)) {
        /* A level the bitmap cannot name: no level may be called NOSCAN on the strength of the
         * levels that were recorded (the same reason a sharded rid disables the table). */
        g->rcRegDyn = 1;
        return;
    }
    const uint64_t bit = cgRegClsBit(lvl);
    g->rcRegSeen |= bit;
    /* "Has a reference field" is the allocation descriptor's own predicate: a point whose
     * descriptor is `(const ExtcRcType *)0` reports `RC_NO_REFS` here too, so the runtime's
     * `if (!t) continue;` and this class can never disagree. */
    const bool refs = !t || rcScanType(g, t, 0) != RC_NO_REFS;
    if (!refs) return;                       /* pointer-free: no cycle either, nothing else to record */
    g->rcRegPtr |= bit;
    if (!t || !planTypeGraphAcyclic(t)) g->rcRegCyc |= bit;
}

/**
 * @brief The class of one arena level.
 *
 * @param g    The generator; the accumulate bits are read, never written.
 * @param lvl  The arena level.
 * @return     `EXTC_REGCLS_CYCLIC`, `EXTC_REGCLS_ACYCLIC` or `EXTC_REGCLS_NOSCAN`.
 */
static int cgRegClsOf(const CG *g, int lvl) {
    if (g->rcRegDyn) return EXTC_REGCLS_CYCLIC;
    if (lvl != ARENA_HOME && (lvl < 0 || lvl >= EXTC_REGCLS_LEVELS)) return EXTC_REGCLS_CYCLIC;
    /* `ARENA_HOME` (-1), 0 and 1 are **the same address inside one frame**: `ARENA_HOME` resolves to
     * `(*__extc_home)`, which the entry function sets to `&__extc_a[1]` -- exactly the storage
     * `planArenaLevel == 1` names, and an unset level reads as 0. A region is claimed by the
     * address, so one region can receive objects recorded under any of the three, and whichever
     * call creates it fixes its class: they must share one (conservative) verdict. A coroutine
     * frame has the same alias as `frame->arena1`, so the rule covers that too. */
    const uint64_t bit = cgRegClsGroup(lvl);
    if (!(g->rcRegSeen & bit)) return EXTC_REGCLS_CYCLIC;   /* silence is not evidence */
    if (g->rcRegCyc & bit) return EXTC_REGCLS_CYCLIC;
    if (g->rcRegPtr & bit) return EXTC_REGCLS_ACYCLIC;
    return EXTC_REGCLS_NOSCAN;
}

/**
 * @brief The name of a class, for the diagnostic.
 *
 * @param cls  One of the three class constants.
 * @return     A static string; `"?"` for a value that is not a class.
 */
static const char *cgRegClsName(int cls) {
    switch (cls) {
    case EXTC_REGCLS_CYCLIC:  return "cyclic";
    case EXTC_REGCLS_ACYCLIC: return "acyclic";
    case EXTC_REGCLS_NOSCAN:  return "noscan";
    default:                  return "?";
    }
}


/** @brief Walk state for `cgRegClsScan`: the generator the notes are recorded in. */
typedef struct { CG *g; } RegClsWalk;

/** @brief Expression callback of the class scan; declared first for the visitor below. */
static bool regClsScanExpr(void *ctx, Expr *e);

/**
 * @brief Statement callback of the class scan: descend with the one shared walker.
 *
 * @param ctx  The `RegClsWalk`.
 * @param s    The child statement.
 * @return     Always true: the scan never stops early.
 */
static bool regClsScanStmt(void *ctx, Stmt *s) {
    if (!s) return true;
    AstVisit v = { regClsScanExpr, regClsScanStmt, ctx };
    return astWalkStmtChildren(s, &v);
}

/**
 * @brief Expression callback of the class scan: note every governed allocation point, keep walking.
 *
 * The three "exactly the sites `exNew`/`exGencall` route through a region" rules are copied from
 * `rcAllocInExpr` (`cg/200-region-reclaim.inc`) and from `exNew`'s block condition; they must stay
 * the same three, or the classes would describe a set of objects the runtime does not actually
 * place there. Being wider than the emission is the safe direction (a level that never gets the
 * objects is classified CYCLIC and loses only the specialisation); being narrower is not.
 *
 * @param ctx  The `RegClsWalk`.
 * @param e    The child expression.
 * @return     Always true.
 */
static bool regClsScanExpr(void *ctx, Expr *e) {
    RegClsWalk *w = (RegClsWalk *)ctx;
    if (!e) return true;
    if (e->kind == EX_NEW) {
        if (!e->u.new_.count) {
            cgRegClsNote(w->g, planArenaLevel(e), e->u.new_.type);
        } else {
            /* A block is an rc slot at the function-body level, or anywhere when its element type
             * holds references (see the note at `exNew`). */
            Type *et = rcBlockElem(w->g, e->u.new_.type);
            if (planArenaLevel(e) == 1 || rcScanType(w->g, et, 0) != RC_NO_REFS)
                cgRegClsNote(w->g, planArenaLevel(e), et);
        }
    } else if (e->kind == EX_GENCALL && e->u.gencall.name &&
               strcmp(e->u.gencall.name, "alloc") == 0 && e->u.gencall.targs.len > 0) {
        cgRegClsNote(w->g, planArenaLevel(e), *(Type **)vecAt(&e->u.gencall.targs, 0));
    }
    AstVisit v = { regClsScanExpr, regClsScanStmt, ctx };
    return astWalkExprChildren(e, &v);
}

/**
 * @brief Walk every body the product will contain and record its allocation points.
 *
 * The set is the same one `rcPlanDecide` uses to decide "this unit has reclamation work" -- the
 * pruned function list `g->funcs`, the method bodies of the generic instances and the global
 * initializers -- so a `new` that exists only in a dead function cannot make a live region look
 * pointer-free (which it could not anyway: the scan can only add reference-carrying sites).
 *
 * Runs before the runtime text is emitted and reads the checked AST, not the emitted text, so it is
 * independent of the emission order above it.
 *
 * @param g  The generator; the class bitmaps are accumulated in it.
 * @param m  The checked module.
 */
static void cgRegClsScan(CG *g, Module *m) {
    if (!g->rc.reclaim) return;
    RegClsWalk w = { g };
    for (size_t i = 0; i < g->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&g->funcs, i);
        /* On the `parallel::run` chain every level allocates into one thread-local arena, so the
         * level does not name a region: no level may claim a class for the whole unit. */
        if (f && planParTlsArena(f)) { g->rcRegDyn = 1; return; }
        if (f && f->body) regClsScanStmt(&w, f->body);
    }
    for (size_t i = 0; i < g->insts.len; i++) {
        Type *it = *(Type **)vecAt(&g->insts, i);
        if (!it || it->kind != TY_GENERIC || !it->sdef) continue;
        SubCtx sv = substEnter(g, it);
        for (size_t j = 0; j < it->sdef->methods.len; j++) {
            FuncDef *md = *(FuncDef **)vecAt(&it->sdef->methods, j);
            if (md && planUsed(md) && md->body) regClsScanStmt(&w, md->body);
        }
        substLeave(g, sv);
    }
    for (size_t i = 0; i < m->globals.len; i++) {
        GlobalDef *gd = *(GlobalDef **)vecAt(&m->globals, i);
        if (gd && gd->init) regClsScanExpr(&w, gd->init);
    }
}
/**
 * @brief Turn the accumulated class bits into the table the runtime reads, and report them.
 *
 * Returns 0 (and therefore emits no table) when the classes cannot be trusted as a whole: the
 * unit sharded its regions (`EXTC_RC_NSHARD > 1` makes the rid `lvl * nShard + k` at run time) or
 * some level fell outside the bitmap. Every region is then classified CYCLIC by
 * `extc_rc_regionNew`'s bounds check, which is the pre-Feature-2 behaviour exactly.
 *
 * With `EXTC_DBG_REGIONCLS=1` it prints one line per level and one summary line; the output is a
 * diagnostic and changes no emitted byte.
 *
 * @param g    The generator.
 * @param out  Filled with the class of every level and of the home group (`EXTC_REGCLS_N`
 *             entries) when the return value is not 0. Untouched otherwise.
 * @return     The number of entries written (0 or `EXTC_REGCLS_N`).
 */
static int cgRegClsEmit(CG *g, int32_t *out) {
    if (!g->rc.reclaim) return 0;
    /* `EXTC_NO_REGION_CLS=1`: emit no table, so every region is CYCLIC and the runtime takes the
     * general path -- the pre-Feature-2 product. This is the A/B lever of
     * `tests/reclaim-acyclic/gate.sh` (identical stdout, no worse memory) and the red injection for
     * the class computation itself. */
    if (dbgOn("EXTC_NO_REGION_CLS")) return 0;
    /* Sharded regions: the rid is arithmetic (`lvl * nShard + k`) and a level index no longer
     * names the region that receives the objects -- see the file comment. */
    const bool trustworthy = !g->rcRegDyn && g->rc.nShard <= 1;
    int n = 0;
    if (trustworthy) {
        for (int lvl = 0; lvl < EXTC_REGCLS_LEVELS; lvl++) out[lvl] = cgRegClsOf(g, lvl);
        out[EXTC_REGCLS_HOME_SLOT] = cgRegClsOf(g, ARENA_HOME);
        n = EXTC_REGCLS_N;
    }
    if (dbgOn("EXTC_DBG_REGIONCLS")) {
        int cnt[3] = {0, 0, 0};
        for (int i = 0; i <= EXTC_REGCLS_LEVELS; i++) {
            const int lvl = (i == EXTC_REGCLS_HOME_SLOT) ? ARENA_HOME : i;
            const uint64_t bit = cgRegClsGroup(lvl);
            if (!(g->rcRegSeen & bit) && trustworthy) continue;
            const int cls = trustworthy ? cgRegClsOf(g, lvl) : EXTC_REGCLS_CYCLIC;
            char label[32];
            if (lvl == ARENA_HOME) snprintf(label, sizeof label, "home");
            else snprintf(label, sizeof label, "level %d", lvl);
            fprintf(stderr, "[regcls] %s cls=%s ptr=%d cyc=%d seen=%d\n", label,
                    cgRegClsName(cls), (g->rcRegPtr & bit) ? 1 : 0,
                    (g->rcRegCyc & bit) ? 1 : 0, (g->rcRegSeen & bit) ? 1 : 0);
            cnt[cls]++;
        }
        const char *why = "ok";
        if (g->rc.nShard > 1) why = "shard";
        else if (g->rcRegDyn) why = "dynamic";
        fprintf(stderr, "[regcls] entries=%d noscan=%d acyclic=%d cyclic=%d trustworthy=%d why=%s\n",
                n, cnt[EXTC_REGCLS_NOSCAN], cnt[EXTC_REGCLS_ACYCLIC], cnt[EXTC_REGCLS_CYCLIC],
                (int)trustworthy, why);
    }
    return n;
}
