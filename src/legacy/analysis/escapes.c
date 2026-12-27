#include "legacy_analysis.h"
#include "check_placement.h"
#include "plan.h"
#include "dbg.h"
#include <stdlib.h>

/**
 * @brief Add a name to the escape set.
 *
 * @param c  Checker.
 * @param n  Name to add; may be NULL.
 * @return   True when it was not in the set, which drives the fixed-point iteration.
 */
static bool addEscapee(Checker *c, const char *n) {
    if (!n || isEscapeeName(c, n)) return false;
    *(const char **)vecPush(&c->escapees) = n;
    if (!c->escCap || (c->escLen + 1) * 10 >= c->escCap * 7)
        escRehash(c, c->escCap ? c->escCap * 2 : 128);
    else {
        escPlace(c->escSlots, c->escCap, n);
        c->escLen = c->escapees.len;
    }
    return true;
}

/* Add every name appearing in the expression to E; true when a new name was added,
 * which is what the fixpoint loop uses. */
static bool markNamesInExpr(Checker *c, FuncDef *f, Expr *e);
/**
 * @brief Add the names appearing in a statement to the escape set.
 *
 * @param c  Checker.
 * @param f  Function whose escape set is being computed.
 * @param s  Statement; may be NULL.
 * @return   True when at least one new name was added.
 */
static bool markNamesInStmt(Checker *c, FuncDef *f, Stmt *s) {
    if (!s) return false;
    bool grew = false;
    switch (s->kind) {
    case ST_DROP:
        /* Naming the place in `drop x` does not make it escape. */
        return false;
    case ST_TRAP:
        /* The message is read in this frame; nothing in it leaves. */
        return markNamesInExpr(c, f, s->u.trap_.explanation);
    case ST_YIELD:
        /* The value handed to the resumer leaves this frame just like a `return` does. */
        return markNamesInExpr(c, f, s->u.yield_.value);
    case ST_RETURN:
        return markNamesInExpr(c, f, s->u.ret.value);          /* everything handed back escapes */
    case ST_VAR:
        /* Propagate only when the declared name itself escapes. Propagating
         * unconditionally made E hold every name that ever appears, so everything
         * escaped, which wasted memory and changed every golden output; fixed. */
        if (isEscapeeName(c, s->u.var.name)) grew |= markNamesInExpr(c, f, s->u.var.init);
        return grew;
    case ST_ASSIGN: {
        /* Propagate only when the target is in E or is a container a parameter points
         * at. Propagating on every assignment made E too large. */
        const char *rn = placeRootName(s->u.assign.target);
        if (rn && (isEscapeeName(c, rn) || paramIndexByName(f, rn) >= 0))
            grew |= markNamesInExpr(c, f, s->u.assign.value);
        return grew;
    }
    case ST_DOMAIN:
        /* The receiver (`d.run`) is a domain object, not a name that escapes; the block's
         * body is ordinary code and gets exactly the treatment a block gets. */
        grew |= markNamesInStmt(c, f, s->u.domain_.body);
        return grew;
    case ST_NURSERY:
        /* A nursery has no receiver of its own; the body is ordinary code and gets exactly the
         * treatment a block gets. */
        grew |= markNamesInStmt(c, f, s->u.nursery_.body);
        return grew;
    case ST_IF:
        /* Names in the condition do not count as escaping. Adding them unconditionally
         * made E too large, so the home arena changed all over the place and
         * out-parameters were falsely rejected. */
        grew |= markNamesInStmt(c, f, s->u.ifs.thenBody);
        grew |= markNamesInStmt(c, f, s->u.ifs.elseBody);
        return grew;
    case ST_WHILE:
        /* As above: the loop condition does not count as escaping. */
        grew |= markNamesInStmt(c, f, s->u.whiles.body);
        return grew;
    case ST_EXPR:
        /* A local published through a call. An unconditional false here costs real
         * use-after-free bugs of this shape: a local published
         * through a call never enters E, so `callHomeDepth` takes the receiver for depth
         * 1, the caller's frame, and the arena argument becomes the current frame's arena,
         * the callee's own frame, instead of the home arena. Whatever the callee stored
         * into that container is then released when this call returns.
         *
         * Marking every call is not an option either: a plain read such as `println(x)`
         * was marked too, which produced six false rejections (including `borrowing`,
         * `container-of-view`, `ref-field-write`, `borrowed-stash-sameframe`, and
         * `G_stale_origin`). So only the arguments of callees that can really publish
         * them are marked.
         *
         * The criterion is the existing effect summary: any bit that says it stores
         * somewhere (`addrMask`, `contMask`, `otherMask`, or their home variants) means
         * this callee's arguments may be published, so they are marked. A clean summary
         * (as for `println`) leaves them unmarked, which keeps the precision.
         *
         * The summary is an upper bound on whether a store happens at all, so answering
         * that it may store is the safe direction. */
        /* `out.put(x)?` is an **`EX_TRY` around the call**: the statement's top-level kind is
         * therefore neither `EX_CALL` nor `EX_METHOD`, so it fell into the `default` below and the
         * call's arguments never entered E. `callHomeDepth` then took the receiver for depth 1,
         * the arena argument became this frame's arena instead of the home arena, and whatever the
         * callee stored was released when the call returned -- , heap-use-after-free,
         * with a one-character difference from the accepted twin (`out.put(x)` without the `?`).
         * The `?` decides what happens *after* the call, not what the call can publish, so unwrap
         * it and ask the same question. */
        {
        Expr *se = s->u.expr.expr;
        while (se && se->kind == EX_TRY) se = se->u.try_.operand;
        if (!se) return false;
        switch (se->kind) {
        case EX_CALL: case EX_METHOD: case EX_ASSOC: {
            FuncDef *cf = planCallee(se);
            if (!cf) return false;
            uint64_t pub = anAddrMask(cf) | anContMask(cf) | anOtherMask(cf)
                         | anHomeAddrMask(cf) | anHomeContMask(cf);
            if (anAddrFromLocal(cf)) pub |= 1u;
            /* An incomplete summary must never be read as proof that nothing is
             * stored: when the body contains a call that cannot be resolved,
             * `effComplete` stays false forever. So a callee with any `mut ref`
             * parameter, which is an entry point for a store, is treated as one that may
             * store. The direction is safe: marking more only costs memory. */
            if (!anEffComplete(cf)) {
                for (size_t pi = 0; pi < cf->params.len; pi++) {
                    Param *pp = *(Param **)vecAt(&cf->params, pi);
                    if (pp->type && pp->type->kind == TY_REF && pp->type->mut) { pub |= 1u; break; }
                }
            }
            if (pub == 0) return false;        /* the callee stores nothing (e.g. `println`) */
            return markNamesInExpr(c, f, se);
        }
        default:
            return false;                      /* other expression statements do not escape */
        case EX_MATCH:
            /* The arms can call: a value match in statement position is a call site like any
             * other, and the safe direction is to treat it as one that may store. */
            return markNamesInExpr(c, f, se);
        }
        }
    case ST_BLOCK:
        for (size_t k = 0; k < s->u.block.stmts.len; k++)
            grew |= markNamesInStmt(c, f, *(Stmt **)vecAt(&s->u.block.stmts, k));
        return grew;
    case ST_MATCH:
        /* As above: the match subject does not count as escaping. */
        for (size_t k = 0; k < s->u.match.arms.len; k++)
            grew |= markNamesInStmt(c, f, (*(MatchArm **)vecAt(&s->u.match.arms, k))->body);
        return grew;
    default: return false;
    }
}
/**
 * @brief Add the names appearing in an expression to the escape set.
 *
 * @param c  Checker.
 * @param e  Expression; may be NULL.
 * @return   True when at least one new name was added.
 */
static bool markNamesInExpr(Checker *c, FuncDef *f, Expr *e) {
    if (!e) return false;
    bool grew = false;
    switch (e->kind) {
/* `dyn Trait(x)`: the payload is a child expression (ast.h: `dynv.payload`), so every
     * walker has to look inside it -- the walkers end in `default:`, which is why `-Wswitch`
     * never pointed at the omission. */
    case EX_GENCALL:
        for (size_t i = 0; i < e->u.gencall.args.len; i++)
            grew |= markNamesInExpr(c, f, *(Expr **)vecAt(&e->u.gencall.args, i));
        return grew;
    case EX_DYN: return markNamesInExpr(c, f, e->u.dynv.payload);
    case EX_IDENT: return addEscapee(c, e->u.ident.name);
    case EX_BIN:   grew |= markNamesInExpr(c, f, e->u.bin.left);
                   grew |= markNamesInExpr(c, f, e->u.bin.right); return grew;
    case EX_UN:    return markNamesInExpr(c, f, e->u.un.operand);
    case EX_REF:   return markNamesInExpr(c, f, e->u.ref.operand);
    case EX_EXT: return markNamesInExpr(c, f, e->u.ext_.call);   /* `ext f(x)`: spawned call (cloned from EX_REF) */
    case EX_DEREF: return markNamesInExpr(c, f, e->u.deref.operand);
    case EX_SPLICE: return markNamesInExpr(c, f, e->u.splice.value);
    case EX_SIGN:  return markNamesInExpr(c, f, e->u.sign.operand);
    case EX_CONV:  return markNamesInExpr(c, f, e->u.conv.operand);
    case EX_TRY:   return markNamesInExpr(c, f, e->u.try_.operand);
    case EX_SLICE: grew |= markNamesInExpr(c, f, e->u.slice.obj);
                   grew |= markNamesInExpr(c, f, e->u.slice.lo);
                   grew |= markNamesInExpr(c, f, e->u.slice.hi); return grew;
    case EX_FIELD: return markNamesInExpr(c, f, e->u.field.obj);
    case EX_INDEX: grew |= markNamesInExpr(c, f, e->u.index.obj);
                   grew |= markNamesInExpr(c, f, e->u.index.index); return grew;
    case EX_COALESCE:
        grew |= markNamesInExpr(c, f, e->u.coalesce.main);
        grew |= markNamesInExpr(c, f, e->u.coalesce.fallback); return grew;
    case EX_BLOCK:
        grew |= markNamesInStmt(c, f, e->u.block_.body);
        grew |= markNamesInExpr(c, f, e->u.block_.tail);
        return grew;
    case EX_IF:
        grew |= markNamesInExpr(c, f, e->u.if_.cond);
        grew |= markNamesInExpr(c, f, e->u.if_.thenValue);
        grew |= markNamesInExpr(c, f, e->u.if_.elseValue);
        return grew;
    case EX_MATCH: {
        grew |= markNamesInExpr(c, f, e->u.match_.scrutinee);
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av) grew |= markNamesInExpr(c, f, av);
        }
        return grew;
    }
    case EX_NEW:   return markNamesInExpr(c, f, e->u.new_.count);
    case EX_CALL:
        for (size_t k = 0; k < e->u.call.args.len; k++)
            grew |= markNamesInExpr(c, f, *(Expr **)vecAt(&e->u.call.args, k));
        return grew;
    case EX_METHOD:
        grew |= markNamesInExpr(c, f, e->u.method.recv);
        for (size_t k = 0; k < e->u.method.args.len; k++)
            grew |= markNamesInExpr(c, f, *(Expr **)vecAt(&e->u.method.args, k));
        return grew;
    case EX_ASSOC:
        for (size_t k = 0; k < e->u.assoc.args.len; k++)
            grew |= markNamesInExpr(c, f, *(Expr **)vecAt(&e->u.assoc.args, k));
        return grew;
    case EX_ENUMVAL:
        for (size_t k = 0; k < e->u.enumval.args.len; k++)
            grew |= markNamesInExpr(c, f, *(Expr **)vecAt(&e->u.enumval.args, k));
        return grew;
    case EX_STRUCTLIT:
        for (size_t k = 0; k < e->u.lit.inits.len; k++)
            grew |= markNamesInExpr(c, f, (*(FieldInit **)vecAt(&e->u.lit.inits, k))->value);
        return grew;
    /* A lambda's value is its environment: the field values are the reads that happen here;
     * the body belongs to the generated `call` method and is analysed there. */
    case EX_LAMBDA:
        for (size_t k = 0; k < e->u.lambda.inits.len; k++)
            grew |= markNamesInExpr(c, f, (*(FieldInit **)vecAt(&e->u.lambda.inits, k))->value);
        return grew;
    case EX_ARRAYLIT:
        for (size_t k = 0; k < e->u.arraylit.elems.len; k++)
            grew |= markNamesInExpr(c, f, *(Expr **)vecAt(&e->u.arraylit.elems, k));
        return grew;
    default: return false;
    }
}

/* Fixpoint closure: whatever is moved out takes its contents with it. */

/**
 * @brief Compute a function body's escape set by fixed point.
 *
 * @param c          Checker; the set lives in `c->escapees`.
 * @param f          Function to analyze.
 * @param unionMode  Keep the names already collected (union) when true; clear first when false.
 */
void legacyCollectEscapes(Checker *c, FuncDef *f, bool unionMode) {
    if (!c->escapees.arena) vecInit(&c->escapees, c->arena, sizeof(const char *));
    if (!unionMode) {                        /* union mode: keep the names already collected */
        c->escapees.len = 0;
        if (c->escSlots) memset(c->escSlots, 0, c->escCap * sizeof *c->escSlots);
        c->escLen = 0;
    }
    if (unionMode) {
        /* Union mode: iterate until the set stops growing. `isEscapeeName` reports a name
         * that is already in E as present, so the loop has to run round after round until
         * nothing changes. */
        for (int round = 0; round < 64; round++)
            if (!markNamesInStmt(c, f, f->body)) break;
    } else {
        for (int round = 0; round < 32; round++)
            if (!markNamesInStmt(c, f, f->body)) break;   /* stop when the set stops growing */
    }
    if (dbgOn("EXTC_DUMP_EFFECTS")) {
        fprintf(stderr, "[escapes] %-22s { ", FN(f));
        for (size_t i = 0; i < c->escapees.len; i++)
            fprintf(stderr, "%s ", *(const char **)vecAt(&c->escapees, i));
        fprintf(stderr, "}\n");
    }
}

/**
 * @brief Compute which bindings escape the function body (non-silent mode).
 *
 * @param c  Checker.
 * @param f  Function definition.
 */
