/* ==================== Reclamation: static root tables and sweep triggers ====================
 *
 * The trigger point is an **allocation point** (`new T` / `new [N]T` / `alloc<T>(n)` /
 * `@overwrite`), where codegen statically emits two things:
 *
 *   1. A type descriptor `ExtcRcType`: the offsets at which the reference slots of this
 *      allocation point's type live. It is stored into the slot and travels with the object, and
 *      marking follows pointer fields through the **object's own** descriptor (obligation 4 of
 *      the sweep).
 *   2. A root table: the **values** of the reference slots that are live at this moment (which
 *      slots are live is something the compiler knows).
 *
 * Root tables come from **lexical scope**: declaring a storage that contains references
 * registers each of its leaf reference slots in `rcRoots` (`a[i].f` is expanded like that -- a
 * C-level array is a root too), and leaving the block truncates the registrations. So the root
 * table at any trigger point is: locals of the enclosing blocks that are still live + this
 * function's parameters + the globals.
 *
 * Two safety directions:
 *  - **Emit no trigger at all while the root table is incomplete** (`rc.rootsUnreliable`):
 *    skipping a sweep is better than missing a root and freeing a live object. Storage that
 *    cannot be expanded statically, such as enum payloads, generic enums and coroutine frames,
 *    counts as incomplete.
 *  - An offset entry count above 32 (EXTC_RC_MARK_PUSH_STEP territory) is treated as
 *    incomplete too: a wider descriptor would let one pop push an unbounded number of
 *    children inside one bounded step (see rcEmitTypeDesc).
 *
 * A third safety direction (the **C hole**: the root table is complete but a calling frame still
 * holds a live reference):
 *
 *  - **Sweep only a region this frame owns** (`rcFrameOwnsArena` / `frameOwned` in
 *    `rcAllocCore`). The static root table is **lexical**: it covers this frame's locals and the
 *    globals and **structurally cannot see the live references of the other frames on the call
 *    stack**. The home arena (`(*__extc_home)`) is handed down from the caller and the
 *    thread-local arena (`extc_tls_arena`) is shared by a whole worker call chain -- when an
 *    inner frame allocates into either, an object in that region may also be pointed at by an
 *    **outer frame's** locals; one trigger from the inner frame would then use a root table built
 *    only from its own lexical scope, an **incomplete** seed, and free a whole live subtree as
 *    garbage (observed: `nroots=0`, and **every one** of the 65537 freed slots had `hold>0`).
 *    Therefore a region this frame does not own gets no trigger at all. This frame's own block
 *    arena (`&__extc_a[lvl]`, lvl >= 1) still triggers as usual: an outer frame cannot obtain a
 *    reference into it (the checker blocks cross-frame storage, and a value that escapes is
 *    placed in the **home arena** when it is allocated), so this frame's root table is complete
 *    for it -- which is also why the sweeping capability is not disabled as a whole.
 *
 *    **Taking part of that capability back (subsets A+B)**:
 *    - **A -- `main` is the home-arena exception**: `main` has no caller and its home arena is
 *      its own `&__extc_a[1]` (the `__extc_home = &__extc_a[1]` line in `genFunc`) => the root
 *      table is complete for it, and `rcFrameOwnsArena` returns true for `ARENA_HOME` in `main`.
 *    - **B -- owed flag + owner settlement**: every other function's home arena belongs to the
 *      **frame that owns it**. An inner frame does not sweep that region and only records "one
 *      collection owed" (`rcEmitOwe` => the runtime `extc_rc_owe`, whose bookkeeping carries the
 *      `shouldSweep` pressure test); the owning frame settles it with its own static root table
 *      **before its next call** (`rcEmitOwedCheck` => `extc_rc_checkOwed`).
 *
 *    **The soundness invariant of B (this is its whole justification)**: when a collection
 *    happens the collector must have no active callee subtree -- at that moment its static root
 *    table (this frame's locals + parameters + globals) is a **complete** seed. So a settlement
 *    point can only sit before the call where "the previous batch of callees has returned and
 *    the next has not been entered"; for the same reason a frame-level "roots unreliable" marker
 *    is **not** needed (that is only required by a whole runtime root stack). An owed flag that is
 *    never settled (the owner never calls again) makes that region wait for frame destruction --
 *    a looser bound, not a dangling pointer.
 *
 *    The cost, stated as it is: shapes that only allocate into the home arena and whose owner
 *    never calls again afterwards (`hole_c`, the one-shot entry of `persist_nodes`) still wait for
 *    frame destruction; a shape where the owner repeatedly calls callees in a loop
 *    (`bench/stress/stress.extc`) still peaks at 10.86-10.92 MB.
 *
 * A view (`slice<T>` / `mut slice<T>`) is not a root: its `data` points into an arena, a plate or
 * C storage, and rc slots are only produced by `new T` / `new [N]T` / `alloc<T>(n)` /
 * `@overwrite`, none of which produces a view.
 */

/* How reference slots are distributed in a type. */
typedef enum {
    RC_NO_REFS,       /* no reference slots inside */
    RC_LEAF_REFS,     /* reference slots can be enumerated statically (structs and fixed-length arrays expand
     * recursively) */
    RC_CONSERVATIVE   /* not enumerable (enum payloads, generic enums, type parameters, ...) => do not trust the root
     * table */
} RcScan;

static RcScan rcScanType(CG *g, Type *t, int depth);

/**
 * @brief Scan a struct's fields: a conservative field makes the whole struct conservative, and a
 *        field with references makes the whole struct have references.
 *
 * @param g       The generator.
 * @param fields  The `FieldDef*` vector.
 * @param depth   Recursion depth, guarding against type cycles.
 * @return        The struct's reference-slot distribution.
 */
static RcScan rcScanFields(CG *g, Vec *fields, int depth) {
    bool any = false;
    for (size_t i = 0; i < fields->len; i++) {
        FieldDef *fd = *(FieldDef **)vecAt(fields, i);
        RcScan s = rcScanType(g, fd->type, depth + 1);
        if (s == RC_CONSERVATIVE) return RC_CONSERVATIVE;
        if (s == RC_LEAF_REFS) any = true;
    }
    return any ? RC_LEAF_REFS : RC_NO_REFS;
}

/**
 * @brief Determine whether a type contains reference slots and whether it can be enumerated
 *        statically.
 *
 * A view counts as having no reference slots (see the block comment above); a generic struct
 * instance enters the instance context before its fields are scanned; an enum's or a generic
 * enum's payload is not expanded => conservative.
 *
 * @param g      The generator (supplies the instantiation context).
 * @param t      The type to scan; NULL counts as conservative.
 * @param depth  Recursion depth, guarding against cycles.
 * @return       The reference-slot distribution.
 */
static RcScan rcScanType(CG *g, Type *t, int depth) {
    if (!t || depth > 16) return RC_CONSERVATIVE;
    t = subst(g, t);
    if (!t) return RC_CONSERVATIVE;
    switch (t->kind) {
    case TY_REF:
        return RC_LEAF_REFS;
    case TY_VOID: case TY_BUILTIN: case TY_FN: case TY_DYN:
    case TY_PARAM: case TY_ERROR: case TY_UNRESOLVED:
        return RC_NO_REFS;
    case TY_ANY:
        /* What a dynamic value holds is not visible here, so no offset table can describe it. */
        return RC_CONSERVATIVE;
    case TY_ENUM:
        return RC_CONSERVATIVE;      /* A variant payload may carry references and cannot be expanded statically => do not trust the
     * root table */
    case TY_ARRAY:
        return rcScanType(g, t->inner, depth + 1);
    case TY_STRUCT:
        return rcScanFields(g, &t->sdef->fields, depth);
    case TY_GENERIC: {
        if (isView(t)) return RC_NO_REFS;
        if (!t->sdef) return RC_CONSERVATIVE;
        /* A pool/plate container's elements live on the container's own plate and **not in the C
         * struct's fields** (`pool<ref node>` and `vector<ref node>` element references are exactly
         * this): the descriptor fields are three views and the elements are written as bare slots
         * on the plate. When the field scan finds **not one reference leaf**, this descriptor has
         * no reference slots of its own -- the root table owes nothing here and a trigger is
         * emitted as usual; references inside elements are the responsibility of the write-site
         * barrier (`storeRefSlot` accounts by slot when it can find an rc slot and otherwise pins
         * the value as a root). Only when references are **also** visible in the fields (inline
         * arrays, structs embedded by value) does the type still count as not enumerable, going
         * down the conservative path of `rcEnumRootable`. */
        bool targRefs = false;
        for (size_t i = 0; i < t->targs.len; i++) {
            if (rcScanType(g, *(Type **)vecAt(&t->targs, i), depth + 1) != RC_NO_REFS) {
                targRefs = true;
                break;
            }
        }
        SubCtx sv = substEnter(g, t);
        RcScan s = rcScanFields(g, &t->sdef->fields, depth);
        substLeave(g, sv);
        if (targRefs && s != RC_NO_REFS) return RC_CONSERVATIVE;
        return s;
    }
    /* kind-default: only the kinds listed above take part in "has reference slots"; any new kind
     * may hide a reference, so falling through to here counts as not enumerable (do not trust the
     * root table), which is the safe direction. */
    default:
        return RC_CONSERVATIVE;
    }
}

/**
 * @brief Does this type contain reference slots at all? (`rcScanType != RC_NO_REFS`, so the
 *        "cannot be enumerated" answer also counts.)
 *
 * `genViewCopier` needs this question earlier in the file than `rcScanType` is defined; the
 * declaration there and this definition are one pair.
 *
 * @param g  The generator (supplies the instantiation context).
 * @param t  The type to ask about.
 * @return   True when a byte copy of this type carries reference words.
 */
static bool typeHasRefSlots(CG *g, Type *t) { return rcScanType(g, t, 0) != RC_NO_REFS; }
/**
 * @brief Are this type's reference leaves enumerable? (`rcScanType == RC_LEAF_REFS`, so the
 *        conservative "cannot be enumerated" answer is **not** included.)
 *
 * The whole-block copy primitive asks this before the byte move: only an enumerable element type
 * has leaf offsets, so only it can undo the destination's old values (one decrement per leaf, the
 * mirror of the increment the copy pass adds afterwards). A conservative element type keeps the
 * increment-only direction -- over-retain rather than guess an offset.
 *
 * @param g  The generator (supplies the instantiation context).
 * @param t  The type to ask about.
 * @return   True when the reference leaves of this type can be enumerated statically.
 */
static bool typeRefsEnumerable(CG *g, Type *t) { return rcScanType(g, t, 0) == RC_LEAF_REFS; }

/**
 * @brief Collect a type's reference leaf slots as "relative offset" C constant expressions.
 *
 * The expressions are written with `offsetof` / `sizeof` (the layout is not computed here: a
 * wrong computation silently misses a mark), arrays are expanded per element and nested structs
 * add their offsets.
 *
 * @param g      The generator.
 * @param t      The type to expand.
 * @param base   The current sub-object's offset expression; the top level passes an empty string
 *               meaning 0.
 * @param out    A `const char *` vector that receives the offset expression of every reference
 *               slot.
 * @param depth  Recursion depth, guarding against cycles.
 */
static void rcCollectOffsets(CG *g, Type *t, const char *base, Vec *out, int depth) {
    if (!t || depth > 16 || out->len > 4096) return;
    t = subst(g, t);
    if (!t) return;
    switch (t->kind) {
    case TY_REF:
        *(const char **)vecPush(out) = (*base) ? base : "0u";
        return;
    case TY_ARRAY: {
        Type *e = subst(g, t->inner);
        /* A fixed-length array is `struct { T data[N]; }` in C (see the array type's emission), so the
         * element offset starts at `offsetof(array type, data)`. */
        const char *d = (*base) ? arenaPrintf(g->arena, "(%s + offsetof(%s, data))",
                                              base, cType(g, t))
                                : arenaPrintf(g->arena, "offsetof(%s, data)", cType(g, t));
        for (int64_t i = 0; i < t->asize && out->len <= 4096; i++) {
            const char *off = arenaPrintf(g->arena, "(uint32_t)(%s + %lld * sizeof(%s))",
                                          d, (long long)i, cType(g, e));
            rcCollectOffsets(g, e, off, out, depth + 1);
        }
        return;
    }
    case TY_STRUCT: {
        const char *cn = cType(g, t);
        for (size_t i = 0; i < t->sdef->fields.len && out->len <= 4096; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
            const char *off = (*base)
                ? arenaPrintf(g->arena, "(%s + offsetof(%s, %s))", base, cn, fd->name)
                : arenaPrintf(g->arena, "offsetof(%s, %s)", cn, fd->name);
            rcCollectOffsets(g, fd->type, off, out, depth + 1);
        }
        return;
    }
    case TY_GENERIC:
        if (isView(t) || !t->sdef) return;
        SubCtx sv = substEnter(g, t);
        {
            const char *cn = cType(g, t);
            for (size_t i = 0; i < t->sdef->fields.len && out->len <= 4096; i++) {
                FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
                const char *off = (*base)
                    ? arenaPrintf(g->arena, "(%s + offsetof(%s, %s))", base, cn, fd->name)
                    : arenaPrintf(g->arena, "offsetof(%s, %s)", cn, fd->name);
                rcCollectOffsets(g, fd->type, off, out, depth + 1);
            }
        }
        substLeave(g, sv);
        return;
    /* kind-default: offsets only recurse through the REF / ARRAY / STRUCT / GENERIC shapes; the
     * other kinds have no reference slots to collect. A new kind that contains reference slots
     * must add a case here and must not slide through the default. */
    default:
        return;
    }
}

/**
 * @brief The element type of a repeated block: a fixed C array is contiguous, so descend the
 *        top-level array layers and the rest is what the block repeats.
 *
 * @param g  The generator (supplies the instantiation context).
 * @param t  The block's declared type.
 * @return   The innermost non-array type (t itself when it is not an array).
 */
static Type *rcBlockElem(CG *g, Type *t) {
    t = subst(g, t);
    while (t && t->kind == TY_ARRAY) t = subst(g, t->inner);
    return t;
}

/**
 * @brief Emit a **repeated** descriptor for a block of elements and return a C expression for it.
 *
 * `t` is the element type: off[] holds one element's reference leaf offsets and the slot repeats
 * them every `sizeof(T)` bytes. The runtime derives the element count from the slot size, so a
 * dynamic `new T[n]` / `alloc<T>(n)` -- whose n is a runtime value -- gets an exact map instead of
 * the conservative word scan. Returns `(const ExtcRcType *)0` when the element has no reference
 * fields and `EXTC_RC_CONSERVATIVE` when its layout cannot be enumerated or has more than 32
 * reference fields (the same fan-out cap as `rcEmitTypeDesc`).
 *
 * Deduplicated like `rcEmitTypeDesc`: the key is the stride expression followed by the
 * offset-table text, so one element layout keeps one file-scope descriptor.
 *
 * @param g  The generator; the caller has already checked `rc.reclaim`.
 * @param t  The element type of the block.
 * @return   A C expression pointing at an `ExtcRcType`.
 */
static const char *rcEmitStridedDesc(CG *g, Type *t) {
    Vec offs;
    vecInit(&offs, g->arena, sizeof(const char *));
    rcCollectOffsets(g, t, "", &offs, 0);
    if (offs.len == 0) return "(const ExtcRcType *)0";
    if (offs.len > 32) return "((const ExtcRcType *)-1)";
    const char *stride = arenaPrintf(g->arena, "(uint32_t)sizeof(%s)", cType(g, t));
    Buf b;
    bufInit(&b, g->arena);
    for (size_t i = 0; i < offs.len; i++) {
        if (i) bufPuts(&b, ", ");
        bufPrintf(&b, "%s", *(const char **)vecAt(&offs, i));
    }
    const char *offsets = bufCstr(&b);
    const char *key = arenaPrintf(g->arena, "%s|%s", stride, offsets);
    int id = -1;
    for (size_t i = 0; i < g->rcDescKeys.len; i++) {
        if (strcmp(*(const char **)vecAt(&g->rcDescKeys, i), key) == 0) { id = (int)i; break; }
    }
    if (id < 0) {
        id = (int)g->rcDescKeys.len;
        *(const char **)vecPush(&g->rcDescKeys) = key;
        bufPrintf(&g->rcDesc,
                  "__attribute__((unused)) static const uint32_t __extc_rco%d[] = { %s };\n"
                  "__attribute__((unused)) static const ExtcRcType __extc_rct%d = { %zuu, __extc_rco%d, %s };\n",
                  id, offsets, id, offs.len, id, stride);
    }
    return arenaPrintf(g->arena, "&__extc_rct%d", id);
}

/**
 * @brief Emit the type descriptor for one allocation and return a C expression pointing at it.
 *
 * No reference slots => `(const ExtcRcType *)0` (marking stops at this object); not enumerable =>
 * `EXTC_RC_CONSERVATIVE` (marking scans every word of the slot); a fixed-length array is a block,
 * so it gets a repeated descriptor from `rcEmitStridedDesc` instead of one entry per element.
 *
 * The descriptor is a **file-scope static const** written into `g->rcDesc` and spliced into the
 * unit before the function bodies like any other on-demand definition (the address has static
 * storage duration, so it fits in the slot). Deduplicated by the offset-table text: one type is
 * emitted once even when it appears at many allocation points -- one per point would pile
 * isomorphic descriptors into the same slab's type table and make the allocation path's `typeIdx`
 * scan them linearly (about 40 Ir per allocation across the eight node-allocation points of
 * `shard_bands`, a third of that shape's cost).
 *
 * @param g  The generator; returns an empty descriptor while `rc.reclaim` is off.
 * @param t  The allocated type.
 * @return   A C expression pointing at an `ExtcRcType`.
 */
static const char *rcEmitTypeDesc(CG *g, Type *t) {
    if (!g->rc.reclaim || g->prefixBlk == 0) return "(const ExtcRcType *)0";
    RcScan sc = rcScanType(g, t, 0);
    if (sc == RC_NO_REFS) return "(const ExtcRcType *)0";
    if (sc == RC_CONSERVATIVE) return "((const ExtcRcType *)-1)";
    /* A fixed-length array is a block of contiguous elements: one repeated descriptor expresses
     * every element (and stays under the 32-entry fan-out cap however long the array is). */
    if (t->kind == TY_ARRAY) return rcEmitStridedDesc(g, rcBlockElem(g, t));
    Vec offs;
    vecInit(&offs, g->arena, sizeof(const char *));
    rcCollectOffsets(g, t, "", &offs, 0);
    if (offs.len == 0) return "(const ExtcRcType *)0";
    /* Fan-out limit: a descriptor with more entries falls back to the conservative scan.
     * The number is a **pause contract** constant, not a formatting choice. One bounded step
     * pops at most EXTC_RC_MARK_STEP_POP_MAX objects and the step push cap charges the
     * children it pushes once per batch, so the pushes a single pop can add must be a
     * compile-time constant: 32 makes the worst case of a bounded step about 8k pushes
     * (200 x 32 + EXTC_RC_MARK_PUSH_STEP) instead of 200 x 4096. A struct with more than 32
     * reference fields keeps working through the conservative scan, which walks every word
     * of the slot and is bounded by EXTC_RC_SCAN_CHUNK per step, at the cost of retaining
     * values that happen to look like pointers. */
    if (offs.len > 32) return "((const ExtcRcType *)-1)";
    Buf b;
    bufInit(&b, g->arena);
    for (size_t i = 0; i < offs.len; i++) {
        if (i) bufPuts(&b, ", ");
        bufPrintf(&b, "%s", *(const char **)vecAt(&offs, i));
    }
    /* Dedup: the key is the offset-table text (it decides both the pointer count and every offset,
     * so equal keys are isomorphic). A descriptor is pure data, sharing one has no semantic
     * difference, and the per-point cost sits on the allocation path (see the function comment
     * above). */
    const char *key = bufCstr(&b);
    int id = -1;
    for (size_t i = 0; i < g->rcDescKeys.len; i++) {
        if (strcmp(*(const char **)vecAt(&g->rcDescKeys, i), key) == 0) { id = (int)i; break; }
    }
    if (id < 0) {
        id = (int)g->rcDescKeys.len;
        *(const char **)vecPush(&g->rcDescKeys) = key;
        bufPrintf(&g->rcDesc,
                  "__attribute__((unused)) static const uint32_t __extc_rco%d[] = { %s };\n"
                  "__attribute__((unused)) static const ExtcRcType __extc_rct%d = { %zuu, __extc_rco%d, 0u };\n",
                  id, key, id, offs.len, id);
    }
    return arenaPrintf(g->arena, "&__extc_rct%d", id);
}

/**
 * @brief Whether the region this allocation goes into is **owned by this frame** (its static
 *        root table is a complete seed for it).
 *
 * The test (see "third safety direction" above): this frame's own block arena
 * (`&__extc_a[lvl]`, `lvl >= 1`) counts; the home arena (`ARENA_HOME`: the `(*__extc_home)`
 * handed down from the caller) generally does not; the thread-local arena (`parTls`) does not
 * either -- it is likewise shared by a whole worker call chain, for the same reason as the home
 * arena. A coroutine step's block arena lives in the frame (`f->arena<lvl>`) and belongs to the
 * frame itself: `genFunc` registers the fields listed in `coroFrame` as roots, and the checker
 * forbids yielding a value that carries references (its `yield` rule for coroutines) => the
 * caller cannot hold a reference into that region, so the root table is complete for it.
 *
 * **`main` is the home-arena exception (subset A)**: `main` has no caller and its home arena is
 * its own `&__extc_a[1]` (`__extc_home = &__extc_a[1]` in `genFunc`) => the static root table is
 * complete for it, so it counts. Every other function's home arena belongs to **the frame that
 * owns it**: an inner frame does not sweep it and only records an owed collection (`rcEmitOwe`),
 * and the owner settles it with its own static root table while it has no active callee subtree
 * (`rcEmitOwedCheck`).
 *
 * @param g    The generator.
 * @param lvl  `ARENA_HOME` (-1) or a block level of 1 and above.
 * @return     true = owned by this frame, so a sweep may be triggered on this region.
 */
static bool rcFrameOwnsArena(CG *g, int lvl) {
    if (g->parTls) return false;
    if (lvl == ARENA_HOME) return g->inMain;
    return true;
}

/**
 * @brief Which trigger route an allocation point takes (three states, see `RcOwn`).
 *
 * The static test only reaches "owns / does not own"; ownership of the thread-local arena is only
 * known at **run time**: a whole worker call chain shares `extc_tls_arena`, the entry frame (the
 * one where `extc_rc_tlsDepth++ == 0`) has only the C runtime as its caller and its static root
 * table is a complete seed => it owns; an inner frame's root table cannot see the calling frame's
 * live references => it only records what is owed. A `noArena` frame emits no prologue (see
 * below), so the TLS state must be excluded -- otherwise a trigger point would reference an
 * `__extc_tlsOwner` that does not exist. A coroutine step does not take part in the TLS state
 * (same reason), but its block arena belongs to the frame itself (see `rcFrameOwnsArena`).
 *
 * @param g    The generator.
 * @param lvl  `ARENA_HOME` (-1) or a block level of 1 and above.
 * @return     `RC_OWN_NO` / `RC_OWN_YES` / `RC_OWN_TLS`.
 */
static RcOwn rcOwnKind(CG *g, int lvl) {
    /* The prologue is only emitted in a frame with `parTls && !noArena && !coroFunc` (see
     * `genFunc`) => the same test here, or a trigger point would reference an `__extc_tlsOwner`
     * that does not exist in this frame. */
    if (g->parTls) return (g->noArena || g->coroFunc) ? RC_OWN_NO : RC_OWN_TLS;
    return rcFrameOwnsArena(g, lvl) ? RC_OWN_YES : RC_OWN_NO;
}

/** @brief Record one rc site (diagnostic `EXTC_DBG_RCCOST=1`; statistics only, never changes
 *         what is emitted).
 *
 * @param g     The generator.
 * @param lvl   Block level (= region); a negative value is merged into 0.
 * @param kind  0 = reference store, 1 = allocation.
 */
static void dbgRcSite(CG *g, int lvl, int kind) {
    if (!g->dbgCost) return;
    int i = lvl < 0 ? 0 : (lvl > 71 ? 71 : lvl);
    if (kind == 0) { g->dbgRc[i].nRef++;   if (g->loopLen > 0) g->dbgRc[i].nRefLoop++; }
    else           { g->dbgRc[i].nAlloc++; if (g->loopLen > 0) g->dbgRc[i].nAllocLoop++; }
}

/** @brief Print the per-level rc site table to stderr (diagnostic `EXTC_DBG_RCCOST=1`; read
 *         only, never changes what is emitted).
 *
 * Purpose: statically price whether a region should be counted or swept. `nRefLoop/nAllocLoop`
 * are the per-iteration densities under the same loop nesting (execution counts cancel out), and
 * `rootSlotsMax` is the largest root-table slot count at a trigger point = the marking start-up
 * size.
 *
 * @param g  The generator.
 */
static void dbgRcCostReport(CG *g) {
    if (!g->dbgCost) return;
    fprintf(stderr, "[rccost] unit needReclaim=%d noCount=%d sweepFree=%d shards=%d\n",
            g->rc.reclaim, g->rc.noCount, g->rc.sweepFree, g->rc.nShard > 0 ? g->rc.nShard : 1);
    fprintf(stderr, "[rccost] %-4s %8s %10s %8s %12s %9s\n",
            "lvl", "ref", "refInLoop", "alloc", "allocInLoop", "rootMax");
    int64_t tr = 0, trl = 0, ta = 0, tal = 0, trm = 0;
    for (int i = 0; i < 72; i++) {
        if (!g->dbgRc[i].nRef && !g->dbgRc[i].nAlloc && !g->dbgRc[i].rootSlotsMax) continue;
        fprintf(stderr, "[rccost] %-4d %8lld %10lld %8lld %12lld %9lld\n", i,
                (long long)g->dbgRc[i].nRef, (long long)g->dbgRc[i].nRefLoop,
                (long long)g->dbgRc[i].nAlloc, (long long)g->dbgRc[i].nAllocLoop,
                (long long)g->dbgRc[i].rootSlotsMax);
        tr += g->dbgRc[i].nRef;   trl += g->dbgRc[i].nRefLoop;
        ta += g->dbgRc[i].nAlloc; tal += g->dbgRc[i].nAllocLoop;
        if (g->dbgRc[i].rootSlotsMax > trm) trm = g->dbgRc[i].rootSlotsMax;
    }
    fprintf(stderr, "[rccost] TOTAL ref=%lld refInLoop=%lld alloc=%lld allocInLoop=%lld rootMax=%lld\n",
            (long long)tr, (long long)trl, (long long)ta, (long long)tal, (long long)trm);
    /* Root-table entries emitted against entries the liveness filter removed (P0-2). The share
     * is over every slot of every table materialized in the unit, so it is the zombie-local
     * ratio the static root table used to pay for. */
    long long rk = g->dbgRootKept, rp = g->dbgRootPruned;
    fprintf(stderr, "[rccost] rootKept=%lld rootPruned=%lld prunedShare=%.1f%%\n",
            rk, rp, rk + rp > 0 ? 100.0 * (double)rp / (double)(rk + rp) : 0.0);
}

static size_t rcRootTableTextSkip(CG *g, Buf *b, size_t skipLocal);

/**
 * @brief Diagnostic A/B switch: `EXTC_DBG_NO_ROOT_PRUNE=1` keeps every root-table entry.
 *
 * With the filter off, the same binary emits the lexical table (the pre-P0-2 semantics), so a
 * run with and a run without pruning can be compared without rebuilding. Read once.
 *
 * @return true when pruning is disabled.
 */
static bool rootPruneOff(void) {
    static int off = -1;
    if (off < 0) off = getenv("EXTC_DBG_NO_ROOT_PRUNE") ? 1 : 0;
    return off != 0;
}

/**
 * @brief Assemble the current static root table (global reference slots + this frame's local and
 *        parameter reference slots) into one compound literal.
 *
 * The table is just the **reference-slot expressions live at this moment**, materialized on the
 * spot by value: `(void *[]){ ... }`. With `n == 0` it is a null pointer constant -- the runtime's
 * seeding loop only looks at `nroots` and does not need an empty table.
 *
 * @param g  The generator.
 * @param b  The buffer the text is appended to.
 * @return   The root count (the number of slots in the table).
 */
static size_t rcRootTableText(CG *g, Buf *b) {
    return rcRootTableTextSkip(g, b, (size_t)-1);
}

/**
 * @brief Like `rcRootTableText`, but **skips slot `skipLocal` of this frame's root table**.
 *
 * The point release of an overwrite point wants the **other** roots: the skipped slot still holds
 * the old value at that moment, so counting it in the seed would prove the old structure live and
 * release nothing. Excluding that slot is what "overwriting it = judging it dead" means.
 *
 * @param g          The generator.
 * @param b          The buffer the text is appended to.
 * @param skipLocal  The slot of `g->rcRoots` to skip; `(size_t)-1` skips none.
 * @return           The number of slots actually written into the table.
 */
static size_t rcRootTableTextSkip(CG *g, Buf *b, size_t skipLocal) {
    size_t n = g->rcGlobalRoots.len + g->rcRoots.len;
    if (n == 0) {
        bufPuts(b, "(void *const *)0");
        return 0;
    }
    /* An entry owned by a local that the plan proves is not read again at this statement is
     * left out: the object it names may then be released by this round instead of at the end of
     * the local's block. Pinned entries (a parameter, an `@overwrite` slot, a drop-needing value,
     * a task handle) stay -- their read is not a statement read the analysis can see. */
    size_t start = b->len;
    bufPuts(b, "(void *[]){ ");
    size_t k = 0;
    for (size_t i = 0; i < g->rcGlobalRoots.len; i++) {
        g->dbgRootKept++;
        bufPrintf(b, "%s(void *)(%s)", k++ ? ", " : "",
                  *(const char **)vecAt(&g->rcGlobalRoots, i));
    }
    for (size_t i = 0; i < g->rcRoots.len; i++) {
        if (i == skipLocal) continue;
        if (!rootPruneOff() && !*(unsigned char *)vecAt(&g->rcRootPinned, i) && g->curFunc
            && g->curStmt) {
            const char *owner = *(const char **)vecAt(&g->rcRootOwners, i);
            if (owner && !planRootLiveAt(g->curFunc, g->curStmt, owner)) {
                g->dbgRootPruned++;
                continue;
            }
        }
        g->dbgRootKept++;
        bufPrintf(b, "%s(void *)(%s)", k++ ? ", " : "",
                  *(const char **)vecAt(&g->rcRoots, i));
    }
    if (k == 0) {   /* every entry was pruned: the null constant is the whole table */
        b->len = start;
        bufPuts(b, "(void *const *)0");
        return 0;
    }

    bufPuts(b, " }");
    if (g->dbgCost) {
        int i = g->blkLevel < 0 ? 0 : (g->blkLevel > 71 ? 71 : g->blkLevel);
        if ((int64_t)k > g->dbgRc[i].rootSlotsMax) g->dbgRc[i].rootSlotsMax = (int64_t)k;
    }
    return k;
}

/**
 * @brief The bookkeeping for when this frame **does not own** the region: record "one collection
 *        owed" on it (subset B).
 *
 * The reason (see `rcFrameOwnsArena` and "third safety direction" in the block comment above):
 * the home arena is the same one handed down from the caller, and this frame's static root table
 * cannot see the live references of the other frames on the call stack => sweeping such a region
 * as usual frees live objects as garbage (the C hole). So an inner frame does not sweep and only
 * records the debt; **the frame that owns the region** settles it with its own static root table
 * while it has no active callee subtree (`rcEmitOwedCheck`).
 *
 * The bookkeeping itself carries the pressure test (`extc_rc_shouldSweep`): an allocation below
 * the pressure line does not even record the debt, so the owner's check is "read one bit" and
 * does not materialize a root table at every call site.
 *
 * Ownership of the thread-local arena (`parTls`) is only known at run time: a whole worker call
 * chain shares `extc_tls_arena`, the worker entry frame (the one that reads 0 from
 * `extc_rc_tlsDepth`) owns it and an inner frame records an owed collection (`RC_OWN_TLS`). This
 * function is therefore the body of the bookkeeping **without a parTls guard**; the non-TLS entry
 * `rcEmitOwe` is the one that guards.
 *
 * @param g        The generator.
 * @param basePtr  The region's base address expression (in `(void *)` form).
 * @param lvl      The block level (`ARENA_HOME` or 1 and above); with sharding the region number
 *                 is `lvl * shard count + k`.
 */
static void rcEmitOweNow(CG *g, const char *basePtr, int lvl) {
    if (g->rc.nShard <= 1) {
        const char *rr = rcRegionRef(g, basePtr);
        if (rr) {
            pfLine(g, "{ if (extc_rc_shouldSweep(%s)) extc_rc_owe(%s); }", rr, rr);
            return;
        }
        pfLine(g, "{ ExtcRcRegion *__extc_rcw = extc_rc_regionOf(%s, %d);"
                  " if (extc_rc_shouldSweep(__extc_rcw)) extc_rc_owe(__extc_rcw); }",
               basePtr, lvl);
        return;
    }
    /* Sharding: the region key is "base address + k". This allocation can only land in one of the
     * shards, but every shard is asked here (marking several is harmless, the owner settles per
     * shard) -- no new sharding state is introduced. */
    pfLine(g, "{ for (int32_t __extc_rcwk = 0; __extc_rcwk < %d; __extc_rcwk++) {"
              " ExtcRcRegion *__extc_rcw = extc_rc_regionOf((void *)((char *)(%s) + __extc_rcwk),"
              " (int32_t)(%d + __extc_rcwk));"
              " if (extc_rc_shouldSweep(__extc_rcw)) extc_rc_owe(__extc_rcw); } }",
           g->rc.nShard, basePtr, lvl * g->rc.nShard);
}

/** @brief Entry point for the bookkeeping when the region is not owned; the TLS state does not
 *         take this path (see the three states of `rcEmitTrigger`). */
static void rcEmitOwe(CG *g, const char *basePtr, int lvl) {
    if (g->parTls) return;   /* TLS ownership is left to the run-time branch of `RC_OWN_TLS` */
    rcEmitOweNow(g, basePtr, lvl);
}

/**
 * @brief The owner frame's settlement point: collect the sweep owed on the outer region with its
 *        **own static root table at this moment** (subset B).
 *
 * The soundness invariant (the whole justification of B): **when a collection happens the
 * collector must have no active callee subtree** -- at that moment its static root table (this
 * frame's locals + parameters + globals) is a complete seed. The check is therefore only emitted
 * **before a call** where this frame owns the arena and really passes it out as the callee's home
 * arena: the previous batch of callees has returned, this batch has not been entered and no deep
 * frame is around. => A frame-level "roots unreliable" marker is **not** needed (a whole runtime
 * root stack would need one).
 *
 * At the vast majority of call sites where the owed flag is false this costs one `regionOf`
 * (a table hit) plus one bit read; the root table is an argument of `extc_rc_checkOwed` and is
 * only materialized when `extc_rc_owed` is true (the same rule as the entry guard of a trigger
 * point).
 *
 * @param g        The generator.
 * @param basePtr  The base address expression of the region this frame owns (in `(void *)`
 *                 form).
 * @param lvl      The block level (`main`'s home arena is `ARENA_HOME`, everything else is 1 and
 *                 above).
 * @param own      The trigger route (with `RC_OWN_TLS` a run-time ownership test
 *                 `if (__extc_tlsOwner && ...)` wraps the whole settlement point: an inner
 *                 frame's root table is incomplete and cannot settle).
 */
static void rcEmitOwedCheck(CG *g, const char *basePtr, int lvl, RcOwn own) {
    if (!g->rc.reclaim || g->rc.rootsUnreliable || g->prefixBlk == 0) return;
    if (g->rcGlobalRoots.len + g->rcRoots.len > 4096) { g->rc.rootsUnreliable = true; return; }
    Buf b;
    bufInit(&b, g->arena);
    size_t n = rcRootTableText(g, &b);
    const char *ownCond = own == RC_OWN_TLS ? "__extc_tlsOwner && " : "";
    if (g->rc.nShard <= 1) {
        const char *rr = rcRegionRef(g, basePtr);
        if (rr) {
            pfLine(g, "{ if (%sextc_rc_owed(%s)) extc_rc_checkOwed(%s, %s, %zu); }",
                   ownCond, rr, rr, bufCstr(&b), n);
            return;
        }
        pfLine(g, "{ ExtcRcRegion *__extc_rcc = extc_rc_regionOf(%s, %d);"
                  " if (%sextc_rc_owed(__extc_rcc)) extc_rc_checkOwed(__extc_rcc, %s, %zu); }",
               basePtr, lvl, ownCond, bufCstr(&b), n);
        return;
    }
    pfLine(g, "{ for (int32_t __extc_rcck = 0; __extc_rcck < %d; __extc_rcck++) {"
              " ExtcRcRegion *__extc_rcc = extc_rc_regionOf((void *)((char *)(%s) + __extc_rcck),"
              " (int32_t)(%d + __extc_rcck));"
              " if (%sextc_rc_owed(__extc_rcc)) extc_rc_checkOwed(__extc_rcc, %s, %zu); } }",
           g->rc.nShard, basePtr, lvl * g->rc.nShard, ownCond, bufCstr(&b), n);
}

/**
 * @brief Emit a sweep trigger at an allocation point: `extc_rc_maybeCollect(region, roots, nroots)`.
 *
 * The pressure test and the self-learning exit live at run time (reclaim.c); this function only
 * **calls with the right arguments at the right moment**: the region is the one this allocation
 * lands in (the same claim key as `extc_rc_alloc`) and the root table is the reference slots live
 * at this moment. The trigger goes into the **statement prefix**, so it lands before the
 * statement containing the allocation -- the new object does not exist yet and needs no root.
 *
 * **Entry guard**: the root table is a call argument, and C semantics require materializing the
 * whole table (about 1412 entries in this shape) before the call; but the first statement of
 * `maybeCollect` is `if (!extc_rc_shouldSweep(r)) return -1;` -- the vast majority of allocation
 * points never reach the pressure line. So the test is lifted in front of the call site: the root
 * table is materialized and the call made **only when a sweep is due**. This changes when the
 * root table is materialized, not when collection happens: there is one copy of the test
 * (`extc_rc_shouldSweep`, the very function `maybeCollect` uses inside) and none is duplicated.
 *
 * **Only the "this frame owns it" side is taken here**: when that is false the path becomes the
 * owed bookkeeping (`rcEmitOwe`) -- the root table cannot see the calling frames' live
 * references, and sweeping such a region as usual frees live objects as garbage. The three-state
 * dispatch is in `rcEmitTrigger`.
 *
 * @param g          The generator.
 * @param basePtr    The **base address expression** of the region this allocation lands in
 *                   (already in `(void *)` form), such as `(void *)&(__extc_a[1])` or
 *                   `(void *)__owc0->home`; the claim key of shard k is
 *                   `(char *)basePtr + k` (compared only, never read -- see `rcAllocCore`).
 * @param lvl        The block level (1 = function body, -1 = home region); with sharding the
 *                   region number is `lvl * shard count + k`.
 */
static void rcEmitTriggerNow(CG *g, const char *basePtr, int lvl) {
    size_t n = g->rcGlobalRoots.len + g->rcRoots.len;
    if (n > 4096) { g->rc.rootsUnreliable = true; return; }
    Buf b;
    bufInit(&b, g->arena);
    n = rcRootTableText(g, &b);
    const char *rg = arenaPrintf(g->arena, "__extc_rcg%d", g->rcGuardSeq++);
    if (g->rc.nShard <= 1) {
        /* Single shard: byte-identical to the non-sharded wiring (the claim key is the region base
     * address). */
        const char *rr = rcRegionRef(g, basePtr);
        if (rr) {
            pfLine(g, "{ if (extc_rc_shouldSweep(%s)) extc_rc_maybeCollect(%s, %s, %zu); }",
                   rr, rr, bufCstr(&b), n);
            return;
        }
        pfLine(g, "{ ExtcRcRegion *%s = extc_rc_regionOf(%s, %d);"
                  " if (extc_rc_shouldSweep(%s)) extc_rc_maybeCollect(%s, %s, %zu); }",
               rg, basePtr, lvl, rg, rg, bufCstr(&b), n);
        return;
    }
    /* Sharding: the region key is "base address + k" (compared only, never read). One trigger
     * collects **one shard**, the one with the **most garbage** (`bytes - live`, the same approach
     * as the prototype): once it is collected its `bytes` drops, so the next trigger picks another
     * shard -- no extra rotation state is needed and no shard can starve (always taking the first
     * would let shard 0 monopolize).
     *
     * The memory pressure floor is **divided per shard** (`EXTC_RC_FLOOR / N`, the same rule as the
     * prototype's `TRIGGER / NSHARD`): without the division N shards each guard the full floor and
     * the total bound becomes N times larger, which would let the pause knob change the memory
     * bound as a side effect; divided, the total stays `EXTC_RC_FLOOR` and more shards only mean
     * more frequent, smaller collections. The floor is set at run time by
     * `extc_rc_regionFloor` (the test stays at run time; only the same floor is divided by the
     * shard count here). The root table is still a call argument and still only materialized when
     * a sweep really happens -- the same rule as the single-shard entry guard. */
    const char *ck = "__extc_rck";
    const char *rb = arenaPrintf(g->arena, "__extc_rcb%d", g->rcGuardSeq);
    const char *rbg = arenaPrintf(g->arena, "__extc_rcbg%d", g->rcGuardSeq);
    /* Garbage bytes of this round's shard: it **must be kept separate** from "the best so far", or
     * `gd > rbg` degenerates into comparing a value with itself and `rbg = gd` into self-assignment
     * => one trigger always collects the first shard above the line, the later shards starve and
     * each grows without bound. */
    const char *gd = arenaPrintf(g->arena, "__extc_rcgd%d", g->rcGuardSeq);
    pfLine(g, "{ ExtcRcRegion *%s = (ExtcRcRegion *)0; int64_t %s = 0;"
              " for (int32_t %s = 0; %s < %d; %s++) {"
              " ExtcRcRegion *%s = extc_rc_regionOf((void *)((char *)(%s) + %s), (int32_t)(%d + %s));"
              " extc_rc_regionFloor(%s, (EXTC_RC_FLOOR) / %d);"
              " if (!extc_rc_shouldSweep(%s)) continue;"
              " int64_t %s = extc_rc_garbageHint(%s);"
              " if (!%s || %s > %s) { %s = %s; %s = %s; } }"
              " if (%s) extc_rc_maybeCollect(%s, %s, %zu); }",
           rb, rbg, ck, ck, g->rc.nShard, ck, rg, basePtr, ck, lvl * g->rc.nShard, ck,
           rg, g->rc.nShard, rg,
           gd, rg, rb, gd, rbg, rb, rg, rbg, gd,
           rb, rb, bufCstr(&b), n);
}

/**
 * @brief Three-state dispatch of a trigger point (see `RcOwn`): owns => sweep now; does not own
 *        => only record the owed collection; TLS => choose at run time between "this is the
 *        worker entry frame" and not.
 *
 * In the TLS state the root table is only materialized in the owner branch (the compound literal
 * is an argument of `rcEmitTriggerNow`, which sits entirely inside `if (__extc_tlsOwner)`) => an
 * inner frame does not pay for a second copy of the root table.
 *
 * @param g        The generator.
 * @param basePtr  The region's base address expression (as in `rcEmitTriggerNow`).
 * @param lvl      The block level (as in `rcEmitTriggerNow`).
 * @param own      The trigger route.
 */
static void rcEmitTrigger(CG *g, const char *basePtr, int lvl, RcOwn own) {
    if (!g->rc.reclaim || g->rc.rootsUnreliable || g->prefixBlk == 0) return;
    if (own == RC_OWN_YES) { rcEmitTriggerNow(g, basePtr, lvl); return; }
    if (own == RC_OWN_NO) {
        /* The other half of ownership delegation (`homeOwnArg`): this frame does not own the home arena,
         * but the caller's flag may say "the owner holds no live reference slot right now, your own
         * root table is a complete seed". The root table is only materialized in the owner branch --
         * the compound literal is an argument of `rcEmitTriggerNow` and stays inside the `if`. */
        if (lvl == ARENA_HOME && g->rcFuncUsesHome && !g->parTls && !g->coroFunc) {
            pfLine(g, "if (__extc_homeOwn) {");
            g->indent++;
            rcEmitTriggerNow(g, basePtr, lvl);
            g->indent--;
            pfLine(g, "} else {");
            g->indent++;
            rcEmitOwe(g, basePtr, lvl);
            g->indent--;
            pfLine(g, "}");
            return;
        }
        rcEmitOwe(g, basePtr, lvl);
        return;
    }
    /* RC_OWN_TLS: the whole worker call chain shares one region, so ownership is a run-time
     * matter. */
    pfLine(g, "if (__extc_tlsOwner) {");
    g->indent++;
    rcEmitTriggerNow(g, basePtr, lvl);
    g->indent--;
    pfLine(g, "} else {");
    g->indent++;
    rcEmitOweNow(g, basePtr, lvl);
    g->indent--;
    pfLine(g, "}");
}

/**
 * @brief Emit one rc allocation: the shard index rotates per **allocation point**, and the text
 *        of the `extc_rc_alloc(...)` call is returned.
 *
 * Shard index = `rcSite++ % rcNShard`: the same `new` always lands in the same shard, so chains
 * and cycles inside a shard stay complete; references between shards are handled by the existing
 * cross-region registration (`rsInc`/`rsDec` of `storeRefOwned`), whose bit sits on the `rsbit`
 * of the **target's** shard -- seeding and sweeping never cross a shard.
 *
 * Trigger and allocation use the **same** shard key: the pressure is asked once with this shard's
 * key (the trigger lands in the statement prefix) and the real allocation then takes its slot
 * from the same shard. With N == 1 the returned text is byte-identical to the non-sharded
 * wiring.
 *
 * @param g          The generator.
 * @param basePtr    The region's base address expression (as in `rcEmitTrigger`).
 * @param lvl        The block level (may be -1; only used for the region number).
 * @param own        The trigger route (as in `rcEmitTrigger`; `RC_OWN_NO` => no sweep, only the
 *                   owed bookkeeping).
 * @param bytesExpr  The C text of the byte count (spliced into the call as it is, with no extra
 *                   parentheses).
 * @param td         The C text of the type descriptor.
 * @return           The C text of the `extc_rc_alloc(...)` call.
 */
static const char *rcAllocCore(CG *g, const char *basePtr, int lvl, RcOwn own,
                               const char *bytesExpr, const char *td) {
    dbgRcSite(g, lvl, 1);
    int nsh = g->rc.nShard > 0 ? g->rc.nShard : 1;
    int k = g->rcSite++ % nsh;
    rcEmitTrigger(g, basePtr, lvl, own);
    if (nsh == 1) {
        const char *rr = rcRegionRef(g, basePtr);
        if (rr) return arenaPrintf(g->arena, "extc_rc_alloc(%s, %s, %s)", rr, bytesExpr, td);
        return arenaPrintf(g->arena,
            "extc_rc_alloc(extc_rc_regionOf(%s, %d), %s, %s)",
            basePtr, lvl, bytesExpr, td);
    }
    return arenaPrintf(g->arena,
        "extc_rc_alloc(extc_rc_regionOf((void *)((char *)(%s) + %d), %d), %s, %s)",
        basePtr, k, lvl * nsh + k, bytesExpr, td);
}

/**
 * @brief Append one root-table entry together with its owner and pin flag.
 *
 * The two side vectors stay parallel to `rcRoots`, so a slot index (what `skipLocal` names and
 * `rcRootMarks` truncates) keeps meaning the same thing.
 *
 * @param g     The generator.
 * @param path  The C lvalue expression of the slot.
 */
static void rcRootPush(CG *g, const char *path) {
    *(const char **)vecPush(&g->rcRoots) = path;
    *(const char **)vecPush(&g->rcRootOwners) = g->rcRootOwner;
    *(unsigned char *)vecPush(&g->rcRootPinned) = g->rcRootPin;
}
/**
 * @brief Cut the static root table (and its two side vectors) back to `n` entries.
 *
 * The three vectors must always have one length: a reader addresses all of them with the same
 * slot index, and a desynchronized pair would attribute one slot's owner to another slot. Every
 * place that cuts the table back goes through here.
 *
 * @param g  The generator.
 * @param n  The new length (a block-entry mark, or 0 at function entry).
 */
static void rcRootTruncate(CG *g, size_t n) {
    g->rcRoots.len = n;
    g->rcRootOwners.len = n;
    g->rcRootPinned.len = n;
}

/**
 * @brief Register every reference leaf slot of one storage as a root.
 *
 * Arrays are expanded per element and nested structs are followed down (`a[i].f`). A view is not
 * registered (its `data` is not an rc slot). Being slow or deep is not a concern: this runs once,
 * at the **declaration**, and only while the switch is on.
 *
 * @param g      The generator; registrations are appended to `g->rcRoots`.
 * @param t      The storage's type.
 * @param base   The storage's lvalue expression in C (such as `saved` or `h.c`).
 * @param depth  Recursion depth, guarding against cycles.
 */
static void rcRootLeaves(CG *g, Type *t, const char *base, int depth) {
    if (!t || depth > 16) return;
    if (g->rcRoots.len > 4096) { g->rc.rootsUnreliable = true; return; }
    t = subst(g, t);
    if (!t) return;
    switch (t->kind) {
    case TY_REF:
        rcRootPush(g, base);
        return;
    case TY_ENUM: {
        /* An enum payload: the reference leaves of **all** variants are registered (no pick by run-time
         * tag). Reading `u.<v>._<k>` of an inactive variant yields garbage, and a root-table entry
         * goes through `extc_rc_owns` in `markBegin` => a wrong guess retains more, never less. So a
         * local whose leaf slots cannot be enumerated (`var m: maybe = ...`) can be a root too, and
         * the storage side does not have to take the target region out of sweeping (see
         * `extc_rc_storeStructRooted`). */
        if (!t->edef) return;
        for (size_t i = 0; i < t->edef->variants.len; i++) {
            Variant *v = *(Variant **)vecAt(&t->edef->variants, i);
            for (size_t k = 0; k < v->types.len; k++) {
                Type *pt = *(Type **)vecAt(&v->types, k);
                if (g->rcRoots.len > 4096) { g->rc.rootsUnreliable = true; return; }
                /* A generic enum instance must substitute its arguments into the payload types (the same
     * technique as the binding in `stMatch`). */
                if (t->edef->typeParams.len > 0 &&
                    t->targs.len == t->edef->typeParams.len)
                    pt = ttSubstitute(g->tt, pt, &t->edef->typeParams, &t->targs);
                rcRootLeaves(g, pt,
                             arenaPrintf(g->arena, "%s.u.%s._%zu", base, v->name, k),
                             depth + 1);
            }
        }
        return;
    }
    case TY_ARRAY: {
        Type *e = subst(g, t->inner);
        for (int64_t i = 0; i < t->asize; i++) {
            if (g->rcRoots.len > 4096) { g->rc.rootsUnreliable = true; return; }
            /* An array is a wrapping C struct: its elements are written as `arr.data[i]`. */
            rcRootLeaves(g, e, arenaPrintf(g->arena, "%s.data[%lld]", base, (long long)i), depth + 1);
        }
        return;
    }
    case TY_STRUCT:
        for (size_t i = 0; i < t->sdef->fields.len; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
            rcRootLeaves(g, fd->type,
                         arenaPrintf(g->arena, "%s.%s", base, fd->name), depth + 1);
        }
        return;
    case TY_GENERIC:
        /* A view's `data` word points at the block that holds its elements. For `new T[n]` on the
         * reclaiming path that block is an rc slot, and this root is what keeps it alive; a pointer
         * into an arena, a plate or the stack fails `extc_rc_owns` in the marker, so a view whose
         * storage is not rc contributes nothing. */
        if (isView(t)) {
            rcRootPush(g, arenaPrintf(g->arena, "%s.data", base));
            return;
        }
        if (!t->sdef) return;
        SubCtx sv = substEnter(g, t);
        for (size_t i = 0; i < t->sdef->fields.len; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
            rcRootLeaves(g, fd->type,
                         arenaPrintf(g->arena, "%s.%s", base, fd->name), depth + 1);
        }
        substLeave(g, sv);
        return;
    /* kind-default: roots only recurse through the REF / ARRAY / STRUCT / GENERIC shapes; the other
     * kinds have no reference slots to register. A new kind that contains reference slots must add
     * a case here and must not slide through the default. */
    default:
        return;
    }
}

/**
 * @brief Collect the **C lvalue paths** of a type's reference leaf slots (projected along
 *        values: fields / inline array elements).
 *
 * Same recursive shape as `rcRootLeaves`; only the exit differs: there the leaf is registered as
 * a **root**, here the leaf's path is handed to the caller -- **whole-value storage**
 * (`s.w = wrap { n: keeper }`, `var b: wrap = ...`) has to run the reference-slot bookkeeping
 * (`initRef` / `storeRefOwned` / `storeRefSlot`) leaf by leaf. A bare block copy neither `inc`s
 * nor registers a cross-region edge: the slot is written with no bookkeeping, so the object is
 * freed when its count reaches zero or the region is swept while the slot still points at it.
 *
 * `base` must be an lvalue that is **safe to evaluate repeatedly** (the caller first evaluates
 * target and value once into a temporary / `(*p)`): the path splices it into every bookkeeping
 * call.
 *
 * @param g      The generator.
 * @param t      The type.
 * @param base   The value's lvalue expression in C (such as `(*__extc_svd0)` or `b`); an empty
 *               string produces **relative paths** (`.f`, `.kids.data[0]`) and lets the caller
 *               splice both bases itself -- one leaf set can then be used for target and value at
 *               once, without collecting either twice or having a leaf on one side only.
 * @param out    A `const char *` vector that receives the path of every reference leaf.
 * @param depth  Recursion depth, guarding against type cycles.
 */
static void rcLeafPaths(CG *g, Type *t, const char *base, Vec *out, int depth) {
    if (!t || depth > 16 || out->len > 4096) return;
    t = subst(g, t);
    if (!t) return;
    switch (t->kind) {
    case TY_REF:
        *(const char **)vecPush(out) = base;
        return;
    case TY_ARRAY: {
        Type *e = subst(g, t->inner);
        /* A fixed-length array is a wrapping struct in C: its elements are written as `arr.data[i]`
     * (the same as `rcRootLeaves`). */
        for (int64_t i = 0; i < t->asize && out->len <= 4096; i++)
            rcLeafPaths(g, e, arenaPrintf(g->arena, "%s.data[%lld]", base, (long long)i),
                        out, depth + 1);
        return;
    }
    case TY_STRUCT:
        for (size_t i = 0; i < t->sdef->fields.len && out->len <= 4096; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
            rcLeafPaths(g, fd->type, arenaPrintf(g->arena, "%s.%s", base, fd->name),
                        out, depth + 1);
        }
        return;
    case TY_GENERIC:
        if (isView(t) || !t->sdef) return;
        SubCtx sv = substEnter(g, t);
        for (size_t i = 0; i < t->sdef->fields.len && out->len <= 4096; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
            rcLeafPaths(g, fd->type, arenaPrintf(g->arena, "%s.%s", base, fd->name),
                        out, depth + 1);
        }
        substLeave(g, sv);
        return;
    /* kind-default: only the kinds listed above take part in expanding reference leaves; the other
     * kinds are classified by `rcScanType` as "no references" or "not enumerable" and never reach
     * here. */
    default:
        return;
    }
}

/**
 * @brief The class of conservative types whose leaves are in fact enumerable: their references
 *        are hidden only in **enum payloads**.
 *
 * `rcScanType` returns `RC_CONSERVATIVE` for every TY_ENUM because it would have to pick one
 * branch by run-time tag; but "do not trust the root table" is not the only way out -- registering
 * the payload leaves of **all** variants as roots, with garbage from inactive variants filtered by
 * `extc_rc_owns`, errs on the retaining side (the same as the TY_ENUM branch of `rcRootLeaves`).
 * A local can then be a root, trigger points are emitted as usual, and the storage side does not
 * has to take the target region out of sweeping -- that is what closes the gap left by
 * "a `match` binding a reference payload".
 *
 * Only conservative types whose **shape really is enumerable** count: TY_ENUM alone is
 * "reading an inactive variant is harmless". A generic instance whose arguments carry references
 * (elements live on the container's own plate and the field scan cannot see them) and any kind
 * added later return false and still do not trust the root table.
 *
 * @param g        The generator.
 * @param t        The type to check.
 * @param depth    Recursion depth, guarding against cycles.
 * @param hasRefs  Output: whether this type has reference leaves at all. When every payload is an
 *                 enum without references (`var x: option<i64>`) there is no root to register and
 *                 returning true would be pointless -- the caller uses this output to leave that
 *                 class on the conservative path (no useless roots).
 * @return         true = every reference leaf can be statically expanded into a root, variant by
 *                 variant.
 */
static bool rcEnumRootable(CG *g, Type *t, int depth, bool *hasRefs) {
    if (!t || depth > 16) return false;
    t = subst(g, t);
    if (!t) return false;
    switch (t->kind) {
    case TY_REF:
        *hasRefs = true;
        return true;
    case TY_VOID: case TY_BUILTIN: case TY_FN: case TY_DYN:
    case TY_PARAM: case TY_ERROR: case TY_UNRESOLVED:
        return true;
    case TY_ENUM:
        if (!t->edef) return false;
        for (size_t i = 0; i < t->edef->variants.len; i++) {
            Variant *v = *(Variant **)vecAt(&t->edef->variants, i);
            for (size_t k = 0; k < v->types.len; k++) {
                Type *pt = *(Type **)vecAt(&v->types, k);
                if (t->edef->typeParams.len > 0 &&
                    t->targs.len == t->edef->typeParams.len)
                    pt = ttSubstitute(g->tt, pt, &t->edef->typeParams, &t->targs);
                if (!rcEnumRootable(g, pt, depth + 1, hasRefs)) return false;
            }
        }
        return true;
    case TY_ARRAY:
        return rcEnumRootable(g, t->inner, depth + 1, hasRefs);
    case TY_STRUCT:
        for (size_t i = 0; i < t->sdef->fields.len; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
            if (!rcEnumRootable(g, fd->type, depth + 1, hasRefs)) return false;
        }
        return true;
    case TY_GENERIC: {
        /* A view is a root word in its own right: its `data` pointer may be the only edge to a
         * `new T[n]` block, so the storage that holds the view must be registered even though the
         * view has no reference slots (`rcScanType` answers `RC_NO_REFS` for it). */
        if (isView(t)) {
            *hasRefs = true;
            return true;
        }
        if (!t->sdef) return false;
        for (size_t i = 0; i < t->targs.len; i++) {
            if (rcScanType(g, *(Type **)vecAt(&t->targs, i), depth + 1) != RC_NO_REFS)
                return false;
        }
        SubCtx sv = substEnter(g, t);
        bool ok = true;
        for (size_t i = 0; i < t->sdef->fields.len && ok; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&t->sdef->fields, i);
            ok = rcEnumRootable(g, fd->type, depth + 1, hasRefs);
        }
        substLeave(g, sv);
        return ok;
    }
    /* kind-default: aligned with the default branch of `rcScanType` -- anything unrecognized counts
     * as not enumerable. */
    default:
        return false;
    }
}

/**
 * @brief Register a storage's reference roots when it is declared; when they cannot be
 *        enumerated, turn off every trigger in this function.
 *
 * @param g     The generator.
 * @param t     The declared type.
 * @param base  The storage's lvalue expression in C.
 */
/**
 * @brief Classify one declaration and register the roots it contributes.
 *
 * @param g        The generator.
 * @param t        Declared type; NULL is a no-op.
 * @param base     C spelling of the declared object.
 * @param isParam  True for a parameter declaration, whose view needs no root of its own.
 */
static void rcRootDeclLeaves(CG *g, Type *t, const char *base, bool isParam) {
    if (!g->rc.reclaim || !t) return;
    /* A view slot is a root in its own right: its `data` word may point at an rc block taken by
     * `new T[n]`, and `rcScanType` reports a view as having no reference slots (the elements live
     * behind the pointer, not in the C struct). */
    if (isView(t)) {
        /* A *parameter* view needs no root of its own: the caller's copy of the same view is what
         * keeps the block alive, and the caller's root table is the one a delegated sweep uses. Only
         * a local view can be the last word naming an rc block. */
        if (isParam) return;
        rcRootLeaves(g, t, base, 0);
        return;
    }
    RcScan sc = rcScanType(g, t, 0);
    if (sc == RC_CONSERVATIVE) {
        bool hasRefs = false;
        if (rcEnumRootable(g, t, 0, &hasRefs) && hasRefs) {
            rcRootLeaves(g, t, base, 0);
            return;
        }
        g->rc.rootsUnreliable = true;
        return;
    }
    if (sc == RC_NO_REFS) {
        /* No reference slots -- but the storage may still hold a view, whose `data` word is a root
         * (`new T[n]` blocks hang off it). Register those and nothing else. */
        bool hasRoots = false;
        if (rcEnumRootable(g, t, 0, &hasRoots) && hasRoots) rcRootLeaves(g, t, base, 0);
        return;
    }
    rcRootLeaves(g, t, base, 0);
}

/**
 * @brief Register the reference roots that live in one declaration, tagging each with its owner.
 *
 * The owner is what the root-table filter asks the plan about at a trigger point: every entry
 * registered while this call runs belongs to `base` (the local's C name) and is prunable unless
 * `pin` says its read is not a plain statement read.
 *
 * @param g        The generator.
 * @param t        Declared type; NULL is a no-op.
 * @param base     C spelling of the declared object.
 * @param isParam  True for a parameter declaration, whose view needs no root of its own.
 * @param pin      True when this storage must never be pruned.
 */
static void rcRootDeclImpl(CG *g, Type *t, const char *base, bool isParam, bool pin) {
    const char *savedOwner = g->rcRootOwner;
    unsigned char savedPin = g->rcRootPin;
    g->rcRootOwner = isParam ? NULL : base;
    g->rcRootPin = (isParam || pin) ? 1 : 0;
    rcRootDeclLeaves(g, t, base, isParam);
    g->rcRootOwner = savedOwner;
    g->rcRootPin = savedPin;
}

/**
 * @brief Register the reference roots that live in one declaration.
 *
 * @param g     The generator.
 * @param t     Declared type; NULL is a no-op.
 * @param base  C spelling of the declared object.
 * @param pin   True when this storage must never be pruned.
 */
static void rcRootDecl(CG *g, Type *t, const char *base, bool pin) {
    rcRootDeclImpl(g, t, base, false, pin);
}

/**
 * @brief Generate `EX_NEW`: allocate at the level the checker computed.
 *
 * The level may have been promoted because the value is stored somewhere longer-lived; this is
 * where memory with automatic reclamation is really taken. With a count a `slice<T>` view is
 * generated and the count is evaluated once: an impure count is marked `needTemp` by the checker
 * and stored into a temporary first.
 *
 * The `EX_NEW` arm of `genExprInner` lands here.
 *
 * @param g  The generator.
 * @param e  The `EX_NEW` node.
 * @return   The C text of the allocation expression or of the view literal.
 */
static const char *exNew(CG *g, Expr *e) {
    /* The context asked for the **owning** form of this buffer (`@buffer`), so the initializer is
     * that type's constructor with the element count: `buf<T>::withCap(n)`, named through the same
     * instance decoration methods use. */
    if (planNewAsBuffer(e) && planCallee(e)) {
        Buf nb;
        bufInit(&nb, g->arena);
        bufPuts(&nb, cMethodName(g, planAssocOwner(e), planCallee(e)));
        bufPutc(&nb, '(');
        bufPuts(&nb, genExpr(g, e->u.new_.count));
        cgImplicitArgs(g, &nb, planCallee(e), e, 1, false);
        bufPutc(&nb, ')');
        return bufCstr(&nb);
    }
    Type *w = subst(g, e->u.new_.type);
    /* Allocate at the level the checker computed, which may have been promoted because the value
     * is stored into a place that lives further out. This is where memory with automatic cleanup
     * is taken. */
    if (dbgOn("EXTC_DBG_ARENA")) arenaDriftCheck(g, e, "new");
    const char *ar = arenaRefAt(g, planArenaLevel(e));
    if (!e->u.new_.count) {
        /* The place of one T (or one [N]T) is simply its address. */
        /* With reclamation on, this storage comes from an **rc region**: `ref T` / `ref [N]T` are
         * reference slots that the counting functions (`extc_rc_initRef` / `storeRef` /
         * `register`) can reach, and counting only knows slab slots -- a pointer that lands in an
         * arena makes `extc_rc_slabOf` read garbage. A region is claimed by the arena's address
         * (see the table in `emitRuntimePrologue`), so its lifetime matches the arena's exactly.
         *
         * `new T[n]` (the next case) produces a `slice<T>` view, which is **not** a reference
         * slot: counting cannot reach its data pointer. The block is an rc slot all the same; the
         * view's `data` word is what keeps it alive, because `rcRootLeaves` registers `<base>.data`
         * for a view slot and the marker filters that word through `extc_rc_owns`. A large block
         * does not run into a slab size limit: `extc_rc_alloc` serves it from a slab of its own
         * size class. */
        if (g->rc.reclaim) {
            int lvl = planArenaLevel(e);
            cgRegClsNote(g, lvl, w);   /* the region class is a conjunction over the unit */
            /* Order: the type descriptor first (it must be visible in this statement), then the trigger
             * (it lands before the statement), and the allocation expression last -- all three use
             * the **same shard index** (see `rcAllocCore`).
             * Trigger route: ownership of the home arena / thread-local arena is decided by
 * `rcOwnKind` (the root table cannot see the calling frame's live references => the side that
 * does not own only records the owed collection). */
            const char *td = rcEmitTypeDesc(g, w);
            const char *base = arenaPrintf(g->arena, "(void *)&(%s)", ar);
            const char *core = rcAllocCore(g, base, lvl, rcOwnKind(g, lvl),
                arenaPrintf(g->arena, "(int64_t)sizeof(%s)", cType(g, w)), td);
            return arenaPrintf(g->arena, "((%s *)%s)", cType(g, w), core);
        }
        return arenaPrintf(g->arena,
            "((%s *)extc_arena_alloc(&%s, (int64_t)sizeof(%s), \"%s\", %d))",
            cType(g, w), ar, cType(g, w), g->path, e->line);
    }
    /* `T[n]` becomes a view `{ data, len }`, with the count evaluated
     * exactly once: an impure count is marked `needTemp` by the checker
     * and stored in a temporary first. */
    const char *n;
    if (planNeedTemp(e)) {
        const char *tmp = arenaPrintf(g->arena, "__extc_n%d", g->tmpSeq++);
        pfLine(g, "int64_t %s = (int64_t)(%s);", tmp, genExpr(g, e->u.new_.count));
        n = tmp;
    } else {
        n = genExpr(g, e->u.new_.count);
    }
    Type *st = subst(g, e->type);      /* the `slice<T>` the checker produced */
    /* Only a block at the **function-body level** goes through the rc region. That level is the one
     * where a replaced buffer has nowhere to go: an inner `{}` releases its arena when the block exits,
     * and `ARENA_HOME` means the *caller* named the release point, so both are bounded without the
     * collector. Routing those would pay for the runtime and reclaim nothing -- and it would pull units
     * that only hand arrays back to their caller out of the idle tier.
     *
     * The exception is a block whose **element type holds references**. An arena slot is not a
     * reference slot, so `extc_rc_storeRefSlot` cannot name the host of `v[i].r = x`: it falls to
     * `extc_rc_storeRefUnknown`, whose pin table holds one entry per store (and an overwritten
     * entry cannot be withdrawn once the arena zeroed the cell on reuse). Counting reaches slab
     * slots only, so such a block becomes an rc slot: the element slots are then the hosts, the
     * pin table stays empty, and the block's lifetime is the marker's business rather than the
     * block's. */
    const bool refElems = rcScanType(g, w, 0) != RC_NO_REFS;
    if (g->rc.reclaim && (planArenaLevel(e) == 1 || refElems)) {
        /* The block is an rc slot in the same region the arena would have used; the view's `data`
         * word is registered as a root (see `rcRootLeaves`), which is how the marker reaches it.
         * The block repeats one element every `sizeof(T)` bytes, so one repeated descriptor carrying
         * the element's own leaf offsets is an exact map for any runtime count. A scalar element
         * needs no descriptor (marking stops at the block in O(1)); a layout that cannot be
         * enumerated keeps the conservative scan. The same rule applies to `alloc<T>(n)` in
         * `exGencall`. */
        int lvl = planArenaLevel(e);
        Type *et = rcBlockElem(g, w);
        cgRegClsNote(g, lvl, et);   /* the slot layout the marker sees is one element repeated */
        const char *td = "(const ExtcRcType *)0";
        if (refElems) td = rcScanType(g, et, 0) == RC_CONSERVATIVE
            ? "((const ExtcRcType *)-1)" : rcEmitStridedDesc(g, et);
        const char *core = rcAllocCore(g, arenaPrintf(g->arena, "(void *)&(%s)", ar), lvl,
            rcOwnKind(g, lvl),
            arenaPrintf(g->arena, "(int64_t)(%s) * (int64_t)sizeof(%s)", n, cType(g, w)), td);
        return arenaPrintf(g->arena, "(%s){ .data = (%s *)%s, .len = (int64_t)(%s) }",
            cType(g, st), cType(g, w), core, n);
    }
    return arenaPrintf(g->arena,
        "(%s){ .data = (%s *)extc_arena_alloc(&%s, (int64_t)(%s) * (int64_t)sizeof(%s),"
        " \"%s\", %d), .len = (int64_t)(%s) }",
        cType(g, st), cType(g, w), ar, n, cType(g, w), g->path, e->line, n);
}

/**
 * @brief Generate `EX_GENCALL`: `alloc<T>(n)` and the batch copy `copyInto`.
 *
 * `alloc<T>(n)` asks the arena level the checker chose for room for n Ts and returns a pointer.
 * Zeroing is not this path's job: `extc_arena_alloc` zeroes every allocation, and the language's
 * promise rests on it -- bytes read after a lifetime ended are always initialized bytes.
 * `copyInto<T>(dst, src, n)` is checked by the checker and lowered here to one checked
 * `memmove`; its storage is the caller's, so no place owns it and its type is the count.
 *
 * The `EX_GENCALL` arm of `genExprInner` lands here.
 *
 * @param g  The generator.
 * @param e  The `EX_GENCALL` node.
 * @return   The C text of the call expression.
 */
static const char *exGencall(CG *g, Expr *e) {
    /* `alloc<T>(n)`: ask the arena of the level the checker chose for the place of n values of T,
     * and hand back a pointer to it.
     *
     * Zeroing is not this path's job: `extc_arena_alloc` zeroes every allocation, and that is what
     * makes the language's promise hold -- a byte read after its lifetime ends is always an
     * initialized byte. It does so for the cheapest sufficient set of bytes: a block obtained from
     * `calloc` is zero throughout, so only a reused block (one the spare handed back) needs the
     * `memset`. */
    const char *gcName = e->u.gencall.name;
    /* `extc_sizeOf<T>()` / `extc_viewOfT<T>(p, n)`: the buffer's two doors. Neither emits a
     * runtime: the first is `sizeof`, the second is a struct literal. */
    /* Weak references: the handle is three words the library stores, turned back into an object by
     * the runtime. Only the generator can write T out, and the checker already typed weakUpgrade as a
     * ?ref T, whose null value is exactly the NULL returned once the object is gone. */
    if (isWeakPrimitiveName(gcName)) {
        const char *wt = cType(g, ttBase(subst(g, *(Type **)vecAt(&e->u.gencall.targs, 0))));
        if (strcmp(gcName, "weakAddr") == 0)
            return arenaPrintf(g->arena, "((int64_t)(uintptr_t)(void *)(%s))",
                               genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 0)));
        g->needWeak = true;   /* the unit now carries the weak half of the runtime */
        if (strcmp(gcName, "weakTag") == 0)
            return arenaPrintf(g->arena, "((int64_t)extc_rc_weakTag((void *)(%s)))",
                               genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 0)));
        if (strcmp(gcName, "weakGen") == 0)
            return arenaPrintf(g->arena, "((int64_t)extc_rc_weakGen((void *)(%s)))",
                               genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 0)));
        return arenaPrintf(g->arena,
            "((%s *)(void *)extc_rc_weakGet((void *)(uintptr_t)(%s), (uint64_t)(%s), (uint64_t)(%s)))",
            wt, genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 0)),
            genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 1)),
            genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 2)));
    }
    if (isBufPrimitiveName(gcName)) {
        if (strcmp(gcName, "extc_sizeOf") == 0)
            return arenaPrintf(g->arena, "((int64_t)sizeof(%s))",
                               cType(g, subst(g, *(Type **)vecAt(&e->u.gencall.targs, 0))));
        if (strcmp(gcName, "extc_viewOfT") == 0) {
            const char *btn = cType(g, subst(g, *(Type **)vecAt(&e->u.gencall.targs, 0)));
            Type *bst = subst(g, e->type);   /* the `mut slice<T>` the checker produced */
            return arenaPrintf(g->arena,
                "(%s){ .data = (%s *)(%s), .len = (int64_t)(%s) }",
                cType(g, bst), btn,
                genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 0)),
                genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 1)));
        }
        /* `elemPut<T>(v, i, val)`: store into a slot that holds no element, leaving the old
         * bytes alone. An ordinary store is a *replacement* and the generator drops the old
         * content first; a container over reused storage cannot afford that, because "old
         * content" there is whatever the storage's previous user left behind. The value is
         * transferred into the slot, so a name it came from is marked moved. */
        if (strcmp(gcName, "elemPut") == 0) {
            Expr *vArg = *(Expr **)vecAt(&e->u.gencall.args, 0);
            Type *vt = ttBase(subst(g, vArg->type));
            Type *et = *(Type **)vecAt(&vt->targs, 0);
            const char *vv = arenaPrintf(g->arena, "__extc_elv%d", g->tmpSeq++);
            const char *ii = arenaPrintf(g->arena, "__extc_epi%d", g->tmpSeq++);
            g->pfMode = 1;
            pfLine(g, "%s %s = (%s);", cType(g, vt), vv, genExpr(g, vArg));
            pfLine(g, "int64_t %s = (int64_t)(%s);", ii,
                   genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 1)));
            Expr *valArg = *(Expr **)vecAt(&e->u.gencall.args, 2);
            if (valArg->kind == EX_IDENT && typeNeedsDrop(g, et, 0)) {
                const char *nm = plainIdentCName(g, valArg);
                if (nm) noteMoved(g, nm);
            }
            if (g->rc.reclaim && et->kind == TY_REF) {
                /* A buffer slot is an external root until pop, clear or
                 * relocation. The slot barrier uses the registered old
                 * value for external memory, never recycled buffer bytes. */
                pfLine(g, "extc_rc_storeRefSlot((void **)&%s.data[%s], (void *)(%s));",
                       vv, ii, genExpr(g, valArg));
            } else if (typeNeedsDrop(g, et, 0)) {
                /* Materialise first: the value can be a field of the same storage. */
                const char *tv = arenaPrintf(g->arena, "__extc_epv%d", g->tmpSeq++);
                pfLine(g, "%s %s = (%s);", cType(g, et), tv, genExpr(g, valArg));
                pfLine(g, "%s.data[%s] = %s;", vv, ii, tv);
            } else {
                pfLine(g, "%s.data[%s] = (%s);", vv, ii, genExpr(g, valArg));
            }
            g->pfMode = 0;
            return "true";
        }
        /* `elemDrop` / `elemTake` are buffer primitives too, but their text is emitted below:
         * they write the statement prefix, so they cannot be one expression. */
    }
    if (strcmp(gcName, "elemDrop") == 0 || strcmp(gcName, "elemTake") == 0) {
        /* `elemDrop<T>(v, from, to)` / `elemTake<T>(v, i)`: the element's `@drop` hook run in
         * place, and a move out of a view slot. Both are emitted into the **statement prefix**:
         * the container calls them before it lowers its own length, so the hooks still see a slot
         * the container claims, and the prefix is where a hook that must run before the statement
         * belongs. The view is a struct literal, so it is materialised into a temporary and read
         * from there -- evaluating the argument twice would build two copies and drop through the
         * wrong one. */
        const bool take = gcName[4] == 'T';
        Expr *vArg = *(Expr **)vecAt(&e->u.gencall.args, 0);
        Type *vt = ttBase(subst(g, vArg->type));
        Type *et = *(Type **)vecAt(&vt->targs, 0);
        /* An element type with no hook has nothing to run, and the loop would visit every slot
         * for nothing: `clear` on a byte buffer has to stay O(1). */
        if (!take && !typeNeedsDrop(g, et, 0)) return "(void)0";
        /* A move out of a slot is only an operation when the element owns something: the slot
         * must be zeroed so the container's later hook pass does not run on a copy that already
         * left. For an element with no storage the move **is** the value, and zeroing would be a
         * `memset` of a slot the same statement stops reading (the container lowers its length or
         * clears its tag), so a `vector<i64>` pop stays two loads. */
        if (take && !typeNeedsDrop(g, et, 0)) {
            const char *vv = arenaPrintf(g->arena, "__extc_elv%d", g->tmpSeq++);
            g->pfMode = 1;
            pfLine(g, "%s %s = (%s);", cType(g, vt), vv, genExpr(g, vArg));
            g->pfMode = 0;
            return arenaPrintf(g->arena, "%s.data[(int64_t)(%s)]", vv,
                               genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 1)));
        }
        const char *vv = arenaPrintf(g->arena, "__extc_elv%d", g->tmpSeq++);
        g->pfMode = 1;
        pfLine(g, "%s %s = (%s);", cType(g, vt), vv, genExpr(g, vArg));
        if (take) {
            const char *ii = arenaPrintf(g->arena, "__extc_eii%d", g->tmpSeq++);
            const char *rr = arenaPrintf(g->arena, "__extc_eir%d", g->tmpSeq++);
            pfLine(g, "int64_t %s = (int64_t)(%s);", ii,
                   genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 1)));
            pfLine(g, "%s %s = %s.data[%s];", cType(g, et), rr, vv, ii);
            /* Zero the slot: the element now lives in the returned value, and the container must
             * not run its hook for a slot it no longer owns when it is later cleared. */
            pfLine(g, "memset((void *)&%s.data[%s], 0, sizeof(%s));", vv, ii, cType(g, et));
            g->pfMode = 0;
            return rr;
        }
        const char *fi = arenaPrintf(g->arena, "__extc_efi%d", g->tmpSeq++);
        const char *ti = arenaPrintf(g->arena, "__extc_eti%d", g->tmpSeq++);
        const char *ei = arenaPrintf(g->arena, "__extc_eei%d", g->tmpSeq++);
        pfLine(g, "int64_t %s = (int64_t)(%s);", fi,
               genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 1)));
        pfLine(g, "int64_t %s = (int64_t)(%s);", ti,
               genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 2)));
        /* Clamped against the view's own length: the container passes a range it derived from that
         * length, and the clamp is what makes an out-of-range bound a no-op instead of a walk past
         * the end. */
        pfLine(g, "for (int64_t %s = %s; %s < %s && %s < %s.len; %s++) {", ei, fi, ei, ti, ei, vv, ei);
        g->indent++;
        genDropValue(g, arenaPrintf(g->arena, "%s.data[%s]", vv, ei), et, 0);
        /* Zero the slot after its hook ran. Slots at and beyond the length are then always zero,
         * which is what lets a store into the next slot drop the old content unconditionally:
         * a hook is a no-op on a zero value. */
        pfLine(g, "memset((void *)&%s.data[%s], 0, sizeof(%s));", vv, ei, cType(g, et));
        g->indent--;
        pfLine(g, "}");
        g->pfMode = 0;
        /* A statement primitive: the expression slot holds nothing, and `(void)` keeps a
         * `-Wunused-value` out of the generated C. */
        return "(void)0";
    }

    if (isCopyIntoName(gcName)) {
        /* `copyInto<T>(dst, src, n)`: one checked `memmove`. The view type comes from the
         * DESTINATION argument, not from `e->type` -- this call's type is `i64` (the count it
         * returns), so the slice has to be read off the argument the checker already typed.
         * `@unchecked` names the `..._copyU` variant, which checks neither the count nor the
         * storage. */
        Expr *dArg = *(Expr **)vecAt(&e->u.gencall.args, 0);
        Type *vt = subst(g, dArg->type);
        return arenaPrintf(g->arena,
            "%s((%s)(%s), (%s)(%s), (int64_t)(%s), \"%s\", %d)",
            viewCopier(g, vt, g->uncheckedBody), cType(g, vt),
            genExpr(g, dArg),
            cType(g, vt),
            genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 1)),
            genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 2)),
            g->path, e->line);
    }
    const char *tn = cType(g, subst(g, *(Type **)vecAt(&e->u.gencall.targs, 0)));
    const char *n = genExpr(g, *(Expr **)vecAt(&e->u.gencall.args, 0));
    /* The level comes from the checker as well, with `alloc` meaning
     * the current block, so `g->blkLevel` is not counted here. */
    const char *ar = arenaRefAt(g, planArenaLevel(e));
    /* The `T *` returned by `alloc<T>(n)` is a reference type and is caught by reference slots =>
     * with reclamation on it must be a slab slot too, for exactly the reason given at `exNew` (a
     * region is claimed by the arena's address). */
    if (g->rc.reclaim) {
        int lvl = planArenaLevel(e);
        Type *et = subst(g, *(Type **)vecAt(&e->u.gencall.targs, 0));
        cgRegClsNote(g, lvl, et);   /* `alloc<T>(n)`: `et` is the element the block repeats */
        /* A block of `n` elements repeats one element every `sizeof(T)` bytes: one repeated
         * descriptor with the element's own leaf offsets is an exact map for any runtime `n`. A
         * scalar element needs no descriptor (marking stops at the block in O(1)); a layout that
         * cannot be enumerated keeps the conservative scan. */
        Type *elt = rcBlockElem(g, et);
        RcScan es = rcScanType(g, elt, 0);
        const char *td = "(const ExtcRcType *)0";
        if (es == RC_CONSERVATIVE) td = "((const ExtcRcType *)-1)";
        else if (es == RC_LEAF_REFS) td = rcEmitStridedDesc(g, elt);
        const char *core = rcAllocCore(g, arenaPrintf(g->arena, "(void *)&(%s)", ar), lvl,
            rcOwnKind(g, lvl),
            arenaPrintf(g->arena, "(int64_t)(%s) * (int64_t)sizeof(%s)", n, tn), td);
        return arenaPrintf(g->arena, "(%s *)%s", tn, core);
    }
    return arenaPrintf(g->arena,
        "(%s *)extc_arena_alloc(&%s, (int64_t)(%s) * (int64_t)sizeof(%s), \"%s\", %d)",
        tn, ar, n, tn, g->path, e->line);
}

/**
 * @brief Generate `EX_COALESCE`: the `??` null test and fallback value.
 *
 * When the subject is impure (`f() ?? -1`), it is evaluated into a temporary before the test so a
 * side effect cannot happen twice. The fallback side is explicitly cast to the result type because
 * C's `?:` applies the usual arithmetic conversions to both arms (see the function body).
 *
 * The `EX_COALESCE` arm of `genExprInner` lands here.
 *
 * @param g  The generator.
 * @param e  The `EX_COALESCE` node.
 * @return   The C text of the conditional expression.
 */
static const char *exCoalesce(CG *g, Expr *e) {
    Type *mt = e->u.coalesce.main->type;
    const char *m;
    if (planNeedTemp(e)) {
        /* An impure subject (`f() ?? -1`) is computed once into a temporary, and the conditional
         * then reads that variable, so nothing is evaluated twice. `flushPrefix` emits these lines
         * before the enclosing statement. */
        const char *tmp = arenaPrintf(g->arena, "__extc_c%d", g->tmpSeq++);
        pfLine(g, "%s %s = %s;", cType(g, mt), tmp, genExpr(g, e->u.coalesce.main));
        m = tmp;
    } else {
        m = genExpr(g, e->u.coalesce.main);
    }
    const char *fb = genExpr(g, e->u.coalesce.fallback);

    /* The fallback side is cast to the result type explicitly, because C's `?:` applies the usual
     * arithmetic conversions to its two arms: an `int64_t` and an `int` together can silently widen
     * the result, an f32 payload next to a double literal being the typical case. The checker
     * already guarantees that the fallback fits the result type, so this only makes the intended
     * type visible in the generated C.
     *
     * Only a builtin scalar is cast this way: C cannot cast to an array type, so
     * `option<[3]i32> ?? arr` would stop compiling.
     *
     * The cast goes to the result type, the payload T, not to `option<T>` itself. */
    Type *rt = mt;
    if (mt && mt->kind != TY_REF && mt->targs.len > 0)
        rt = *(Type **)vecAt(&mt->targs, 0);
    bool scalar = rt && (rt->kind == TY_BUILTIN || rt->kind == TY_REF);
    const char *rhs = scalar
        ? arenaPrintf(g->arena, "((%s)(%s))", cType(g, rt), fb) : fb;

    if (mt && mt->kind == TY_REF) {
        /* A `?ref T` is a plain pointer in C, so a null test is enough. */
        return arenaPrintf(g->arena, "((%s) != ((void *)0) ? (%s) : %s)", m, m, rhs);
    }
    bool isOpt = isProtoType(mt, "option", 1);
    const char *tag = isOpt ? "some" : "success";
    return arenaPrintf(g->arena, "((%s).tag == %s_%s ? (%s).u.%s._0 : %s)",
                       m, cType(g, mt), tag, m, tag, rhs);
}

/**
 * @brief Generate `EX_ENUMVAL`: constructing an enum variant value.
 *
 * An enum without payloads is a C enum and the variant itself is a constant; an enum with
 * payloads is `struct { tag; union }` in C, so even a payloadless variant is constructed, and a
 * payload variant fills `._0`, `._1`, ... in the union.
 *
 * The type name must account for a generic instance: the C name of an instantiated enum
 * (`maybe_i64`) is not in the type table, so the type the checker resolved, recorded in
 * `assocOwner`, is preferred.
 *
 * The `EX_ENUMVAL` arm of `genExprInner` lands here.
 *
 * @param g  The generator.
 * @param e  The `EX_ENUMVAL` node.
 * @param staticInit  Emit a brace initializer and fold each payload as static data.
 * @return   The C text of the enum constant or of the construction expression.
 */
static const char *exEnumval(CG *g, Expr *e, bool staticInit) {
    const char *tn = e->u.enumval.typeName;
    const char *vn = e->u.enumval.variant;
    /* The instantiated name of a generic enum (`maybe_i64`) is not in
     * the type table, so the type the checker resolved, recorded in
     * `assocOwner`, is preferred. */
    Type *et = planAssocOwner(e);
    if (!et && g->tt) et = ttFromName(g->tt, tn);
    /* Inside a generic instance `tn` is the template's name (`option_T`), while the instance's C
     * name is `option_i32`. With an `assocOwner` present, `subst` plus `cType` gives the real name;
     * without it the emitted name does not exist. */
    if (et) {
        Type *rt = subst(g, et);
        if (rt && rt->name) tn = rt->name;
    }
    bool payload = et && et->kind == TY_ENUM && et->edef && enumHasPayload(et->edef);

    /* An enum without payloads is a plain C enum, so the variant is
     * itself a constant. */
    if (!payload)
        return arenaPrintf(g->arena, "%s_%s", tn, vn);

    /* An enum with payloads is a `struct { tag; union }` in C, so even
     * a payloadless variant has to be constructed:
     * `(shape){ .tag = shape_dot }`. */
    if (e->u.enumval.args.len == 0)
        return staticInit ? arenaPrintf(g->arena, "{ .tag = %s_%s }", tn, vn) :
                            arenaPrintf(g->arena, "(%s){ .tag = %s_%s }", tn, tn, vn);

    Buf b;
    bufInit(&b, g->arena);
    if (!staticInit) bufPrintf(&b, "(%s)", tn);
    bufPrintf(&b, "{ .tag = %s_%s, .u.%s = {", tn, vn, vn);
    for (size_t i = 0; i < e->u.enumval.args.len; i++) {
        Expr *pa = *(Expr **)vecAt(&e->u.enumval.args, i);
        if (i) bufPuts(&b, ", ");
        bufPrintf(&b, "._%zu = %s", i, staticInit ? genStaticInit(g, pa) : genExpr(g, pa));
        /* A payload stores the operand **inside** the constructed value, so a plain name is
         * transferred: the payload owns what the name held. Marking the move keeps the name's own
         * drop from handing the same storage back a second time (`readLine` returning `some(s)`
         * is the shape that exposed it -- the frame dropped `s` and the caller looked at freed
         * bytes). */
        if (pa && pa->kind == EX_IDENT && typeNeedsDrop(g, subst(g, pa->type), 0)) {
            const char *nm = plainIdentCName(g, pa);
            if (nm) noteMoved(g, nm);
        }
    }
    bufPuts(&b, "} }");
    return bufCstr(&b);
}
