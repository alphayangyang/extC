#include "legacy_analysis.h"
#include "check_placement.h"
#include "plan.h"
#include "dbg.h"
#include <stdlib.h>


/** @brief Finalize Legacy Arena choices after checking the module. */
void legacyFinishPlacement(Checker *checker, Module *m) {
    TypeTable *tt = checker->tt;
    Ctx *ctx = checker->ctx;
    Arena *arena = checker->arena;
    CloseCtx closeCtx = {m, tt, checker};
    closeReach(&closeCtx, REACH_HOME, roundNeedsHome);

    /* Single authority for arena levels: the checker hands codegen every decision it
     * needs, and codegen validates nothing on its own.
     *
     * While a body is being checked, `needsHome` has only the direct criterion (the body
     * contains a `new` and the return type carries a reference); the other half -- "the
     * function needs a home arena because it calls one that does" -- waits for the
     * transitive closure above. The `arenaLevel` computed at that point is therefore the
     * block level, while the generated C allocates as if the arena were a home arena. A
     * longer-lived arena is only safer, so this was not a hole, but it left two
     * authorities: an out-parameter allocation fell from the home arena back to a block
     * arena, which is what a golden test caught.
     *
     * Once the closure has run, every `new` in a function that needs a home arena is
     * rewritten to `ARENA_HOME`, so codegen's `arenaRefAt` consults only the number the
     * checker produced, never a per-function home flag. */
    {
        Vec all; allFunctions(arena, m, &all);
        /* An instance's arena sites are the template's arena sites.
         *
         * `funcInstance` copies the template shallowly (`*in = *tmpl`), which copies the
         * `arenaSites` *struct*: same backing array, but the length as it stood at that
         * moment. An instance is created at a call site, and the calling function may be
         * declared before the template, so the template's own body was often checked
         * **after** the copy - and `vecPush` on the template then moved a length the
         * instance never saw. The instance was left with an empty list, so the pass below
         * never gave it a home arena, while its body (the template's, shared) had already
         * been rewritten to read `(*__extc_home)`: `f_i32` in
         * `tests/arena-promoted/R2a_generic_instance_first.extc` took no `__extc_home`
         * parameter and gcc rejected the generated C. Re-point both at one list here, once
         * every body has been checked, and the whole final phase agrees by construction.
         *
         * Placing the same `Expr*` twice is harmless: every pass below is idempotent for a
         * site (the level it computes does not depend on how often it runs). */
        for (size_t i = 0; i < all.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&all, i);
            if (planTemplate(f) && !f->stagedBody) anSetArenaSites(f, anArenaSites(planTemplate(f)));
        }

        /* Recompute the direct `needsHome` criterion for every function, uniformly.
         *
         * The criterion in `checkFunc` (the body allocates and the return type carries a
         * reference) is evaluated only while that body is being checked, and a generic
         * instance's body is never checked on its own (`checkFunc` returns early for an
         * instance, where `planTemplate(fx)` is non-NULL). An instance's `needsHome` is
         * therefore only the shallow copy made
         * when it was created (`*in = *tmpl`, see `funcInstance`), so it inherits from
         * whichever function was created first and the same program behaves differently
         * under a different declaration order:
         *   - caller first: the instance is created before its template is checked, so
         *     `needsHome` is false. Codegen then emits no `__extc_home` parameter while
         *     the template's `new` has already been rewritten to `(*__extc_home)`, and
         *     the generated C does not compile (gcc: `__extc_home` undeclared).
         *   - template first: everything works.
         *
         * So, after the closure above (all bodies checked, `arenaSites` final), recompute
         * it once for every function -- instances and methods included -- using the
         * substituted return type. Declaration order does not matter.
         *
         * Only the direct criterion is recomputed here; the "needs a home arena because it
         * calls one that does" half stays with the closure above. The recompute is
         * idempotent: it only sets the flag (`|=`), never clears it, so a result the
         * closure produced survives. */
        for (size_t i = 0; i < all.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&all, i);
            if (f->isExtern || !f->body) continue;
            Type *rt = f->ret;
            if (rt && f->typeParams.len > 0 && f->targs.len == f->typeParams.len)
                rt = ttSubstitute(checker->tt, rt, &f->typeParams, &f->targs);
            if (stmtHasNew(f->body) &&
                ((rt && typeContainsRef(checker->tt, rt)) || stmtStoresThroughDeref(checker, f->body, f)))
                anSetNeedsHome(f, true);
        }

        /* Recompute the escape-sensitive home-arena decision: the analysis writes last and
         * the checks only read.
         *
         * While a body was being checked, `computeEscapes` could not see the callee effect
         * summaries (the call-graph closure had not run yet), so `l` in `pushOne(l, 7)` was
         * not marked as escaping even though the later `sink(out, l)` publishes it. The home
         * arena then came out as the caller's own frame, so whatever the callee put into the
         * container was released as soon as this call returned.
         *
         * The closure has run now, so recompute the escape set (`computeEscapes` reads
         * `callsNeedsHome` and the summaries) and update `arenaArg` at those sites. */
        /* Run a few rounds (at most four). `computeEscapes` decides its own fixed point against the
         * `isEscapeeName` set as it stands at that moment, and the names it marks need other
         * call sites to propagate them, so one round is not enough. A few rounds push it to the
         * fixed point; there are few functions, so the cost is negligible, and `computeEscapes`
         * itself is capped at 32 rounds. */
        for (int round = 0; round < 4; round++) {
            bool changed = false;
            for (size_t i = 0; i < all.len; i++) {
                FuncDef *f = *(FuncDef **)vecAt(&all, i);
                if (f->isExtern || !f->body) continue;
                size_t before = checker->escapees.len;
                legacyCollectEscapes(checker, f, false);
                if (checker->escapees.len != before) changed = true;
            }
            if (!changed) break;
        }
        /* Decide on the union of the escape sets of all functions. `checker->escapees` is the escape
         * set of the function currently being checked (it is rebuilt per function), while the
         * question asked here is whether a name can be moved out of the function it belongs
         * to, which is a different question.
         *
         * So take the union, conservatively: a name marked as escaping in any function counts
         * as possibly escaping. The direction is safe, since over-counting only makes the
         * home arena longer-lived: it costs memory but never misses an escape. */
        for (size_t i = 0; i < all.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&all, i);
            if (f->isExtern || !f->body) continue;
            legacyCollectEscapes(checker, f, true);   /* union mode: keeps what earlier functions added */
        }
        for (size_t i = 0; i < checker->eSites.len; i++) {
            EArenaSite *rec = *(EArenaSite **)vecAt(&checker->eSites, i);
            if (!rec || !rec->call) continue;
            if (rec->overflow) {        /* args not all recorded => home arena (always sound) */
                planSetArenaArg(rec->call, ARENA_HOME);
                planSetArenaArgPending(rec->call, false);
                continue;
            }
            /* The minimum depth over the recorded destinations, with `seen` to say whether a
             * value has been seen at all (INV-S).
             *
             * `nd == 0` must not double as "nothing seen yet" and as "this destination lives
             * outside the frame": depth 0 is the *shallowest* there is, so a loop keyed on
             * `nd` alone computes the **maximum** instead of the minimum -- `argDepth = {0, 1}`
             * comes out as 1, and the call hands over the caller's own block arena where it has to
             * hand over the home arena. The generated program then reads a block that has already
             * been released (heap-use-after-free). Two separate representations remove
             * the ambiguity -- no argument recorded leaves `nd` at 0, which still means "home
             * arena", the conservative answer. */
                        /* How shallow the destination is: one shared implementation with the zone channel.
             * `rec->overflow` was already handled by the `continue` in the branch above. */
            int nd = callSiteMinDestDepth(checker, rec);
            /* Write the new homeDepth onto `arenaArg`, by the same rules as `setCallArenaArg`. */
            int want = (nd <= 0) ? ARENA_HOME : nd;
                        /* Promotion (the call-result cell of `promoteInto2`) may already have moved the arena to
             * the **longer-lived** side: take the min of both requirements, do not raise it back.
             * `ARENA_HOME` (-1) is the longest-lived side. */
            {
                int cur = planArenaArg(rec->call);
                if (cur == ARENA_HOME || (cur >= 1 && cur < want)) want = cur;
            }
            if (planArenaArg(rec->call) != want) planSetArenaArg(rec->call, want);
            planSetArenaArgPending(rec->call, false);
        }

        /* Long-running memory: replay the "stored at level k" fact table to a fixed point.
         *
         * Why repeat: one fact can only promote the sites it touches, and once those sites
         * are longer-lived, other facts can promote as well, so keep going until a round
         * changes nothing. It is the same iteration as the four rounds over `EArenaSite` and
         * the transitive closure of `needsHome`.
         *
         * Why that is correct: a site's final level is the smallest level among all the
         * constraints that reach it, and `promoteInto` only moves a level down, that is, it
         * only extends a lifetime, so replay is monotone and must converge on that minimum.
         * The 32-round cap is the same number as the cycle guard inside `promoteInto`. */
        int solveRounds = 0;
        checker->lvlSolving = true;            /* no recording during replay: this really happened */
        size_t nFacts = checker->lvlFacts.len;          /* snapshot: frozen while solving */
        /* "Nothing changed" is read from the plan write counter, not from the return value of
         * promoteInto: that value answers "every allocation inside this value could reach the
         * level", which stays true forever once it holds and would keep the loop running its
         * full 32 rounds on every module. A round that writes no plan result cannot change
         * what a later round computes, so it is the fixed point. */
        resultsCountMutations(true);
        for (int round = 0; round < 32; round++) {
            long long writesBefore = resultsMutationCount();
            for (size_t i = 0; i < nFacts; i++) {
                LvlFact *f = *(LvlFact **)vecAt(&checker->lvlFacts, i);
                if (!f || !f->val) continue;
                if (dbgOn("EXTC_DBG_ZONE"))
                    fprintf(stderr, "[replay] kind=%d at=%d\n", (int)f->val->kind, f->at);
                promoteInto(checker, f->val, f->at);
            }
            solveRounds++;
            if (resultsMutationCount() == writesBefore) break;
        }
        resultsCountMutations(false);
        checker->lvlSolving = false;
        if (checker->fxOn) { checker->fxReplayRounds += solveRounds; checker->fxReplayFacts += (long)nFacts; }
        if (dbgOn("EXTC_DUMP_LVL"))
            fprintf(stderr, "[lvl] %zu level facts, converged after %d round(s)\n",
                    checker->lvlFacts.len, solveRounds);

                /* Route C: merge the candidate regions of a "possible cycle" into the shallowest layer.
         *
         * Must run **after the solve and before placement**: the solve produces each site's final
         * `anMinAt` (merge input), and placement then writes `arenaLevel`/`refDepth` from it (merge
         * output). Scopes are all closed by then, so this only reads site pointers and never
         * resolves names. See `CycleMerge` / `applyCycleMerges`. */
        /* Classic only. Feed proven escape paths back before cycle merging, home ABI
         * closure and code generation all consume the selected levels. */
        if (!ctx->hasError && !ctx->mirTransfers) legacyStrengthenLifetimes(checker, &all);
        applyCycleMerges(checker);

        int fixed = 0, keptBlock = 0;
        for (size_t i = 0; i < all.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&all, i);
            Vec as_ = anArenaSites(f);
            for (size_t j = 0; j < as_.len; j++) {
                Expr *site = *(Expr **)vecAt(&as_, j);
                if (site->kind == EX_NEW || site->kind == EX_GENCALL) {
                    /* The solver has finished, so place the site as the single authority:
                     *   - `escaped` (some path that touched it demanded a lifetime beyond
                     *     this frame) => the home arena (the arena the caller chose);
                     *   - otherwise => the block level the solver produced, which inside a
                     *     loop means reclaimed every iteration.
                     *
                     * An unconditional "needs a home arena => home arena" fallback would pin
                     * per-iteration temporaries that never escape there until the frame
                     * ended. */
                    if (dbgOn("EXTC_DBG_MINAT"))
                        fprintf(stderr, "[minAt] %-8s line=%-4d minAt=%-3d arena=%d\n",
                                f->name ? f->name : "?", site->line, anMinAt(site), planArenaLevel(site));
                    if (dbgOn("EXTC_DBG_SITE2"))
                        fprintf(stderr, "[site2] %-10s minAt=%d lexi=%d arena=%d home=%d kind=%d\n",
                                f->name?f->name:"?", anMinAt(site), anLexicalLevel(site),
                                planArenaLevel(site), anNeedsHome(f)?1:0, (int)site->kind);
                    if (dbgOn("EXTC_DBG_S3"))
                        fprintf(stderr, "[s3] %-8s minAt=%d lexi=%d arena=%d home=%d kind=%d\n",
                                f->name?f->name:"?", anMinAt(site), anLexicalLevel(site),
                                planArenaLevel(site), anNeedsHome(f)?1:0, (int)site->kind);
                    int want;                            /* the arena it finally belongs to */
                    if (anMinAt(site) == 0) {
                        want = ARENA_HOME;              /* must outlive this frame => home arena */
                    } else if (anMinAt(site) >= 1) {
                        want = anMinAt(site);             /* must live to level k => block arena k */
                    } else {
                        /* No constraint touched it, so use its own level.
                         * `arenaLevel` cannot be consulted here: the provisional pass already
                         * rewrote every site in a function that needs a home arena to the
                         * not-yet-decided value. */
                        want = anLexicalLevel(site) >= 1 ? anLexicalLevel(site) : 1;
                    }
                    if (planArenaLevel(site) != want) {
                        planSetArenaLevel(site, want);
                        anSetRefDepth(site, arenaDepthOf(want));   /* the single conversion point */
                        if (want == ARENA_HOME) fixed++; else keptBlock++;
                    }
                } else if (site->arenaArgPending) {
                    /* A call site that hands an arena down is settled **after** the fixed
                     * point below, from the callee's `usesHome`, and deliberately not here:
                     * codegen appends the extra argument exactly when the callee's
                     * `usesHome` is set, so the value has to come from that same flag.
                     * Answering from the *owning* function's `needsHome` answers a
                     * different question (does this body have a home, not does the
                     * callee take one) and leaves the site with a block
                     * level: the caller then passes `&__extc_a[1]` while no such array is
                     * declared, and `tests/arena-promoted/R2a` stops compiling. */
                    (void)0;
                }
            }
        }
        if (dbgOn("EXTC_DUMP_LVL"))
            fprintf(stderr, "[lvl] decided: %d sites in the home arena, %d kept at block level\n", fixed, keptBlock);

    /* ------------------------- the precise question a signature needs
     * `usesHome` is the narrow counterpart of `needsHome`: the per-node rule (a site that really
     * sits in the home arena, or handing this function's home on to a callee) is in `bodyReaches`
     * under `REACH_USES_HOME`, and the closure is the same one every other property uses. */
    closeReach(&closeCtx, REACH_USES_HOME, roundUsesHome);


    /* Settle every call site that hands an arena down, now that `usesHome` is final.
     *
     * This is the one place the value is decided, and it is decided by the flag codegen
     * reads to decide *whether* to pass anything at all: a callee that takes a home
     * parameter gets the caller's own, `__extc_home`, which its caller handed to it. The
     * fixed point above guarantees the caller has one - a body that calls a function with
     * `usesHome` is marked itself - so no arena array has to be materialized here, and the
     * `__extc_a` a function declares stays tied to the sites that really allocate.
     *
     * Anything left pending is a callee that takes no home parameter, so its site passes
     * nothing and the field is not read. */
    for (size_t i = 0; i < all.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&all, i);
        Vec as_ = anArenaSites(f);
        for (size_t j = 0; j < as_.len; j++) {
            Expr *site = *(Expr **)vecAt(&as_, j);
            /* A recorded destination decides on its own (`markCallHomeIfEscaping`); otherwise the
             * callee has to take a home parameter for the site to matter at all. */
            if (!site->arenaArgPending || !planCallee(site)) continue;
            if (anHomeDepth(site) == 0 && !planUsesHome(planCallee(site))) continue;
            /* Hand the block the result is stored in when `markCallHomeIfEscaping` recorded one: the
             * value only has to live as long as its destination, and the home arena would keep every
             * round of a loop alive (`buf b = make() ?? dflt` inside a loop leaked one per round).
             * A site that escaped afterwards carries `-1` and goes home. */
            planSetArenaArg(site, anHomeDepth(site) >= 2 ? anHomeDepth(site) : ARENA_HOME);
            planSetArenaArgPending(site, false);
        }
    }

        /* Recompute every site's `refDepth` from its final level, whether or not the level
         * changed.
         *
         * Why: the
         * `anSetRefDepth(site, ...` in the placement loop above sits inside
         * `if (planArenaLevel(site) != want)`. For a site that the provisional pass had already
         * set to `ARENA_HOME` and the solver also placed in `ARENA_HOME`, the level did not
         * change, so that assignment never ran and `refDepth` kept a value that had been
         * damaged midway. Measured: the site of `alloc<i32>(1)` had `refDepth` 0, meaning
         * "must outlive this frame", while its level says 1, so the two contradicted each
         * other and the user saw "borrowed from depth 0", which makes no sense for an
         * allocation that lives in a block arena.
         *
         * The rule, and it was always the design rule: `refDepth` and `arenaLevel` must be
         * two ways of stating the same number, so sync them unconditionally after placement. */
        for (size_t i = 0; i < all.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&all, i);
            Vec as_ = anArenaSites(f);
            for (size_t j = 0; j < as_.len; j++) {
                Expr *site = *(Expr **)vecAt(&as_, j);
                if (site->kind != EX_NEW && site->kind != EX_GENCALL) continue;
                anSetRefDepth(site, arenaDepthOf(planArenaLevel(site)));   /* keep the two in sync */
            }
        }
        /* `EXTC_DBG_HOME=1` prints, for every function, the two home flags and the arena
         * levels of its sites. Kept because the pair (`usesHome`, the levels of the very
         * sites it was computed from) is what has to agree for the generated C to compile,
         * and a mismatch is invisible in the source: the instance above took its parameter
         * from one answer and its body from the other. */
        if (dbgOn("EXTC_DBG_HOME"))
            for (size_t i = 0; i < all.len; i++) {
                FuncDef *f = *(FuncDef **)vecAt(&all, i);
                if (!f->body && !f->isExtern) continue;
                FuncDef *ft = planTemplate(f);
                const char *ftName = !ft ? "-" : (planInstName(ft) ? planInstName(ft) : ft->name);
                fprintf(stderr, "[home] %-24s uses=%d needs=%d tmpl=%-12s sites=%zu",
                        planInstName(f) ? planInstName(f) : f->name, (int)planUsesHome(f), (int)anNeedsHome(f),
                        ftName,
                        anArenaSites(f).len);
                Vec as_ = anArenaSites(f);
                for (size_t j = 0; j < as_.len; j++)
                    fprintf(stderr, " L%d", planArenaLevel(*(Expr **)vecAt(&as_, j)));
                fprintf(stderr, "\n");
            }

        /* Recompute the depths that were deferred until instantiation: they froze the value
         * from before the solver ran, and placement may have moved a site from the home arena
         * back down to a block level.
         *
         * Measured: the `return v` of `vector<T>::withCap` froze `depth=1` in the template
         * round, while the `new T[cap]` inside it had correctly been placed in the home arena
         * (depth 0), so the instantiation re-check reported "depth 1, but this can only hold
         * up to 0" although the truth is 0.
         *
         * Recompute only shapes where `depthComesFromAlloc` holds, and only lower the value:
         * recomputing bindings would accept something like `generic_return_local`, which has
         * to be rejected. This was hit for real. */
        for (size_t i = 0; i < checker->refChecks.len; i++) {
            RefCheck *rc = *(RefCheck **)vecAt(&checker->refChecks, i);
            if (!rc || !rc->val) continue;
            if (!depthComesFromAlloc2(checker, rc->val, 0)) continue;
            /* Recompute unconditionally, not only downwards: the value frozen before the
             * solver ran can be too low as well. In the template round the `refDepth` of
             * `new T[cap]` is still the not-yet-decided 0, and after solving it may be 1.
             * Only shapes where `depthComesFromAlloc` holds are touched, so bindings (derived
             * from a parameter or from a call result) are never relaxed. */
            rc->depth = solvedDepth(rc->val);
        }
        if (dbgOn("EXTC_DUMP_OW"))
            fprintf(stderr, "[arena] single source of truth: %d site(s) (`new` and call sites) placed in a home arena\n", fixed);
    }

    /* ---- Which storage an `@overwrite` cell gets, and how many sites it has ----
     * Must run after every function body has been checked: whether a function can reach
     * itself is decided from the call graph. */
    {
        Vec all; allFunctions(arena, m, &all);
        for (size_t i = 0; i < all.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&all, i);
            planSetOwSites(f, countOwSites(f->body));
            /* Set `owLocal` even when there are no sites: otherwise the signature of a
             * function with no parameters and no home arena loses its `void` (a golden test
             * caught this immediately). */
            /* An `@overwrite` cell always lives in the current frame -- **for the functions this
             * pass sees**. It is not always true at code generation time: a generic instance is
             * created later, during codegen, and keeps the `false` it was born with. That is the
             * case the comment above is about (a no-parameter instance whose signature then carries
             * parameters instead of `void`), which is why the flag is still read in four places in
             * `codegen.c` -- and why the recursion test is not called here at all: the decision
             * it was meant to feed is a constant for this pass's functions. */
            planSetOwLocal(f, true);
        }
        if (dbgOn("EXTC_DUMP_OW"))
            for (size_t i = 0; i < all.len; i++) {
                FuncDef *f = *(FuncDef **)vecAt(&all, i);
                if (planOwSites(f)) fprintf(stderr, "[ow] %-18s sites=%d local=%d\n",
                                            f->name, planOwSites(f), (int)planOwLocal(f));
            }
    }

    /* ---- Compile-time optimization: does this function put anything into its own block
     * arena (`mayUseArena`)? Must be computed after the closure above has run. The test is
     * "the body has a `new`, or it calls a function that needs a home arena".
     *
     * When the answer is no, codegen drops the arena array and the release calls, which is
     * about 20% fewer lines of generated C (see the benchmark). `main` is always true: it is
     * the root home arena, and `__extc_home = &__extc_a[1]` needs that array. */
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (f->isExtern || !f->body) { planSetMayUseArena(f, false); continue; } /* no body, no arena */
        planSetMayUseArena(f, stmtHasNew(f->body) || callsNeedsHome(f->body));
    }
    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        for (size_t j = 0; j < sd->methods.len; j++) {
            FuncDef *f = *(FuncDef **)vecAt(&sd->methods, j);
            planSetMayUseArena(f, stmtHasNew(f->body) || callsNeedsHome(f->body));
        }
    }

    /* ---- Which functions can create a pool (`makesPool`)? ----
     *
     * Same shape as the `needsHome` closure above, and it has to be a closure for the same
     * reason: `vector<i32>::withCap` contains `extc_pool_new` and `withCap` calls `new`,
     * which calls `withCap`, so no single pass settles the answer. The rule
     *
     *     makesPool(f)  <=  f's body calls `extc_pool_new`
     *                    or f's body calls some g with makesPool(g)
     *
     * is monotone (a flag only ever goes from false to true) and the lattice is finite, so
     * iterating until a round changes nothing yields the *least* fixed point - which is the
     * answer wanted, not merely a consistent one: a larger fixed point would mark functions
     * that cannot create a pool and give back the hooks this pass exists to remove.
     *
     * Recursion and mutual recursion need no special case here, unlike the lazy
     * `funcAllocates` walk: a cycle simply stays false until one of its members is reached
     * from a body that really does call `extc_pool_new`, and if none of them ever is, then
     * none of them can create a pool at all.
     *
     * Three rounds: the plain functions, the methods of the non-generic structs, and -- because a
     * generic method is checked once per instance, with the protocol resolved for that instance --
     * the instances themselves. The rule and the iteration are `closeReach`; only the list of
     * functions a round visits is spelled here. */
    closeReach(&closeCtx, REACH_POOL, roundMakesPool);
    coroCheckDeferred(checker, m);
        /* Also record on the struct "one of its methods creates a pool" (see `StructDef.makesPoolAny`). */
    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        for (size_t j = 0; j < sd->methods.len; j++) {
            FuncDef *f = *(FuncDef **)vecAt(&sd->methods, j);
            if (f && planMakesPool(f)) { anSetMakesPoolAny(sd, true); break; }
        }
    }
        /* ---- zone level at call sites: also decided only after the `makesPool` closure ----
     *
     * Same root cause as the second level solve above. `zoneLevel` decides which layer the callee's
     * pool allocations live to, and **only a pool-creating callee receives that argument**;
     * `makesPool` is a closure ⇒ before the closure it reads false everywhere, so the call site stays
     * at a temporary level and a chain two hops long passes its own place down:
     *
     *     main → wrap → put → newString
     *
     * `wrap` passes **its own** zone to `put`, so `newString`'s buffer is born in `wrap`'s place, is
     * freed as soon as `wrap` returns, and the next allocation reuses it ⇒ ASan
     * `heap-use-after-free` (`tests/arena-soundness/H2_home_zone_two_hops.extc`).
     *
     * The criterion is the same question and the same quantity as for the arena channel: `nd` = that
     * place must outlive every `mut ref` argument (receiver included) the callee can store into;
     * parameters and globals count as "outside this frame" (0), an escaping local counts as (-1).
     * `ZONE_HOME` = "pass the zone I received all the way down".
     * Only raise, never lower: from `ZONE_HOME` (longest-lived) upward, `zoneLevel` is the block
     * number of the layer. */
    for (size_t i = 0; i < checker->eSites.len; i++) {
        EArenaSite *rec = *(EArenaSite **)vecAt(&checker->eSites, i);
        if (!rec || !rec->call || !planCallee(rec->call)) continue;
        if (!planMakesPool(planCallee(rec->call)) || planZoneLevel(rec->call) == 0) continue;
                /* How shallow the destination is: one shared implementation with the arena channel;
         * `overflow` is handled inside it as "lives longest" -- the only difference between the two
         * channels, so it lives in the shared function instead of in two copies. */
        int nd = callSiteMinDestDepth(checker, rec);
        int zwant = (nd <= 0) ? ZONE_HOME : nd;
        if (dbgOn("EXTC_DBG_ZONE"))
            fprintf(stderr, "[zfix] call=%s nd=%d lvl=%d -> %d\n",
                    planCallee(rec->call)->name ? planCallee(rec->call)->name : "-",
                    nd, planZoneLevel(rec->call), zwant);
        if (zwant < planZoneLevel(rec->call)) planSetZoneLevel(rec->call, zwant);
    }

        /* ---- the level solve runs a second time ----
     *
     * The first pass ran **before** the `makesPool` closure (see the solve above); at that point
     * `calleeMakesPool` still reads false for every call site, so **no pool-site promotion ever
     * landed**. Replaying the fact table after the closure makes the gate read the real flag;
     * `promoteInto` only lowers levels and the replay is monotone, so the extra pass adds nothing new
     * -- it just lands the promotions that should have landed. */
    checker->lvlSolving = true;
    resultsCountMutations(true);
    for (int round = 0; round < 32; round++) {
        long long writesBefore = resultsMutationCount();
        for (size_t i = 0; i < checker->lvlFacts.len; i++) {
            LvlFact *f = *(LvlFact **)vecAt(&checker->lvlFacts, i);
            if (!f || !f->val) continue;
            promoteInto(checker, f->val, f->at);
        }
        if (resultsMutationCount() == writesBefore) break;
    }
    resultsCountMutations(false);
    checker->lvlSolving = false;

    if (getenv("EXTC_DUMP_POOL")) {
        for (size_t i = 0; i < m->funcs.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
            fprintf(stderr, "[pool] %-28s makesPool=%d mod=%s\n",
                    f->name ? f->name : "-", (int)planMakesPool(f),
                    f->modName && *f->modName ? f->modName : "-");
        }
        for (size_t i = 0; i < m->structs.len; i++) {
            StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
            for (size_t j = 0; j < sd->methods.len; j++) {
                FuncDef *f = *(FuncDef **)vecAt(&sd->methods, j);
                fprintf(stderr, "[pool] %s::%-22s makesPool=%d mod=%s\n", sd->name,
                        f->name ? f->name : "-", (int)planMakesPool(f),
                        f->modName && *f->modName ? f->modName : "-");
            }
        }
    }


    if (getenv("EXTC_SELFCHECK")) {
        int bad = 0;
        for (size_t i = 0; i < checker->allSyms.len; i++) {
            Sym *sy = *(Sym **)vecAt(&checker->allSyms, i);
            if (!sy) continue;
            /* Inequality, not equality: a reference may point at something that
             * outlives the site (`var cur: ?ref node = head`, where `head` lives
             * further out). Only claiming to be *shallower* than the site is wrong,
             * because that would mean pointing at storage that dies first.
             * The equality version was wrong and the escape-promotion example caught
             * it immediately, so the predicate itself needs checking too. */
            if (sy->origin && (sy->origin->kind == EX_NEW || sy->origin->kind == EX_GENCALL)) {
                int siteD = arenaDepthOf(planArenaLevel(sy->origin));
                if (anRefDepth(sy) < siteD) {
                    fprintf(stderr, "[selfcheck] binding `%s` has refDepth=%d, shallower than"
                            " its site (level %d => %d)\n", sy->name, anRefDepth(sy),
                            planArenaLevel(sy->origin), siteD);
                    bad++;
                }
            }
        }
        Vec allF; allFunctions(arena, m, &allF);
        for (size_t i = 0; i < allF.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&allF, i);
            Vec as_ = anArenaSites(f);
            for (size_t j = 0; j < as_.len; j++) {
                Expr *site = *(Expr **)vecAt(&as_, j);
                if (site->kind != EX_NEW && site->kind != EX_GENCALL) continue;
                int want = arenaDepthOf(planArenaLevel(site));
                if (anRefDepth(site) != want) {
                    fprintf(stderr, "[selfcheck] site at line %d of %s: refDepth=%d but"
                            " arenaLevel=%d (should be %d)\n", site->line,
                            f->name ? f->name : "?", anRefDepth(site), planArenaLevel(site), want);
                    bad++;
                }
                if (anMinAt(site) == 0 && planArenaLevel(site) != ARENA_HOME) {
                    fprintf(stderr, "[selfcheck] site at line %d of %s: minAt=0 (must outlive"
                            " this frame) but it was not placed in the home arena\n",
                            site->line, f->name ? f->name : "?");
                    bad++;
                }
            }
        }
        if (bad)
            fprintf(stderr, "[selfcheck] %d consistency breaches (refDepth and arenaLevel"
                    " must describe the same fact)\n", bad);
        else if (getenv("EXTC_SELFCHECK_VERBOSE"))
            fprintf(stderr, "[selfcheck] all invariants hold\n");
        if (bad) ctx->hasError = true;      /* so scripts see the failure */
    }

    /* The full report, on request.
     *
     * Every level is final by now, so this is the one place that can print what the
     * checker knows about memory. The flag is read from the environment so that the driver
     * stays unaware of the report, the same arrangement `--dump-effects` uses. */
    if (getenv("EXTC_EXPLAIN_MEMORY") && getenv("EXTC_EXPLAIN_ROOT")
        && strcmp(getenv("EXTC_EXPLAIN_ROOT"), "1") == 0) {
        Vec allF; allFunctions(arena, m, &allF);
        reportMemory(checker, &allF);
    }
}
