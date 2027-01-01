/**
 * @file check_escape.c
 * @brief Source-level borrow checks, mutability and reference-depth facts.
 *
 * Depth zero means storage outside this frame. Each nested block adds one.
 * MIR determines concrete storage and validates ownership transfers after
 * the type checker has resolved the declarations and expressions.
 */

#include "dbg.h"
#include "check_internal.h"
#include "plan.h"          /* Plan and analysis products of the checking passes, read here through their accessors. */
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* Bound alias-chain traversal even when two bindings refer to each other. */
#define EXTC_ALIAS_MAX_HOPS 512

/**
 * @brief Larger of two integers.
 */
static int maxInt(int a, int b) { return a > b ? a : b; }

/* The EXTC_DBG_RHO diagnostic compares the cached depth with an independent
 * walk of lexical block depths and binding origins. */
static int targetDepthPure(Checker *c, Expr *e, int hops, Expr **seen);

/**
 * @brief Tell whether an expression's storage provably lives outside every frame.
 *
 * Two sources, both authored rather than guessed: a chain rooted at a **global** (static
 * storage outlives every frame), and a call whose declaration carries `effects Ret=0` -- "the
 * reference/view I return does not point into the caller's frames", recorded as
 * `Sym.outOfFrame` so that a view may then answer with its pointee's depth. Everything else
 * answers no, which keeps the rule conservative: `new`, an arena allocation, a stack array, or
 * a callee without that declaration may all die with the frame. String literals live in static
 * storage and last as long as a global => depth 0.
 *
 * @param c  Checker.
 * @param e  Binding initializer or right-hand side.
 * @return   `true` when the storage certainly outlives this frame, `false` otherwise.
 */
bool exprOutOfFrame(Checker *c, Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    /* **String literals live in static storage**: they last as long as a global (C gives them
     * static storage duration) => depth 0. This must not fall into the default branch and answer
     * false: that would misjudge `let k: slice<u8> = "…"` across a `yield` as "pointing at
     * somebody else's stack". */
    case EX_STR:   return true;
    case EX_SIGN:  return exprOutOfFrame(c, e->u.sign.operand);      /* `p!` only drops nullability */
    case EX_TRY:   return exprOutOfFrame(c, e->u.try_.operand);
    case EX_CONV:  return exprOutOfFrame(c, e->u.conv.operand);
    case EX_COALESCE:
        return exprOutOfFrame(c, e->u.coalesce.main) &&
               exprOutOfFrame(c, e->u.coalesce.fallback);
    case EX_MATCH: {
        /* One arm runs, so every arm has to be out of frame for the answer to be yes. */
        if (!exprOutOfFrame(c, e->u.match_.scrutinee)) return false;
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av && !exprOutOfFrame(c, av)) return false;
        }
        return true;
    }
    case EX_IDENT: {
        Sym *sy = lookup(c, e->u.ident.name);
        if (!sy) return false;
        if (ckStaticStorage(sy)) return true;          /* static storage: depth 0, for real */
        return sy->outOfFrame;                        /* propagated from its own initializer */
    }
    case EX_SLICE:  return exprOutOfFrame(c, e->u.slice.obj);   /* `mem[..]`: the view's storage */
    case EX_FIELD: return exprOutOfFrame(c, e->u.field.obj);
    case EX_INDEX: return exprOutOfFrame(c, e->u.index.obj);
    case EX_DEREF: {
        /* `*p` lives where `p` points; a pointer that is out of frame says so itself. */
        Expr *p = e->u.deref.operand;
        return p && p->type && tsub(c, p->type)->kind == TY_REF &&
               exprOutOfFrame(c, p);
    }
    case EX_CALL: case EX_METHOD: case EX_ASSOC: {
        /* A return value whose declaration is signed (`effects Ret=0`): it does not point into
         * the caller's frames. A slot on a table field carries the same clause. */
        if (e->kind == EX_CALL && e->u.call.callee && e->u.call.callee->kind == EX_FIELD) {
            FieldDef *fd = planField(e->u.call.callee);
            if (fd && fd->hasEffects && fd->effRetFresh) return true;
        }
        if (e->kind == EX_METHOD && e->u.method.recv && e->u.method.recv->kind == EX_FIELD) {
            FieldDef *fd = planField(e->u.method.recv);
            if (fd && fd->hasEffects && fd->effRetFresh) return true;
        }
        /* The substrate view constructor is `&p[0..n]` by construction, so the view it makes
         * inherits the lifetime of `p`: a view over a reservation -- or over any other storage
         * that outlives every frame -- outlives every frame as well. This is a fact of the
         * compiler-level primitive (`extc_viewOf`), not a guess about a library function: the
         * SSO `string` builds its big buffer this way, and without the propagation the binding
         * below answers "in frame", the store into `self.big` has no attributable source, and
         * every `push`/`append` caller inherits the strictest call-site rule. */
        if (exprIsCallKind(e)) {
            const char *nm = NULL;
            Vec *as = NULL;
            switch (e->kind) {   /* the argument vector lives in a different member per call shape */
                case EX_CALL:
                    nm = (e->u.call.callee && e->u.call.callee->kind == EX_IDENT)
                             ? e->u.call.callee->u.ident.name : NULL;
                    as = &e->u.call.args;
                    break;
                case EX_METHOD: nm = e->u.method.name; as = &e->u.method.args; break;
                case EX_ASSOC:  nm = e->u.assoc.name;  as = &e->u.assoc.args;  break;
                default: break;
            }
            const char *last = nm ? strrchr(nm, '$') : NULL;
            if (last ? strcmp(last + 1, "extc_viewOf") == 0 : (nm && strcmp(nm, "extc_viewOf") == 0)) {
                if (as && as->len >= 1 && exprOutOfFrame(c, *(Expr **)vecAt(as, 0))) return true;
            }
        }
        return planCallee(e) && planCallee(e)->extRetFresh;
    }
    default: return false;
    }
}

/* `slotDepth` asks "how deep is the storage", `targetDepth` asks "where does the reference
 * point": two different questions with different answers. */

/**
 * @brief Depth of the storage a place expression denotes.
 *
 * A local gets its block depth; a parameter or a global gets 0 (outside this frame); a
 * reference-typed binding gets the depth of the object it points at rather than the depth of its
 * own slot; `*p` does not create storage, so the lifetime in question is the reference's own. A
 * shape whose root cannot be named falls back to `targetDepth`, so the fallback lands on the
 * longer-lived side instead of recording depth 0.
 *
 * @param c  Checker, providing the scope stack and the type table.
 * @param e  Place expression.
 * @return   Lexical depth of the storage; 0 when `e` is NULL.
 */
int slotDepth(Checker *c, Expr *e) {
    if (!e) return 0;
    /* Dereference does not create storage; it only names storage through a pointer,
     * so the lifetime in question is that of the reference. */
    if (e->kind == EX_DEREF) return targetDepth(c, e->u.deref.operand);
    /* A reference-typed binding denotes the storage it points at, not its own slot
     * (`var cur: ?ref node = head`: the slot is in this frame, the node is outside). */
    if (e->kind == EX_IDENT) {
        Sym *sy = lookup(c, e->u.ident.name);
        if (sy && sy->type) {
            Type *st = tsub(c, sy->type);
            if (st && st->kind == TY_REF) return anRefDepth(sy);
            /* A **view** whose storage is out of this frame denotes that storage, not the slot
             * it sits in: `var v = pl.view(off, n)!` is a two-word handle whose bytes point into
             * the plate, so `v.data` must not be read as "a pointer into this frame".
             * `outOfFrame` is set at binding time by a global or by a call with `effects
             * Ret=0`; a view on storage in this frame, a `new` block, or an arena allocation
             * keeps the slot depth, which is what the conservative rule wants. */
            if (st && ttIsViewType(st) && sy->outOfFrame) return anRefDepth(sy);
        }
        return sy ? sy->depth : 0;
    }
    /* A field or element lives inside the object that contains it. */
    if (e->kind == EX_FIELD) return slotDepth(c, e->u.field.obj);
    if (e->kind == EX_INDEX) return slotDepth(c, e->u.index.obj);
    Sym *root = placeRoot(c, e);
    /* A shape `placeRoot` cannot name is not "storage that lives forever" -- reading it as 0
     * points the conservative direction exactly backwards: that storage dies with this frame,
     * while 0 means "outlives this frame", so `G = [v, v][0]` would be accepted. What the
     * unnamed shape has to be asked is what the other checks ask of a value: how deep is the
     * thing it **points at** (`targetDepth`).
     *
     * This does not loop back here: `targetDepth` consults `slotDepth` only for shapes that are
     * themselves place expressions, and this branch is precisely the one where `placeRoot`
     * already answered NULL (INV-U: the fallback records the longer-lived requirement, never the
     * shorter one). */
    return root ? root->depth : targetDepth(c, e);
}

/**
 * @brief Tell whether a store target is reached through a **named reference** (`(*cur).f` /
 *        `*cur`), and return that binding if so.
 *
 * This is kept apart from `destDerefDepth`: the shape test (whether the decision has to be
 * deferred) and the depth value (`symMinPointee`, which may not be recorded yet) are two
 * different things -- the lexical-order problem is exactly the moment where "the shape is
 * already known but the depth is not yet recorded".
 *
 * @param c  Checker.
 * @param e  Place expression of the store target.
 * @return   The binding when the path ends in `*` followed by a named reference; NULL otherwise.
 */
Sym *destDerefSym(Checker *c, Expr *e) {
    for (; e; ) {
        if (e->kind == EX_FIELD) { e = e->u.field.obj; continue; }
        if (e->kind == EX_INDEX) { e = e->u.index.obj; continue; }
        if (e->kind == EX_SLICE) { e = e->u.slice.obj; continue; }
        if (e->kind == EX_DEREF) {
            Expr *o = e->u.deref.operand;
            if (!o || o->kind != EX_IDENT) return NULL;
            Sym *sy = lookup(c, o->u.ident.name);
            return (sy && sy->type && sy->type->kind == TY_REF) ? sy : NULL;
        }
        return NULL;
    }
    return NULL;
}

/**
 * @brief The shallowest depth a reference binding's pointee may have: the one recorded on the
 *        binding, plus the alias chain followed when the declaration is a copy.
 *
 * In `var ocur: ?mut ref node = cur`, `ocur` and `cur` **share the pointee**, but `ocur`'s depth
 * snapshot is the lexical value at the moment of the copy (`cur` is still `null` in the first
 * iteration => 0), while `cur`'s `minPointee` is only complete once the walk has finished. So
 * the alias chain is walked and the min is taken: it can only move towards shallower depths,
 * which is the safe direction.
 *
 * @param c     Checker.
 * @param sy    Reference binding.
 * @param hops  Alias-chain hops so far; bounded by `EXTC_ALIAS_MAX_HOPS`.
 * @return      The shallowest depth; -1 when nothing was ever recorded. Running out of hops
 *              answers 0 ("must outlive this frame"), the shallowest possibility, because the
 *              minimum is the safe direction and stopping early would enlarge the answer.
 */
static int symMinPointee(Checker *c, Sym *sy, int hops) {
    if (!sy) return -1;
    if (hops > EXTC_ALIAS_MAX_HOPS) { EXTC_DBG_FALLBACK("symMinPointee: hop budget exhausted"); return 0; }
    int m = sy->minPointee;
    if (sy->initSrc && sy->initSrc->kind == EX_IDENT) {
        Sym *src = lookup(c, sy->initSrc->u.ident.name);
        if (src && src != sy) {
            int m2 = symMinPointee(c, src, hops + 1);
            if (m2 >= 0 && (m < 0 || m2 < m)) m = m2;
        }
    }
    return m;
}

/**
 * @brief Shallowest depth the pointee of a write target may have when the target is reached
 *        through `*`; -1 when the shape does not match (the caller falls back to `slotDepth`).
 *
 * The destination of `(*cur).f = v` is not the slot `cur` but the object `cur` may point at.
 * `cur` may point at a parameter (0) or at a `new` in this frame (1), and the destination is
 * taken from the **longest-lived** possibility (min), because the stored value has to live as
 * long as the worst-case destination. The DFA answers with max, and using that as the
 * destination would let cases through: a value from this frame stored into the caller's object
 * dangles as soon as the callee returns.
 *
 * @param c  Checker.
 * @param e  Place expression of the store target.
 * @return   Shallowest depth; -1 when the path has no named reference step or nothing was
 *           recorded yet.
 */
static int destDerefDepth(Checker *c, Expr *e) {
    Sym *sy = destDerefSym(c, e);
    return sy ? symMinPointee(c, sy, 0) : -1;
}

/**
 * @brief Arena level of the storage a write target sits in.
 *
 * This is not the question `slotDepth` answers: here the question is how long the storage itself
 * lives, not how long the object a reference points at lives. `head = n` stores a pointer into
 * the slot `head`, the slot is in this frame, so what `n` points at must live at least as long
 * as the slot; asking `slotDepth(head)` instead would answer 0 for a `= null` binding and reject
 * the ordinary way of building a list.
 *
 * @param c  Checker.
 * @param e  Place expression of the store target.
 * @return   The level the storage sits in: a local binding is the depth of its block, a
 *           parameter copied into this frame is 1, a global is 0; a projection from a reference
 *           or a parameter falls back to `slotDepth`, which reports the caller's depth (0), so
 *           storing into a caller's object stays conservative.
 */
int storeLayer(Checker *c, Expr *e) {
    /* The write-through-a-reference path (`(*cur).f = v`) asks "how long may the pointee live"
     * and takes the shallowest possibility: `cur` may point at a parameter (0) or at a `new` in
     * this frame (1) => the destination is 0, and a value from this frame stored there dangles
     * -- the criterion's direction is **reject**, not promoting that value into the home. */
    int dd = destDerefDepth(c, e);
    if (dd >= 0) return dd;
    if (e && e->kind == EX_IDENT) {
        Sym *sy = lookup(c, e->u.ident.name);
        if (sy) {
            /* A parameter's slot is in this frame (the argument is a copy), so writing it
             * cannot touch the caller's binding => depth 1; a global is static storage and
             * outlives every frame => 0. */
            if (sy->depth == 0 && !ckStaticStorage(sy)) return 1;
            return sy->depth;
        }
    }
    return slotDepth(c, e);
}

/**
 * @brief Upper bound on the depth of the references a value carries, by syntax shape, ignoring
 *        the type.
 *
 * `targetDepth` returns early when `typeContainsRef` says the type does not carry a reference,
 * but a struct whose **field** type is a reference answers false there, so `inner { v: ref local }`
 * would be treated as pointer-free and answered 0, letting a live pointer escape. This function
 * looks at the expression shape only, so it can only **raise** the estimate; raising is the safe
 * direction: it may reject, it cannot accept.
 *
 * @param c  Checker.
 * @param e  Expression to inspect.
 * @return   Upper bound on the depth of the references the value may carry.
 */
int valDepthStructural(Checker *c, Expr *e) {
    if (!e) return 0;
    int d = 0;
    switch (e->kind) {
    case EX_IDENT: {
        Sym *sy = lookup(c, e->u.ident.name);
        if (sy && sy->type && tsub(c, sy->type)->kind == TY_REF) return anRefDepth(sy);
        /* Mind the axis difference: this asks "does the **structure** hold a reference"
         * (`valDepthStructural`), not "how long does it live". A non-reference binding holds no
         * reference in its structure => 0 is **semantics**, not a fallback. */
        return 0;
    }
    case EX_REF:    return slotDepth(c, e->u.ref.operand);
    case EX_EXT: return slotDepth(c, e->u.ext_.call);   /* `ext f(x)`: spawned call (cloned from EX_REF) */
    case EX_DEREF:  return valDepthStructural(c, e->u.deref.operand);
    case EX_SPLICE: return valDepthStructural(c, e->u.splice.value);
    case EX_SIGN:   return valDepthStructural(c, e->u.sign.operand);
    case EX_COALESCE:
        return maxInt(valDepthStructural(c, e->u.coalesce.main),
                      valDepthStructural(c, e->u.coalesce.fallback));
    case EX_BLOCK: return valDepthStructural(c, e->u.block_.tail);
    case EX_IF: return maxInt(valDepthStructural(c, e->u.if_.thenValue),
                              valDepthStructural(c, e->u.if_.elseValue));
    case EX_MATCH: {
        /* The scrutinee is read here and one arm supplies the value: the deepest of them. */
        int d2 = valDepthStructural(c, e->u.match_.scrutinee);
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av) d2 = maxInt(d2, valDepthStructural(c, av));
        }
        return d2;
    }
    case EX_STRUCTLIT:
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            d = maxInt(d, valDepthStructural(c, (*(FieldInit **)vecAt(&e->u.lit.inits, i))->value));
        return d;
    /* A lambda's value is its environment: the field values are the reads that happen here;
     * the body belongs to the generated `call` method and is analysed there. */
    case EX_LAMBDA:
        for (size_t i = 0; i < e->u.lambda.inits.len; i++)
            d = maxInt(d, valDepthStructural(c,
                                             (*(FieldInit **)vecAt(&e->u.lambda.inits, i))->value));
        return d;
    case EX_ARRAYLIT:
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            d = maxInt(d, valDepthStructural(c, *(Expr **)vecAt(&e->u.arraylit.elems, i)));
        return d;
    case EX_ENUMVAL:
        for (size_t i = 0; i < e->u.enumval.args.len; i++)
            d = maxInt(d, valDepthStructural(c, *(Expr **)vecAt(&e->u.enumval.args, i)));
        return d;
    /* `?` and a conversion pass the operand's references through, a slice is a view over the
     * object it indexes, and an operator can only carry what its operands carry. Falling into
     * `default: return 0` would **underestimate** the depth, and the depth decides how long the
     * storage has to live => unsafe. */
    case EX_SLICE: return slotDepth(c, e->u.slice.obj);
    case EX_TRY:   return valDepthStructural(c, e->u.try_.operand);
    case EX_CONV:  return valDepthStructural(c, e->u.conv.operand);
    case EX_BIN:   return maxInt(valDepthStructural(c, e->u.bin.left),
                                 valDepthStructural(c, e->u.bin.right));
    case EX_UN:    return valDepthStructural(c, e->u.un.operand);
    case EX_INDEX: case EX_FIELD: return slotDepth(c, e);
    case EX_CALL:
        for (size_t i = 0; i < e->u.call.args.len; i++)
            d = maxInt(d, valDepthStructural(c, *(Expr **)vecAt(&e->u.call.args, i)));
        return d;
    case EX_METHOD:
        d = valDepthStructural(c, e->u.method.recv);
        for (size_t i = 0; i < e->u.method.args.len; i++)
            d = maxInt(d, valDepthStructural(c, *(Expr **)vecAt(&e->u.method.args, i)));
        return d;
    case EX_ASSOC:
        for (size_t i = 0; i < e->u.assoc.args.len; i++)
            d = maxInt(d, valDepthStructural(c, *(Expr **)vecAt(&e->u.assoc.args, i)));
        return d;
    case EX_NEW: case EX_GENCALL:
        return planArenaLevel(e) == ARENA_HOME ? 0 : (planArenaLevel(e) > 0 ? planArenaLevel(e) : 0);
    /* The payload is **copied** into the pool, so any reference it carries is carried by this
     * value too -- take the payload's depth. The pool itself lives in the place the site names, so
     * the value cannot outlive that level either. */
    case EX_DYN: return valDepthStructural(c, e->u.dynv.payload);
    default:
        /* Answering "the structure holds no reference" for an unrecognised shape is the **unsafe**
         * side (it may well carry one) => this is a fallback, not semantics: being reached means
         * the classification missed a shape. A scalar such as `EX_INT` answers 0 by semantics. An
         * assertion would turn "a signal worth checking" into a crash, and listing every kind one
         * by one would blow the budget of a hand-written walk, so only a debug note is recorded. */
        EXTC_DBG_NOTEF("valDepthStructural: kind=%d answered 0", (int)e->kind);
        return 0;
    }
}

/**
 * @brief Tell whether a type provably cannot hold a live reference.
 *
 * Storing `v` has two cases: `v` is a reference => a pointer is copied and the pointee must live
 * at least as long as that storage; `v` is a plain value => bytes are copied, the source object's
 * lifetime is irrelevant, and only references **inside** the copy matter, which `targetDepth`
 * covers. When this answers true, the source object's depth is not a constraint of the store and
 * promoting it would only cause a false rejection.
 *
 * The user-written type node alone is not enough: an aggregate whose field type is a reference
 * answers false under the shallow check, so integral types have to be recursed into. The answer
 * only **removes** one requirement, so it can only turn a false rejection into an acceptance,
 * never the other way round.
 *
 * @param c  Checker (type table).
 * @param e  Value being stored.
 * @return   `true` when the type provably carries no reference.
 */
static bool typeCannotCarryRef(Checker *c, Expr *e) {
    if (!e) return true;
    if (mentionsParam(e->type)) return false;    /* `T` may carry a reference -> defer */
    return !typeContainsRef(c->tt, tsub(c, e->type));
}

/**
 * @brief Reference depth to record for one stored value.
 *
 * Takes the larger of the reference depth and the structural bound, so a value carrying a live
 * pointer is never underestimated. The structural bound is consulted only when the type may carry
 * a reference, so a pure value copy is not constrained by the source object's lifetime and storing
 * bytes into a container does not drag the allocation site into the caller's arena.
 *
 * Using the structural bound unconditionally would require the `new` site to live as long as the
 * caller's frame, so every iteration would allocate into the caller's home arena and nothing would
 * be reclaimed until the frame ended.
 *
 * @param c  Checker.
 * @param e  Value being stored.
 * @return   Upper bound on the reference depth the stored bytes may carry.
 */
int valDepthForStore(Checker *c, Expr *e) {
    int a = targetDepth(c, e);
    if (typeCannotCarryRef(c, e)) return a;
    int b = valDepthStructural(c, e);
    return a > b ? a : b;
}

/**
 * @brief **Path key** that addresses a field slot on read and write: the whole field chain from
 *        the root binding down to this projection.
 *
 * Using only the last field name (`next`) would make `bx.mid.next` and `bx.next` collide in one
 * slot, and the `next` of a two-level projection would find no slot at all (the declaration only
 * created `mid`). Use the full path so reads and writes address the same slot.
 * dangling on return. The whole path is the key, so that a read and a write address the same slot.
 *
 * An element index is written into the name when it is a compile-time constant (`[0]`), and as
 * `[*]` otherwise: different constant indices on the same root get their own slot, dynamic indices
 * share a conservative slot.
 *
 * @param c  Checker; the key string is built in its arena, which outlives the field table.
 * @param e  Projection expression (`EX_FIELD` / `EX_INDEX` chain).
 * @return   The path key; NULL when the root cannot be reached or a step (dereference, slice, ...)
 *           cannot be named.
 */
const char *fieldSlotKey(Checker *c, Expr *e) {
    if (!e) return NULL;
    if (e->kind == EX_IDENT) return "";
    /* For `(*a).next`, the root is `a` and the key is the field path
     * following the dereference. */
    if (e->kind == EX_DEREF) return "";
    if (e->kind == EX_FIELD) {
        const char *p = fieldSlotKey(c, e->u.field.obj);
        if (!p) return NULL;
        return arenaPrintf(c->arena, "%s%s%s", p, *p ? "." : "", e->u.field.name);
    }
    if (e->kind == EX_INDEX) {
        const char *p = fieldSlotKey(c, e->u.index.obj);
        if (!p) return NULL;
        long long k = 0;
        const char *idx = asIntLit(e->u.index.index, &k) ? arenaPrintf(c->arena, "%lld", k) : "*";
        return arenaPrintf(c->arena, "%s[%s]", p, idx);
    }
    return NULL;
}

/* ------------------------------------------------------- return-value borrow depth
 *
 * A call that hands back a view of storage which already exists is not an allocation site: the
 * view lives exactly as long as that storage. The function's borrow record names the parameter the
 * storage belongs to (a method receiver is parameter 0) and the field of
 * that parameter, or -1 for the parameter's own storage. The `return` statement writes the
 * record and the call site reads it.
 */

/**
 * @brief Tell whether a value of this type can name storage somebody else owns.
 *
 * @param c  Checker, providing the type table.
 * @param t  Type of the value; may be NULL.
 * @return   `true` for a view (`slice<T>`) and for a reference.
 */
static bool borrowResultType(Checker *c, Type *t) {
    if (!c || !t) return false;
    Type *b = tsub(c, t);
    return ttIsViewType(b) || (b && b->kind == TY_REF);
}

/**
 * @brief Position of a struct field by name.
 *
 * @param c     Checker, providing the type table.
 * @param t     Type of the struct, possibly behind a reference.
 * @param name  Field name as written in the source.
 * @return      Index into the struct's field list; -1 when the type is not a struct or the name
 *              is not one of its fields.
 */
static int structFieldIndex(Checker *c, Type *t, const char *name) {
    if (!c || !t || !name) return -1;
    Type *b = ttBase(tsub(c, t));
    if (!b || !b->sdef || (b->kind != TY_STRUCT && b->kind != TY_GENERIC)) return -1;
    for (size_t i = 0; i < b->sdef->fields.len; i++) {
        FieldDef *fd = *(FieldDef **)vecAt(&b->sdef->fields, i);
        if (fd && fd->name && strcmp(fd->name, name) == 0) return (int)i;
    }
    return -1;
}

/**
 * @brief Index of a function's parameter that a binding is, by identity.
 *
 * @param f   Function whose parameters are looked up; a method receiver is parameter 0.
 * @param sy  Binding to find.
 * @return    Parameter index, or -1 when the binding is not a parameter of `f`.
 */
static int paramSymIndex(FuncDef *f, Sym *sy) {
    if (!f || !sy) return -1;
    int n = anParamSymCount(f);
    if (n > EFF_MAX_PARAMS) n = EFF_MAX_PARAMS;
    for (int i = 0; i < n; i++)
        if ((Sym *)anParamSyms(f)[i] == sy) return i;
    return -1;
}

/* Forward declarations: the borrow-source trace asks a call which argument its own borrow comes
 * from, so the callee lookup and the argument mapping have to be visible before their bodies. */
static FuncDef *borrowCallee(FuncDef *f);
static Expr *callArgForParam(Expr *e, int i);

/**
 * @brief Follow a returned view back to the parameter whose storage it names.
 *
 * A path of `field` projections is followed, with a view, a `?` unwrap, or a `try` in between, and
 * a call that borrows is followed through the argument it named. An index, a dereference, or a call
 * with no record on the way means the storage is not the parameter's own object, and the answer is
 * "no borrow". Returning "no borrow" is always the conservative answer, because the call site then
 * keeps the rule that reads every argument.
 *
 * @param c      Checker, providing the type table.
 * @param e      Returned value.
 * @param field  Out: index of the field the value is read from, -1 for the parameter itself.
 * @return       Index of the parameter, or -1 when the value does not borrow from one.
 */
static int borrowSourceParam(Checker *c, Expr *e, int *field) {
    *field = -1;
    for (int hops = 0; e && hops < 16; hops++) {
        switch (e->kind) {
        case EX_SLICE: e = e->u.slice.obj; continue;
        case EX_INDEX:
            /* `return self.vals[i]` hands out an element of a view that lives in the parameter:
             * the bytes read were never owned by this frame, so the result borrows from `self`.
             * Without this step a pool accessor such as `pool::atDense` looks like it mints a
             * fresh value, and a caller may promote that value into a younger place (gap G1). */
            e = e->u.index.obj;
            continue;
        case EX_SIGN:  e = e->u.sign.operand; continue;
        case EX_TRY:   e = e->u.try_.operand; continue;
        case EX_CALL:
        case EX_METHOD:
        case EX_ASSOC: {
            /* The value came from a call that borrows: the storage is wherever the argument that
             * call named lives in this frame. */
            FuncDef *callee = borrowResultType(c, e->type) ? borrowCallee(planCallee(e)) : NULL;
            Expr *inner = callee ? callArgForParam(e, planRetBorrowArg(callee)) : NULL;
            int innerField = -1;
            if (!inner) return -1;
            int p = borrowSourceParam(c, inner, &innerField);
            *field = innerField;
            return p;
        }
        case EX_FIELD:
            if (*field < 0) {
                *field = structFieldIndex(c, e->u.field.obj ? e->u.field.obj->type : NULL,
                                          e->u.field.name);
                if (*field < 0) return -1;
            }
            e = e->u.field.obj;
            continue;
        case EX_IDENT:
            return paramSymIndex(c ? c->curFunc : NULL, identBindOf(e));
        default:
            return -1;
        }
    }
    return -1;
}

/**
 * @brief Callee that reported a borrow source for its result.
 *
 * @param f  Resolved callee; may be NULL.
 * @return   `f` or its template when the record sits there; NULL when no source is recorded, or
 *           when the body reported more than one source and the record cannot be used.
 */
static FuncDef *borrowCallee(FuncDef *f) {
    for (int i = 0; f && i < 2; i++) {
        int arg = planRetBorrowArg(f);
        if (arg >= 0) return f;
        if (arg == RET_BORROW_CONFLICT) return NULL;
        f = planTemplate(f);
    }
    return NULL;
}

/**
 * @brief Argument expression that is passed as one parameter of a call.
 *
 * @param e  Call site (`EX_CALL`, `EX_METHOD`, `EX_ASSOC`).
 * @param i  Parameter index; 0 is the receiver of a method.
 * @return   The argument, or NULL when the call has no such argument.
 */
static Expr *callArgForParam(Expr *e, int i) {
    if (!e || i < 0) return NULL;
    if (e->kind == EX_METHOD) {
        if (i == 0) return e->u.method.recv;
        if ((size_t)(i - 1) >= e->u.method.args.len) return NULL;
        return *(Expr **)vecAt(&e->u.method.args, i - 1);
    }
    Vec *args = (e->kind == EX_CALL) ? &e->u.call.args
              : (e->kind == EX_ASSOC) ? &e->u.assoc.args : NULL;
    if (!args || (size_t)i >= args->len) return NULL;
    return *(Expr **)vecAt(args, i);
}

/**
 * @brief Name of the field a borrow record points at, in the callee's own types.
 *
 * @param c      Checker, providing the type table.
 * @param f      Callee carrying the record.
 * @param field  Field index of the recorded parameter; -1 means the parameter's own storage.
 * @return       Field name, or NULL when the record names the whole parameter or cannot be
 *               resolved.
 */
static const char *borrowFieldName(Checker *c, FuncDef *f, int field) {
    int arg = planRetBorrowArg(f);
    if (!c || !f || field < 0 || arg < 0) return NULL;
    if ((size_t)arg >= f->params.len) return NULL;
    Param *p = *(Param **)vecAt(&f->params, arg);
    if (!p || !p->type) return NULL;
    Type *b = ttBase(tsub(c, p->type));
    if (!b || !b->sdef || (size_t)field >= b->sdef->fields.len) return NULL;
    FieldDef *fd = *(FieldDef **)vecAt(&b->sdef->fields, field);
    return fd ? fd->name : NULL;
}

/**
 * @brief Depth of the storage a call result borrows from one of its arguments.
 *
 * The argument's own depth answers "where does the handle live"; the field slot answers "where
 * does the storage that handle names live", and the larger of the two is the conservative answer,
 * because a plate may be younger than the container object that holds it.
 *
 * @param c      Checker.
 * @param arg    Argument the callee named; may be NULL.
 * @param field  Field name on that argument, NULL for the argument itself.
 * @return       Depth of the storage; 0 when the argument cannot be named.
 */
static int borrowArgDepth(Checker *c, Expr *arg, const char *field) {
    if (!arg) return 0;
    int d = targetDepth(c, arg);
    if (field && c->scopes.len != 0) {
        /* A by-value element read borrows the storage the container owns, and the field table
         * records where that storage was last handed out. Ask for the larger of the handle's own
         * depth and the recorded slot: erring toward the longer life is the safe direction. */
        Expr *place = (arg->kind == EX_REF) ? arg->u.ref.operand : arg;
        Sym *root = place ? placeRoot(c, place) : NULL;
        int *slot = root ? fieldDepthEntry(c, root, field, false) : NULL;
        return slot ? maxInt(d, *slot) : d;
    }
    return d;
}

/**
 * @brief Depth a call result has when the callee named a borrow source for it.
 *
 * @param c    Checker.
 * @param e    Call site (`EX_CALL`, `EX_METHOD`, `EX_ASSOC`).
 * @param out  Receives the depth when the call reports a source.
 * @return     `true` when `out` was written, `false` when the call site keeps its own rule.
 */
static bool borrowResultDepth(Checker *c, Expr *e, int *out) {
    if (!c || !e || !out) return false;
    /* A builtin scalar result borrows nothing and carries nothing: answer without the
     * type walks below. This is the common case for arithmetic in a checked body. */
    if (e->type && e->type->kind == TY_BUILTIN) return false;
    /* Views and references always borrow, and so does a by-value result whose type owns bytes
     * (`pool::atDense` hands back a `string` that lives in the pool). The recorded source is what
     * decides; a result the callee built itself has no record and falls through to the old path. */
    if (!borrowResultType(c, e->type) && !typeContainsRef(c->tt, tsub(c, e->type))) return false;
    FuncDef *f = borrowCallee(planCallee(e));
    if (!f) return false;
    Expr *arg = callArgForParam(e, planRetBorrowArg(f));
    if (!arg) return false;
    *out = borrowArgDepth(c, arg, borrowFieldName(c, f, planRetBorrowField(f)));
    return true;
}

/**
 * @brief Public form of the borrow-depth query, for the store rule.
 *
 * A store of a by-value result (`k.atDense(i)` handing back a `string`) stores the pool's bytes,
 * not a new value; the call site needs the depth of that borrow to keep the destination rule
 * honest (gap G1).
 *
 * @param c    Checker, providing the plan table.
 * @param e    Expression whose storage depth is wanted.
 * @param out  Receives the depth when the result borrows.
 * @return     true when `e` is a call whose result borrows existing storage.
 */
bool borrowDepthOf(Checker *c, Expr *e, int *out) { return borrowResultDepth(c, e, out); }

/** Deepest borrow carried by one value: the answer of one `borrowInfo` call. */
typedef struct {
    bool any;    /* some part of the value borrows storage */
    int  depth;  /* deepest depth found; only meaningful when `any` */
} BorrowInfo;

/* The walk is memoized per top-level query (see `BorrowMemo` in check_internal.h). The table
 * starts small and doubles; it is reset by bumping `bmemoGen`, never by clearing entries. */
#define BORROW_MEMO_MIN 2048

/** @brief Hash of one memo key. Pointers are 8-byte aligned; the low bits would be noise. */
static size_t borrowMemoHash(Expr *e, int hops, int phase) {
    size_t h = (size_t)(((uintptr_t)e) >> 4) * (size_t)0x9E3779B97F4A7C15ull;
    h ^= (size_t)(unsigned)hops * (size_t)0x85EBCA6Bull;
    h ^= (size_t)(unsigned)phase * (size_t)0xC2B2AE35ull;
    return h;
}

/** @brief Double the memo table, keeping the entries of the current walk. */
static void borrowMemoGrow(Checker *c) {
    size_t cap = c->bmemoCap ? c->bmemoCap * 2 : BORROW_MEMO_MIN;
    BorrowMemo *t = (BorrowMemo *)calloc(cap, sizeof *t);
    if (!t) return;   /* out of memory: the walk still finishes, just without the memo */
    size_t mask = cap - 1;
    for (size_t i = 0; i < c->bmemoCap; i++) {
        BorrowMemo *m = &c->bmemo[i];
        if (!m->site || m->gen != c->bmemoGen) continue;
        size_t j = borrowMemoHash(m->site, m->hops, (int)m->phase) & mask;
        while (t[j].site) j = (j + 1) & mask;
        t[j] = *m;
    }
    free(c->bmemo);
    c->bmemo = t;
    c->bmemoCap = cap;
}

/** @brief Start a new top-level walk: old entries become unreachable without being cleared. */
static void borrowMemoReset(Checker *c) {
    if (c->bmemoGen == 0xffffffffu) {
        if (c->bmemo) memset(c->bmemo, 0, c->bmemoCap * sizeof *c->bmemo);
        c->bmemoLen = 0;
        c->bmemoGen = 1;
        return;
    }
    c->bmemoGen++;
}

/** @brief Entry for one key, or NULL when the current walk has not computed it yet. */
static BorrowMemo *borrowMemoFind(Checker *c, Expr *e, int hops, int phase) {
    if (!c->bmemo || c->bmemoCap == 0) return NULL;
    size_t mask = c->bmemoCap - 1;
    size_t i = borrowMemoHash(e, hops, phase) & mask;
    for (size_t n = 0; n < c->bmemoCap; n++) {
        BorrowMemo *m = &c->bmemo[i];
        if (!m->site || m->gen != c->bmemoGen) return NULL;
        if (m->site == e && m->hops == hops && (int)m->phase == phase) return m;
        i = (i + 1) & mask;
    }
    return NULL;
}

/** @brief Store the answer of one key, growing the table when it is half full. */
static void borrowMemoPut(Checker *c, Expr *e, int hops, int phase, bool any, int depth) {
    if (!c->bmemo || c->bmemoCap == 0) borrowMemoGrow(c);
    if (!c->bmemo) return;
    if ((c->bmemoLen + 1) * 2 > c->bmemoCap) borrowMemoGrow(c);
    if (!c->bmemo) return;
    size_t mask = c->bmemoCap - 1;
    size_t i = borrowMemoHash(e, hops, phase) & mask;
    for (size_t n = 0; n < c->bmemoCap; n++) {
        BorrowMemo *m = &c->bmemo[i];
        if (!m->site || m->gen != c->bmemoGen) {
            m->site = e;
            m->gen = c->bmemoGen;
            m->hops = hops;
            m->phase = (unsigned char)phase;
            m->any = (unsigned char)any;
            m->depth = depth;
            c->bmemoLen++;
            return;
        }
        if (m->site == e && m->hops == hops && (int)m->phase == phase) {
            m->any = (unsigned char)any;
            m->depth = depth;
            return;
        }
        i = (i + 1) & mask;
    }
}

static BorrowInfo borrowInfo(Checker *c, Expr *e, int hops, int phase);

/** @brief State of one child walk: the hop count its children are reached with. */
typedef struct {
    Checker   *c;
    int        hops;
    BorrowInfo acc;
} BorrowChildWalk;

/** @brief Visit one child of the value being walked and merge its answer. */
static bool borrowChildVisit(void *ctx, Expr *e) {
    BorrowChildWalk *w = (BorrowChildWalk *)ctx;
    BorrowInfo r = borrowInfo(w->c, e, w->hops, 1);
    if (r.any) {
        w->acc.any = true;
        if (r.depth > w->acc.depth) w->acc.depth = r.depth;
    }
    return true;
}

/**
 * @brief Deepest borrow carried by a value, and whether it carries one at all.
 *
 * The walk covers the value's own borrow record, the value its `EX_IDENT` bindings came from
 * (a binding has no storage of its own), and every child expression. The hop count bounds the
 * origin-chain descent at 24, exactly as the pre-memo walk did, so the answers do not change:
 * only the number of visits does.
 *
 * @param c      Checker, providing the plan table and the memo.
 * @param e      Value to inspect.
 * @param hops   Origin hops above this value; the walk stops past 24.
 * @param phase  0 for the value itself, 1 when it is one of another value's children.
 * @return       The deepest borrow found inside the value.
 */
static BorrowInfo borrowInfo(Checker *c, Expr *e, int hops, int phase) {
    BorrowInfo r = { false, 0 };
    if (!c || !e || hops > 24) return r;
    /* These leaves have no origin or children, and borrowResultDepth already
     * rules out builtin scalars. Avoid a memo entry per literal in large tables.
     * A scalar call or arithmetic expression can still have borrowing children. */
    if ((e->kind == EX_INT || e->kind == EX_WIDE_INT || e->kind == EX_BOOL ||
         e->kind == EX_FLOAT) && e->type && e->type->kind == TY_BUILTIN)
        return r;
    BorrowMemo *m = borrowMemoFind(c, e, hops, phase);
    if (m) {
        r.any = m->any != 0;
        r.depth = m->depth;
        return r;
    }
    int d = 0;
    if (borrowDepthOf(c, e, &d)) {
        r.any = true;
        r.depth = d;
    }
    if (e->kind == EX_IDENT) {
        Sym *sy = identBindOf(e);
        if (sy && sy->origin && sy->origin != e) {
            BorrowInfo o = borrowInfo(c, sy->origin, hops + 1, 0);
            if (o.any) {
                r.any = true;
                if (o.depth > r.depth) r.depth = o.depth;
            }
        }
    }
    BorrowChildWalk w = { c, phase ? hops + 1 : hops, r };
    AstVisit v = { borrowChildVisit, NULL, &w };
    astWalkExprChildren(e, &v);
    r = w.acc;
    borrowMemoPut(c, e, hops, phase, r.any, r.depth);
    return r;
}

/**
 * @brief Does any part of this value borrow storage, and how deep is the deepest borrow.
 *
 * @param c    Checker.
 * @param e    Expression to inspect.
 * @param out  Receives the deepest borrowed depth (0 when nothing borrows).
 * @return     True when some part of the value borrows existing storage.
 */
bool borrowDepthAnywhere(Checker *c, Expr *e, int *out) {
    if (out) *out = 0;
    if (!c || !e) return false;
    borrowMemoReset(c);
    BorrowInfo r = borrowInfo(c, e, 0, 0);
    if (out) *out = r.depth;
    return r.any;
}

/**
 * @brief Depth of the storage the references carried by a value point at.
 *
 * A smaller number means a longer life; 0 means a parameter or a global, that is, outside this
 * frame. This is the quantity the reference rule compares against the depth of the target storage,
 * so every approximation has to err large: too large only rejects, too small lets a dangling
 * reference through.
 *
 * @param c  Checker.
 * @param e  Expression to inspect.
 * @return   Depth of the references inside the value; 0 when the type cannot carry a reference.
 */
int targetDepth(Checker *c, Expr *e) {
    if (!e) return 0;
    /* The only reason to return early: this type cannot carry a reference. A type that mentions a
     * type parameter must not take that exit -- inside a generic body the depth assumes the
     * parameter may carry a reference, and the instance check decides whether the rule applies.
     * `EX_DYN` must not take it either: `dyn T` itself carries no reference, but the payload is
     * **copied into the pool**, so the value carries the references of what the payload points at
     * (the payload's references count too). */
    if (e->kind != EX_DYN && !typeContainsRef(c->tt, tsub(c, e->type)) &&
        !mentionsParam(e->type)) return 0;
    /* A binding's depth is authoritative on the binding, not on the expression node: the node's
     * copy is written when the expression is first checked, while the data-flow analysis settles
     * binding depths only afterwards, over the whole control flow. Reading the node here would
     * answer with a pre-fixpoint value and report a struct that holds an allocation as holding no
     * live pointer. */
    if (!c->substParams && !mentionsParam(e->type) && anRefDepth(e)) {
        if (e->kind != EX_IDENT) return anRefDepth(e);
        Sym *syc = identBindOf(e);
        if (!syc || !syc->type || tsub(c, syc->type)->kind != TY_REF ||
            anRefDepth(syc) >= anRefDepth(e)) return anRefDepth(e);
    }

    int d = 0;
    switch (e->kind) {
    case EX_REF:
        d = slotDepth(c, e->u.ref.operand);
        break;
    case EX_EXT:
        d = slotDepth(c, e->u.ext_.call);
        break;   /* `ext f(x)`: spawned call (cloned from EX_REF) */
    case EX_DEREF:
        /* The value of `*p` lives where `p` points, so it has the depth of `p`. */
        d = targetDepth(c, e->u.deref.operand);
        break;
    case EX_SPLICE:
        d = targetDepth(c, e->u.splice.value);
        break;
    case EX_SIGN:
        /* `p!` only drops nullability; it still refers to the same storage. */
        d = targetDepth(c, e->u.sign.operand);
        break;
    case EX_DYN:
        /* The payload is copied into the pool: its references are this value's references, and the
         * pool lives in the place this site names -- both bound how long the value can live. */
        d = targetDepth(c, e->u.dynv.payload);
        break;
    case EX_NEW:
    case EX_GENCALL:
        /* A freshly allocated object lives until the end of the enclosing block, so
         * its depth is the number the checker recorded for the site. */
        d = anRefDepth(e);
        break;
    case EX_COALESCE:
        /* Either side can become the result, so take the deeper one. The deeper
         * answer is the conservative one. */
        d = maxInt(targetDepth(c, e->u.coalesce.main),
                   targetDepth(c, e->u.coalesce.fallback));
        break;
    case EX_BLOCK:
        d = targetDepth(c, e->u.block_.tail);
        break;
    case EX_IF:
        d = maxInt(targetDepth(c, e->u.if_.thenValue), targetDepth(c, e->u.if_.elseValue));
        break;
    case EX_MATCH:
        /* One arm becomes the result, so take the deepest of them. The deeper answer
         * is the conservative one. */
        d = targetDepth(c, e->u.match_.scrutinee);
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av) d = maxInt(d, targetDepth(c, av));
        }
        break;
    /* `?` and a conversion pass the operand's references through, a slice is a view over the
     * object it indexes, and an operator can only carry what its operands carry. Falling into
     * `default: return 0` would **underestimate** the depth, and the depth decides how long the
     * storage has to live => unsafe. */
    case EX_SLICE:
        /* A subview keeps the descriptor's backing. A fixed array
         * contributes the lifetime of its own storage. */
        d = ttIsViewType(e->u.slice.obj->type)
            ? targetDepth(c, e->u.slice.obj) : slotDepth(c, e->u.slice.obj);
        break;
    case EX_TRY:
        d = targetDepth(c, e->u.try_.operand);
        break;
    case EX_CONV:
        d = targetDepth(c, e->u.conv.operand);
        break;
    case EX_BIN:
        d = maxInt(targetDepth(c, e->u.bin.left), targetDepth(c, e->u.bin.right));
        break;
    case EX_UN:
        d = targetDepth(c, e->u.un.operand);
        break;
    case EX_IDENT: {
        /* An aggregate binding that holds references has to be asked where those references
         * point, not how deep its own slot is: `return h` (with `h` holding a reference to
         * parameter `p`) answered by slot depth 1 would reject a legal program. Slot depth is
         * still the right answer for "storing into this binding" (`slotDepth` computes that); the
         * two questions are kept apart. */
        Sym *sy = lookup(c, e->u.ident.name);
        if (sy && sy->type && typeContainsRef(c->tt, tsub(c, sy->type))) d = anRefDepth(sy);
        else d = slotDepth(c, e);
        /* The `typeContainsRef` test above is not enough: it answers false when a **field** type
         * is a reference, so a binding of `struct holder { p: ?ref i32 }` would report 0 without
         * ever consulting the field table. So the per-field bound is taken again whatever the type
         * says. */
        if (sy) {
            for (int fi = 0; fi < sy->nfields; fi++)
                if (sy->fields[fi].depth > d) d = sy->fields[fi].depth;
            if (sy->otherDepth > d) d = sy->otherDepth;
        }
        break;
    }
    case EX_FIELD: case EX_INDEX:
        /* Read the depth recorded on the field itself. Reporting the enclosing slot's depth would
         * reject `h.p`, and a later `h.p = null` could not repair it, because the two answers say
         * different things. When the field has no entry (just declared, or the name does not
         * match), fall back to the conservative place depth.
         *
         * An element (`arr[0]`) is the same cell as a field: `arr[0] = p` is recorded in `arr`'s
         * `[0]` slot, and `return arr[0]` has to read exactly that cell (promotion lowers it to the
         * required level). Checking only `EX_FIELD` would send elements back to `slotDepth` (array
         * slot depth 1) and falsely reject a returned `new` from this frame. */
        {
            Sym *rf = placeRoot(c, e);
            /* `(*a).next` cannot be named (`placeRoot` does not walk through a dereference), but
             * the slot hangs on `a`: promotion of a cycle/chain (`(*a).next = b`) needs it to pass
             * the requirement on to the object `b` points at. */
            if (!rf) rf = destDerefSym(c, e);
            const char *key = fieldSlotKey(c, e);
            int *slot = (rf && key) ? fieldDepthEntry(c, rf, key, false) : NULL;
            if (slot) { d = *slot; break; }
        }
        d = slotDepth(c, e);
        break;
    case EX_STRUCTLIT:
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            d = maxInt(d, targetDepth(c, (*(FieldInit **)vecAt(&e->u.lit.inits, i))->value));
        break;
    /* A lambda's value is its environment: the field values are the reads that happen here;
     * the body belongs to the generated `call` method and is analysed there. */
    case EX_LAMBDA:
        for (size_t i = 0; i < e->u.lambda.inits.len; i++)
            d = maxInt(d, targetDepth(c, (*(FieldInit **)vecAt(&e->u.lambda.inits, i))->value));
        break;
    case EX_ARRAYLIT:
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            d = maxInt(d, targetDepth(c, *(Expr **)vecAt(&e->u.arraylit.elems, i)));
        break;
    case EX_CALL:
        /* The depth of a call result is the maximum depth of its arguments. Why that is a sound
         * upper bound: the references a callee can return come only from static storage (0) or from
         * its arguments (<= max(argument)); returning a reference to one of its own locals is
         * rejected by its own return check, so there is no third source. Taking the maximum is what
         * keeps a callee that returns one of its reference arguments unchanged.
         *
         * A callee that hands back a **view of storage that already exists** names the argument
         * the storage belongs to, and the result lives exactly as long as that storage. The call
         * then creates nothing, so its own block level takes no part. */
        for (size_t i = 0; i < e->u.call.args.len; i++)
            d = maxInt(d, targetDepth(c, *(Expr **)vecAt(&e->u.call.args, i)));
        (void)borrowResultDepth(c, e, &d);
        break;
    case EX_METHOD:
        d = maxInt(d, targetDepth(c, e->u.method.recv));   /* the receiver is an argument too */
        for (size_t i = 0; i < e->u.method.args.len; i++)
            d = maxInt(d, targetDepth(c, *(Expr **)vecAt(&e->u.method.args, i)));
        (void)borrowResultDepth(c, e, &d);
        break;
    case EX_ENUMVAL:
        /* An enum payload construction such as `shape.holding(a[..])` puts the payload inside
         * this value, so, exactly as for an array literal, the value's depth is the payload's
         * depth. */
        for (size_t i = 0; i < e->u.enumval.args.len; i++)
            d = maxInt(d, targetDepth(c, *(Expr **)vecAt(&e->u.enumval.args, i)));
        break;
    case EX_ASSOC:
        for (size_t i = 0; i < e->u.assoc.args.len; i++)
            d = maxInt(d, targetDepth(c, *(Expr **)vecAt(&e->u.assoc.args, i)));
        (void)borrowResultDepth(c, e, &d);
        break;
    default:
        d = 0;
        break;
    }
    /* Comparison against `EXTC_DBG_RHO`: the baseline depends only on lexical block depth and the
     * origin chain and reads neither the solver nor the cache. A larger baseline means the checker
     * underestimated the value's lifetime, which is exactly the direction that produces dangling
     * allocations. */
    if (dbgOn("EXTC_DBG_RHO")) {
        Expr *seen[40];
        int pure = targetDepthPure(c, e, 0, seen);
        if (pure != d)
            fprintf(stderr, "[rho] %s:%d kind=%d cached=%d pure=%d %s\n",
                    c->ctx && c->ctx->path ? c->ctx->path : "?", e->line, (int)e->kind, d, pure,
                    pure > d ? "UNDER" : "OVER");
    }
    /* A node that mentions a type parameter is not cached: that number holds only inside the
     * generic body and may not hold for an instance. */
    if (!c->substParams && !mentionsParam(e->type)) anSetRefDepth(e, d);
    return d;
}

/* -------------------------------------------------------- returned views of frame storage */

/**
 * @brief Follow a value that borrows back to the binding its storage sits in.
 *
 * The walk is the one `borrowSourceParam` makes, with a different answer: the binding instead
 * of the parameter index. The caller asks "does this storage belong to the frame that is handing
 * the value out", and a parameter and a local answer that question differently, so the index is
 * not enough. Only shapes that keep the storage question alive are crossed: a view, a range slice,
 * an element, a field projection, a `?` or `!`, or a call that reports which argument its result
 * borrows from. A call that copies (`snapshot`) or any other shape ends the walk: the bytes are
 * then somebody else's business.
 *
 * @param c  Checker, providing the plan table.
 * @param e  Expression whose storage is wanted.
 * @return   The binding the storage hangs on, or NULL when the shape cannot be traced.
 */
static Sym *borrowRootSym(Checker *c, Expr *e) {
    (void)c;
    for (int hops = 0; e && hops < 16; hops++) {
        switch (e->kind) {
        case EX_SLICE: e = e->u.slice.obj; continue;
        case EX_INDEX: e = e->u.index.obj; continue;
        case EX_FIELD: e = e->u.field.obj; continue;
        case EX_SIGN:  e = e->u.sign.operand; continue;
        case EX_TRY:   e = e->u.try_.operand; continue;
        case EX_CALL: case EX_METHOD: case EX_ASSOC: {
            FuncDef *callee = borrowCallee(planCallee(e));
            Expr *inner = callee ? callArgForParam(e, planRetBorrowArg(callee)) : NULL;
            /* The explicit view spellings are the fallback: they always borrow, whether or not the
             * body's record is available yet. */
            if (!inner && e->kind == EX_METHOD && e->u.method.recv && e->u.method.name &&
                (strcmp(e->u.method.name, "view") == 0 ||
                 strcmp(e->u.method.name, "viewMut") == 0 ||
                 strcmp(e->u.method.name, "asSlice") == 0 ||
                 strcmp(e->u.method.name, "asMutSlice") == 0))
                inner = e->u.method.recv;
            if (!inner) return NULL;
            e = inner;
            continue;
        }
        case EX_IDENT: return identBindOf(e);
        default: return NULL;
        }
    }
    return NULL;
}

/**
 * @brief Does the value about to be returned hand out a view of storage this frame owns?
 *
 * The depth model answers this for stack storage: `a[..]` on a local array reports depth 1 and
 * is rejected. A container that owns its bytes reports depth 0 instead, because its payload was
 * taken from the heap, so the references inside it look as if somebody outside the frame owns
 * them. The frame, however, runs the container's drop hook when it ends and hands that storage
 * back, so a view returned from `var v: vector<i64>` dangles in the caller -- the hole this
 * check closes. The returned view is resolved to the binding its bytes live in; a local container
 * that can hand its storage back is refused, a parameter or a global is not.
 *
 * A view that cannot be traced to a named container is left to the depth checks: a string literal
 * or a `new` block is not a container whose storage moves, and the depth answers are right for
 * those.
 *
 * @param c     Checker.
 * @param e     Returned value; an aggregate is walked into its parts.
 * @param line  Source line of the return.
 * @return      true when a diagnostic was reported.
 */
bool ckReturnViewOfFrame(Checker *c, Expr *e, int line) {
    if (!e) return false;
    /* An aggregate is handed back part by part, and a view inside it outlives the frame just the
     * same, so every part that can carry one is visited. */
    switch (e->kind) {
    case EX_STRUCTLIT:
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            if (ckReturnViewOfFrame(c, (*(FieldInit **)vecAt(&e->u.lit.inits, i))->value, line))
                return true;
        return false;
    case EX_ARRAYLIT:
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            if (ckReturnViewOfFrame(c, *(Expr **)vecAt(&e->u.arraylit.elems, i), line)) return true;
        return false;
    case EX_ENUMVAL:
        for (size_t i = 0; i < e->u.enumval.args.len; i++)
            if (ckReturnViewOfFrame(c, *(Expr **)vecAt(&e->u.enumval.args, i), line)) return true;
        return false;
    case EX_COALESCE:
        return ckReturnViewOfFrame(c, e->u.coalesce.main, line) ||
               ckReturnViewOfFrame(c, e->u.coalesce.fallback, line);
    case EX_MATCH:
        if (ckReturnViewOfFrame(c, e->u.match_.scrutinee, line)) return true;
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av && ckReturnViewOfFrame(c, av, line)) return true;
        }
        return false;
    case EX_TRY:  return ckReturnViewOfFrame(c, e->u.try_.operand, line);
    case EX_SIGN: return ckReturnViewOfFrame(c, e->u.sign.operand, line);
    case EX_DYN:  return ckReturnViewOfFrame(c, e->u.dynv.payload, line);
    default: break;
    }
    Type *t = e->type ? ttBase(tsub(c, e->type)) : NULL;
    if (!t || !ttIsViewType(t)) return false;
    Sym *root = borrowRootSym(c, e);
    /* A binding that is itself a view handle: resolve it to the container it was made from.
     * `var s = v.view()` then `return s` is the same dangling view as `return v.view()`. */
    for (int hops = 0; root && hops < 8; hops++) {
        Type *rt = root->type ? tsub(c, root->type) : NULL;
        Expr *from = root->initSrc ? root->initSrc : root->viewSrc;
        if (!rt || !ttIsViewType(rt) || !from) break;
        Sym *src = borrowRootSym(c, from);
        if (!src || src == root) break;
        root = src;
    }
    if (!root || !root->type) return false;
    /* A captured owner outlives this invocation. MIR follows the receiver at the call. */
    if (ckLambdaOuter(c, root)) return false;
    Type *rt = tsub(c, root->type);
    if (ttIsViewType(rt)) return false;               /* untraced view: the depth checks rule on it */
    if (ckStaticStorage(root) || root->depth < 1) return false;  /* static storage, or the caller's */
    if (!ckStorageCanMove(c, root->type)) return false;         /* stack storage: depth already says so */
    ckError(c, line,
            "take a copy (`snapshot()`) before returning the view, or return the container itself",
            "this return value is a view of `%s`, whose storage this frame releases when it ends",
            typeStr(c, rt));
    return true;
}

/**
 * @brief Tell whether a place denotes storage somebody else owns.
 *
 * Unlike `exprBorrowed` this does not look at the value's type (`*p` may carry no reference at
 * all); it asks only who owns the storage. It is used when a reference is re-created, as in
 * `ref *p`, where the question is whether the result still points into the caller's frame.
 *
 * @param c  Checker.
 * @param e  Place expression.
 * @return   `true` when the storage is reached through a dereference or belongs to a parameter
 *           rather than to this frame.
 */
static bool placeIsBorrowed(Checker *c, Expr *e) {
    if (!e) return false;
    if (e->kind == EX_DEREF) return placeIsBorrowed(c, e->u.deref.operand);
    if (e->kind == EX_IDENT || e->kind == EX_FIELD || e->kind == EX_INDEX) {
        Sym *root = placeRoot(c, e);
        return root && root->depth == 0 && !ckStaticStorage(root);
    }
    return false;
}

/**
 * @brief Tell whether a value holds a reference borrowed from outside this frame.
 *
 * A reference that traces to a parameter or to a call result is borrowed: its real lifetime is
 * decided by the caller, so the callee may pass it on but may not store it anywhere that outlives
 * this call. A reference to a global does not count as borrowed: static storage outlives every
 * frame.
 *
 * The type-level exit is the only early return allowed here: a node that mentions a type parameter
 * has to be walked, because a deferred check recorded inside a generic body consumes this answer at
 * instantiation.
 *
 * @param c  Checker.
 * @param e  Expression to inspect.
 * @return   `true` when the value is, or may be, borrowed.
 */
static bool exprBorrowed(Checker *c, Expr *e) {
    if (!e) return false;
    /* The only reason to answer without looking: this type cannot carry a reference. A node that
     * mentions a type parameter must not take this exit, since the generic body's deferred check
     * needs this answer; `EX_DYN` must not take it either, because the payload is copied into the
     * pool => the value borrows whatever the payload borrowed. */
    if (e->kind != EX_DYN && !typeContainsRef(c->tt, tsub(c, e->type)) &&
        !mentionsParam(e->type)) return false;
    switch (e->kind) {
    case EX_DYN: return exprBorrowed(c, e->u.dynv.payload);
    case EX_IDENT: case EX_FIELD: case EX_INDEX: {
        Sym *root = placeRoot(c, e);
        /* Depth 0 and not a global => borrowed. A global/static is 0 too, but anybody may store
         * it. */
        if (root && root->depth == 0 && !ckStaticStorage(root)) return true;
        /* A local **initialized from** a borrowed value carries that borrow: `q` has the
         * parameter's lifetime, so writing it into a global is still storing a borrow (the caller's
         * lifetime) even though `q` itself is a local of this frame. Asking only the binding's own
         * lexical depth would answer false and let it through. */
        Sym *sy = (e->kind == EX_IDENT) ? identBindOf(e) : root;
        if (sy && sy->depth > 0 && sy->origin && sy->origin->kind == EX_IDENT)
            return exprBorrowed(c, sy->origin);
        /* Only a **plain binding** is followed, and the narrowness is load-bearing: following
         * `EX_FIELD` origins as well made `self.top = t.next` (read a reference out of the object
         * `self` points at and write it back into that same object) report "cannot store a borrowed
         * value into something that outlives this call", while both sides sit behind the same
         * `mut ref` and no lifetime was extended. */
        return false;
    }
    case EX_SIGN:
        /* The nullable suffix changes the type's promise, not where the value came from => the
         * borrowed status is passed through unchanged. */
        return exprBorrowed(c, e->u.sign.operand);
    case EX_COALESCE:
        /* Either side can become the result, so if either side is borrowed the whole expression
         * is borrowed. */
        return exprBorrowed(c, e->u.coalesce.main) ||
               exprBorrowed(c, e->u.coalesce.fallback);
    case EX_MATCH:
        /* One arm becomes the result, so if any arm is borrowed the whole expression is
         * borrowed. */
        if (exprBorrowed(c, e->u.match_.scrutinee)) return true;
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av && exprBorrowed(c, av)) return true;
        }
        return false;
    case EX_REF:
        /* `ref *p` re-creates a reference and hides that it comes from a parameter: `*p` denotes
         * the storage `p` points at, so the question is whether that storage is borrowed.
         * `exprBorrowed` must not be recursed into here: the value of `*p` may be `i32`, and the
         * type exit above would drop that case. */
        if (e->u.ref.operand->kind == EX_DEREF)
            return placeIsBorrowed(c, e->u.ref.operand->u.deref.operand);
        return exprBorrowed(c, e->u.ref.operand);
    case EX_SLICE: return exprBorrowed(c, e->u.slice.obj);
    case EX_CALL:
        for (size_t i = 0; i < e->u.call.args.len; i++)
            if (exprBorrowed(c, *(Expr **)vecAt(&e->u.call.args, i))) return true;
        return false;
    case EX_METHOD:
        if (exprBorrowed(c, e->u.method.recv)) return true;
        for (size_t i = 0; i < e->u.method.args.len; i++)
            if (exprBorrowed(c, *(Expr **)vecAt(&e->u.method.args, i))) return true;
        return false;
    case EX_ASSOC:
        for (size_t i = 0; i < e->u.assoc.args.len; i++)
            if (exprBorrowed(c, *(Expr **)vecAt(&e->u.assoc.args, i))) return true;
        return false;
    case EX_ENUMVAL:
        /* Payload construction: a borrowed payload makes the constructed value borrowed, exactly as
         * for an array literal. */
        for (size_t i = 0; i < e->u.enumval.args.len; i++)
            if (exprBorrowed(c, *(Expr **)vecAt(&e->u.enumval.args, i))) return true;
        return false;
    default: return false;      /* literals, globals, and fresh allocations belong to this frame */
    }
}

/**
 * @brief Tell whether the root of a value comes from a parameter of some function.
 *
 * If it does, the lifetime obligation is handed to the call site, which knows how long the
 * corresponding argument lives. `placeRootName` resolves the root of the place: `v` stays `v`,
 * `*p` becomes `p`, and `l.head` becomes `l`.
 *
 * @param c    Checker; unused, kept so the predicate matches its siblings.
 * @param f    Function definition providing the parameter names.
 * @param val  Value to trace.
 * @return     `true` when the value's root is a parameter name of `f`; `false` when the value is
 *             NULL, the function is NULL, or the root cannot be named.
 */
bool valTracesToParam(Checker *c, FuncDef *f, Expr *val) {
    /* This predicate uses only "function and value"; the checker parameter is kept so the signature
     * matches its siblings. */
    (void)c;
    if (!val || !f) return false;
    const char *root = placeRootName(val);
    if (!root) return false;
    for (size_t i = 0; i < f->params.len; i++)
        if (strcmp((*(Param **)vecAt(&f->params, i))->name, root) == 0) return true;
    return false;
}

static void recordRefCheck(Checker *c, Expr *val, Expr *target, int at,
                           int line, const char *what);

/** @brief Update the binding or field depth after a write to a known place. */
void noteStore(Checker *c, Expr *value, Expr *target) {
    if (!c || !value || !target) return;
    Sym *vs = placeRoot(c, target);
    /* A dereference has no syntactic root. Its fields still belong to the
     * binding on the other side of that dereference. */
    if (!vs) vs = destDerefSym(c, target);
    if (!vs) return;
    int d2 = valDepthForStore(c, value);
    if (!(d2 > 0 || (vs->type && typeContainsRef(c->tt, vs->type)))) return;
    if (target->kind == EX_IDENT) {
        /* The **check-time** half of write invalidation: when a whole-value write happens, the
         * "proven non-null" fact about this binding must already be void. The assertion turns that
         * into a checked invariant -- if some write path forgets `unNarrow`, a debug build fires. */
        EXTC_DBG_ASSERT_MSGF(!isNarrowed(c, vs->cname),
                             "write without invalidating the non-null proof of `%s`", vs->name);
        noteWholeValueDepthWrite(c, vs, value, d2);
    } else {
        const char *fn2 = (target->kind == EX_FIELD || target->kind == EX_INDEX)
                          ? fieldSlotKey(c, target) : NULL;
        c->curStoreVal = value;
        noteFieldDepthWrite(c, vs, fn2, d2);
        c->curStoreVal = NULL;
    }
}

/**
 * @brief Record which parameter a returned view borrows its storage from.
 *
 * The record is written by the `return` statement and read at the call site. Two `return`
 * statements that name different sources leave the body with no single answer, and the record
 * then says so: the call site falls back to the conservative rule that reads every argument.
 * That covers the shape which cannot be followed at all, such as a view of a local container:
 * the storage there is the frame's own, so the result does not borrow from a parameter.
 *
 * @param c      Checker.
 * @param value  Returned value.
 */
void noteReturnBorrow(Checker *c, Expr *value) {
    if (!c || !c->curFunc || !value) return;
    FuncDef *f = c->curFunc;
    int field = -1;
    int arg = -1;
    bool viewy = borrowResultType(c, value->type);
    /* A result that is handed back by value can still borrow: `pool::atDense` returns `T`, and
     * for a `T` that owns bytes (`string`, `buf`, a struct holding a view) those bytes live in
     * the pool the receiver names. Record that source too, otherwise rule R gives the result a
     * fresh level and rule S lets it be promoted into a younger place (gap G1). */
    /* A type parameter may be instantiated with a type that owns bytes (`pool<T>::atDense`
     * returns `T`), so treat it as carrying storage here: the call-site side decides again with
     * the instantiated type, where a scalar `T` falls through to the old path. */
    Type *vt = tsub(c, value->type);
    bool carries = viewy || (vt && vt->kind == TY_PARAM)
                || typeContainsRef(c->tt, vt);
    if (carries) arg = borrowSourceParam(c, value, &field);
    if (arg < 0 && viewy) {
        /* A `return` that names no parameter source is a second answer for this body, and the
         * storage it hands out may be younger than any borrow record would say. */
        if (planRetBorrowArg(f) >= 0) planSetRetBorrow(f, RET_BORROW_CONFLICT, -1);
        return;
    }
    if (planRetBorrowArg(f) == RET_BORROW_CONFLICT) return;
    if (planRetBorrowArg(f) < 0) {
        planSetRetBorrow(f, arg, field);
        return;
    }
    if (planRetBorrowArg(f) != arg || planRetBorrowField(f) != field)
        planSetRetBorrow(f, RET_BORROW_CONFLICT, -1);
}

/**
 * @brief Find the root origin of a value.
 *
 * Walks the carrier chain until it reaches an expression that is not a binding with a known
 * origin; that is where the value really came from. Flattening the chain here is what keeps the
 * origin usable later: an intermediate binding may have left its scope by then and `lookup`
 * would miss it.
 *
 * @param c     Checker.
 * @param val   Expression to find the origin of.
 * @param hops  Binding steps already taken; stops after 32.
 * @return      The root expression; `val` itself when there is no origin to follow.
 */
Expr *originOf(Checker *c, Expr *val, int hops) {
    if (!val) return val;
    if (hops > 32) { EXTC_DBG_NOTE("carrier walk: recursion budget (32) exhausted"); return val; }
    /* A struct literal, `new` and the like are their own origin. */
    if (val->kind != EX_IDENT) return val;
    Sym *sy = lookup(c, val->u.ident.name);
    /* An untracked binding is its own origin. */
    if (!sy || !sy->origin) return val;
    return originOf(c, sy->origin, hops + 1);
}

/**
 * @brief Record the origin of a binding's value and flatten the carrier chain to its root.
 *
 * The origin has to be flattened: an intermediate binding in the chain may have left its scope by
 * the time it is traced again, `lookup` would miss it, and the chain would break. A binding whose
 * address was taken is not recorded.
 *
 * @param c   Checker.
 * @param sy  Binding being assigned or initialized.
 * @param val Expression whose origin is recorded.
 */
void noteOrigin(Checker *c, Sym *sy, Expr *val) {
    if (!sy || sy->addressed) return;
    /* A literal initializer is useful evidence. A later null assignment
     * must not erase the origin of a value reachable on another path. */
    bool literal = val && (val->kind == EX_NULL || val->kind == EX_INT || val->kind == EX_FLOAT ||
                           val->kind == EX_BOOL || val->kind == EX_STR);
    bool haveReal = sy->origin && sy->origin->kind != EX_NULL && sy->origin->kind != EX_INT &&
                    sy->origin->kind != EX_FLOAT && sy->origin->kind != EX_BOOL &&
                    sy->origin->kind != EX_STR;
    if (literal && haveReal) return;
    sy->origin = originOf(c, val, 0);
}

/**
 * @brief Tell whether a store writes an element through a view.
 *
 * The storage behind a view is a flat array of values the container owns: an element store writes
 * the bytes and nothing else. For a plain value that is exactly right; for a value that owns a
 * reservation (a `@drop` type) it produces a second owner that no hook ever releases for the copy,
 * and the original name releases it a second time. `buf<T>::push` does exactly this
 * `self.vals[self.n] = v`, so the rule in `checkStoreEscape` and its deferred twin in
 * `runRefCheck` are what keep a container from holding an owning element.
 *
 * @param target  Left side of an assignment; may be NULL.
 * @return        True when it is `view[i]` (any projection whose immediate object is a view).
 */
static bool storesIntoView(const Expr *target) {
    if (!target || target->kind != EX_INDEX) return false;
    const Expr *obj = target->u.index.obj;
    if (!obj || !obj->type) return false;
    return ttIsViewType(obj->type);
}

/** @brief Validate view-element ownership, deferring generic stores until
 * instantiation. MIR checks local lifetimes on the complete control flow. */
bool checkStoreEscape(Checker *c, Expr *val, Expr *target, int line) {
    /* Keep the target for the generic view-element and lifetime checks. */
    if (mentionsParam(val->type)) {
        recordRefCheck(c, val, target, slotDepth(c, target), line, "this assignment");
        return false;
    }
    /* Reject projections that would duplicate a drop obligation. For names
     * and temporaries MIR validates the actual transfer on each path. */
    if (storesIntoView(target) && typeHasDrop(c, val->type, 0)) {
        if (val->kind == EX_IDENT || !isPlace(val)) return false;
        ckError(c, line,
                "A view is a flat array of values: storing writes the bytes and the container never"
                " runs a `@drop` hook for that copy, so the value would be released twice -- once"
                " here and once when the original name dies. Keep the element type plain, or own"
                " the value outside the container.",
                "cannot store `%s` into a view element: it owns a reservation and the copy would"
                " never be dropped", typeStr(c, val->type));
        return true;
    }
    if (c->curFunc) return false;
    int at = storeLayer(c, target);
    bool bad = checkEscape(c, val, at, line, "this assignment");
    if (at == 0 && exprBorrowed(c, val)) {
        ckError(c, line,
                "A borrowed value may not be stored where it outlives the call: its real "
                "lifetime is unknown here. Copy it, or store it into a local of this frame.",
                "cannot store a borrowed value into something that outlives this call");
        return true;
    }
    return bad;
}

/**
 * @brief Defer the size check of `new T[n]` to instantiation.
 *
 * It is recorded only inside a generic body (the visible type parameters are non-empty); a
 * concrete type can be decided on the spot, and deferring would only make the error arrive
 * later.
 *
 * @param c     Checker; records are appended to `c->refChecks`.
 * @param t     Declared element type.
 * @param line  Source line for the diagnostic.
 */
void recordNewSizeCheck(Checker *c, Type *t, int line) {
    /* A free generic function needs this record just as a generic method does: the replay loop
     * walks `c.funcInsts` and the rule is the same. Gating on `owner` would drop the `new T[n]`
     * size check in `fn f<T>(n: i64) -> mut slice<T>`. */
    if (!c->curFunc) return;
    if (!funcTParams(c->curFunc) || funcTParams(c->curFunc)->len == 0) return;
    RefCheck *rc = (RefCheck *)arenaAllocZero(c->arena, sizeof(RefCheck));
    rc->isNewSize = true;
    rc->declType  = t;
    rc->line      = line;
    rc->func      = c->curFunc;
    *(RefCheck **)vecPush(&c->refChecks) = rc;
}

/**
 * @brief Defer the zero-value check of a declaration without an initializer to instantiation.
 *
 * Inside a generic body, whether `T` has a zero value is only known once the type argument is,
 * so the check is recorded here and decided at instantiation. It is recorded only when the
 * visible type parameters are non-empty.
 *
 * @param c     Checker; records are appended to `c->refChecks`.
 * @param t     Declared type.
 * @param line  Source line for the diagnostic.
 * @param name  Binding name, for the diagnostic.
 */
void recordZeroCheck(Checker *c, Type *t, int line, const char *name) {
    /* A free generic function needs this record just as a generic method does: the replay loop
     * walks `c.funcInsts` anyway and the rule is the same -- a `T` without a zero value cannot
     * be default-initialized. Looking only at `owner` would miss free generic functions. */
    if (!c->curFunc) return;
    if (!funcTParams(c->curFunc) || funcTParams(c->curFunc)->len == 0) return;
    RefCheck *rc = (RefCheck *)arenaAllocZero(c->arena, sizeof(RefCheck));
    rc->isZero   = true;
    rc->declType = t;
    rc->line     = line;
    rc->what     = name;
    rc->func     = c->curFunc;
    rc->ctx      = c->ctx;
    *(RefCheck **)vecPush(&c->refChecks) = rc;
}

/**
 * @brief Record a deferred reference check, to be decided at instantiation.
 *
 * It is recorded only inside a generic body and only when the value mentions a type parameter;
 * a concrete type can be decided on the spot, and deferring would only make the error arrive
 * later. The depth and the borrowed flag are computed now, while the scope is open and
 * `lookup` still finds the parameters: at instantiation the function scope is gone, the depth
 * would answer 0, and the check would silently do nothing.
 *
 * @param c       Checker; records are appended to `c->refChecks`.
 * @param val     Value whose depth is checked.
 * @param target  Place it is stored into; NULL for a return.
 * @param at      Depth the value has to reach; 0 means it must outlive this frame.
 * @param line    Source line for the diagnostic.
 * @param what    Operation being checked, named in the diagnostic.
 */
static void recordRefCheck(Checker *c, Expr *val, Expr *target, int at,
                           int line, const char *what) {
    /* Same rule as `recordZeroCheck`: a free generic function stores references too, and at
     * instantiation the scope is gone, so the check has to be recorded now or never. */
    if (!c->curFunc) return;
    if (!funcTParams(c->curFunc) || funcTParams(c->curFunc)->len == 0) return;
    RefCheck *rc = (RefCheck *)arenaAllocZero(c->arena, sizeof(RefCheck));
    rc->val    = val;
    rc->target = target;
    rc->at     = at;
    rc->line   = line;
    rc->what   = what;
    rc->func   = c->curFunc;
    /* Fourth kind (see `viewElem`): an owning value stored into a view element. The element type
     * is opaque while the template is checked, so the decision waits for the instance. */
    rc->ctx      = c->ctx;
    rc->viewElem = storesIntoView(target);
    /* Whether that store is a **move** into the slot, decided exactly as the concrete case in
     * `checkStoreEscape` decides it: a plain name hands its ownership over, a temporary has no
     * owner to drop it. Neither is marked moved in the checker (see `checkStoreEscape`). */
    if (rc->viewElem && (val->kind == EX_IDENT || !isPlace(val))) rc->viewMove = true;
    /* Compute these numbers now, while the scope is open and `lookup` still finds the
     * parameters. The walk does not stop early for a node that mentions a type parameter, so
     * this depth is computed under the assumption "the parameter may carry a reference", which
     * is exactly the number the instance check needs. */
    rc->depth    = targetDepth(c, val);
    anSetBorrowed(rc, exprBorrowed(c, val));
    *(RefCheck **)vecPush(&c->refChecks) = rc;
}

/** @brief Check storage outside a function, e.g. a global initializer.
 *
 * Function-local obligations are handled in MIR. Generic view stores
 * already recorded their instance checks in checkStoreEscape.
 */
bool checkEscape(Checker *c, Expr *val, int at, int line, const char *what) {
    if (c->curFunc || !val || mentionsParam(val->type)) return false;
    if (targetDepth(c, val) <= at || (val->kind == EX_NEW && val->u.new_.count)) return false;
    ckError(c, line,
            "A reference may not outlive what it points to. What is written here may live "
            "past this function, while the value points at storage that dies when the block "
            "ends. Borrow from a parameter or a global, copy the data (`snapshot()` / `clone()`), "
            "or build it with `new` -- a `new` outlives this function, so it is "
            "allowed to escape.",
            "%s would hold a reference to a local variable that dies first", what);
    return true;
}

/* "a `let` binding" and "the path crosses a read-only reference" are two separate
 * questions: a `var` can hold a read-only reference too, as `fn f(v: ref slice<i32>)` does;
 * a write has to satisfy both. */
/**
 * @brief Tell whether every reference crossed on the way to this place is a `mut ref`.
 *
 * There are only two ways to cross: explicitly through `*p`, or implicitly when `p` in `p.f`
 * / `v[i]` is a reference and the place therefore lands in the storage it points at. The
 * target's own type does not count, so re-pointing a binding stays writable. Mixing the two
 * questions up both rejects `(*cell).next = v` (the field type is a read-only reference) and
 * misses real writes through a reference.
 *
 * @param e        Place expression.
 * @param crossed  Out-parameter: set to true when the storage sits behind a crossed reference.
 * @return         `true` when every crossed reference is a `mut ref`, `false` on a read-only
 *                 one.
 */
bool pathRefsAllMut(Expr *e, bool *crossed) {
    if (crossed) *crossed = false;
    for (Expr *x = e; x; ) {
        if (x->kind == EX_DEREF) {                       /* an explicit crossing */
            Type *ot = x->u.deref.operand->type;
            if (!(ot && ot->kind == TY_REF && ot->mut)) return false;
            if (crossed) *crossed = true;
            x = x->u.deref.operand;
            /* Landed, so this is the storage `p` points at. */
            if (x->type && x->type->kind == TY_REF) return true;
            continue;
        }
        Expr *o = NULL;
        if (x->kind == EX_FIELD)      o = x->u.field.obj;
        else if (x->kind == EX_INDEX) o = x->u.index.obj;
        else if (x->kind == EX_SLICE) o = x->u.slice.obj;
        /* Reached a binding or another shape, so stop here. */
        if (!o) break;
        /* The field lives inside the object `o` points at. */
        if (o->type && o->type->kind == TY_REF) {
            if (!o->type->mut) return false;
            if (crossed) *crossed = true;
            return true;
        }
        x = o;
    }
    return true;
}

/**
 * @brief Tell whether the path to this place crosses or lands on a read-only reference.
 *
 * This is not the same question as `pathRefsAllMut`: the place's own type counts here as well,
 * as in `c.bump()` where `c` is `ref counter`. Both answers are needed because the
 * diagnostics differ in wording.
 *
 * @param e  Place expression.
 * @return   `true` when the place's own type, or any reference on the path, is read-only.
 */
bool pathHasReadonlyRef(Expr *e) {
    for (Expr *x = e; x; ) {
        if (x->type && x->type->kind == TY_REF && !x->type->mut) return true;
        /* An explicit crossing such as `(*p).f`. A dereference's type is the pointee, not a
         * reference type, so the reference's mutability has to be tested on the operand;
         * otherwise `fn g(p: ref node) { (*p).val = 7 }` would compile. */
        if (x->kind == EX_DEREF) {
            Type *ot = x->u.deref.operand->type;
            if (ot && ot->kind == TY_REF && !ot->mut) return true;
            x = x->u.deref.operand;
            /* Landed on a binding, so nothing is crossed here. */
            if (x->type && x->type->kind == TY_REF) return false;
            continue;
        }
        if (x->kind == EX_FIELD) {
            if (x->u.field.representationOf) return true;
            x = x->u.field.obj;
            continue;
        }
        if (x->kind == EX_INDEX) { x = x->u.index.obj; continue; }
        if (x->kind == EX_SLICE) { x = x->u.slice.obj; continue; }
        break;
    }
    return false;
}

/** @brief The view whose elements are projected by a write, if read-only.
 * Replacing an entire view does not access the bytes it refers to. The
 * view itself can be a field or a call result with no binding of its own. */
Expr *pathReadonlyView(Expr *e) {
    for (Expr *x = e; x; ) {
        if (x->kind == EX_FIELD) { x = x->u.field.obj; continue; }
        if (x->kind == EX_SIGN) { x = x->u.sign.operand; continue; }
        if (x->kind != EX_INDEX && x->kind != EX_SLICE) break;
        x = x->kind == EX_INDEX ? x->u.index.obj : x->u.slice.obj;
        Type *v = x && x->type ? ttBase(x->type) : NULL;
        if (v && ttIsViewType(v) && !v->mut) return x;
    }
    return NULL;
}

/**
 * @brief Check that a place may be written.
 *
 * Three causes, each with its own diagnostic: writing `*p` needs a `mut ref`; a path that
 * crosses a read-only reference or a read-only view needs `mut` on the type; reassigning a
 * `let` binding is forbidden outright.
 *
 * @param c     Checker.
 * @param e     Place being written.
 * @param line  Source line for the diagnostic.
 * @param what  Operation being checked, named in the diagnostic.
 * @return      `true` when the write was rejected and reported, `false` when it is allowed.
 */
bool requireMutable(Checker *c, Expr *e, int line, const char *what) {
    /* `*p` needs its own arm because `placeRoot` does not recognise it and returns NULL,
     * which would be taken as writable. Writability comes from the reference's type: only
     * `mut ref` allows `*p = v`. */
    if (e && e->kind == EX_DEREF) {
        Type *ot = e->u.deref.operand->type;
        if (ot && ot->kind == TY_REF && ot->mut) return false;
        ckError(c, line,
                "`*p = v` needs `p` to be `mut ref T`; a `ref T` is a read-only borrow",
                "cannot %s through a read-only reference", what);
        return true;
    }
    /* The question here is whether a write may cross, so what matters is the mutability of
     * every reference on the way: the place's own type may be a read-only reference (`c` in
     * `c.bump()` is `ref counter`), or the path may cross one explicitly (`(*p).f`).
     * `pathHasReadonlyRef` answers both. */
    if (pathHasReadonlyRef(e)) {
        ckError(c, line,
                "`ref T` is a **read-only** borrow; writing through it needs `mut ref T` "
                "in the declaration. Read-only is the default so that a signature says "
                "what it does.",
                "cannot %s through a read-only reference", what);
        return true;
    }
    /* A view is a pair the compiler builds: `data` and `len` for a slice, shape and stride
     * words for a rank-N view. Letting user code write either half would let a view overstate
     * or outlive the storage it names -- exactly the class of bug the depth rules exist to
     * prevent -- so the halves are read-only even through a `mut slice<T>`. `mut` governs the
     * *elements*, not the coordinates. Callers build the view they want instead. */
    if (e && e->kind == EX_FIELD) {
        /* `.len` of a fixed array is rewritten by the checker into a view of the whole array
         * (`a.len` is `a[..].len`), so the generic view diagnostic below would talk about a
         * view the user never wrote. The length of a fixed array is part of its type. */
        Expr *vo = e->u.field.obj;
        if (strcmp(e->u.field.name, "len") == 0 && vo && vo->kind == EX_SLICE && vo->u.slice.obj &&
            vo->u.slice.obj->type && vo->u.slice.obj->type->kind == TY_ARRAY) {
            /* `a.len` on a fixed array was rewritten into `a[..].len`, i.e. a view over the
             * whole array: whole-collection view, but the user never wrote a view. */
            long long lo = -1, hi = -1;
            if (asIntLit(vo->u.slice.lo, &lo) && asIntLit(vo->u.slice.hi, &hi) && lo == 0 &&
                hi == vo->u.slice.obj->type->asize) {
                ckError(c, line,
                        "A fixed array's length is part of its type (`[4]i64`): the compiler"
                        " knows it and nothing can change it. Declare the size you need, or use a"
                        " container (`vector`) when the count varies at run time.",
                        "cannot assign `len` of a fixed array: its length is part of the type");
                return true;
            }
        }
        Type *bt = e->u.field.obj->type;
        while (bt && bt->kind == TY_REF) bt = bt->inner;
        if (bt && ttIsViewType(bt)) {
            ckError(c, line,
                    "a view's coordinates are built by the compiler (`data` and `len` for a "
                    "slice, shape and strides for a rank-N view); writing one would let the "
                    "view name memory it does not own. Build the view you want instead: "
                    "`v[lo..hi]` shrinks a slice, `v.sub(...)` picks a sub-view.",
                    "cannot assign `%s` on a view of type `%s`; take a different view instead",
                    e->u.field.name, typeStr(c, bt));
            return true;
        }
    }
    Sym *root = placeRoot(c, e);
    /* Whether a view's elements can be written depends on whether the view's type carries
     * `mut`. This closes the hole of passing a view by value: in
     * `fn f(v: slice<i32>) { v[0] = 1 }` the parameter is a copy, but the elements belong to
     * the caller. Writing needs `mut slice<i32>` (or `mut ref slice<i32>`) in the signature.
     */
    if (root && root->type && root->type->kind == TY_GENERIC &&
        ttIsViewType(root->type) && !root->type->mut &&
        /* The view's writability governs writes to its elements; assigning the
         * whole view (rebinding it) is not governed by it. */
        !(e->type && ttIsViewType(e->type))) {
        ckError(c, line,
                "a view is read-only unless its type carries `mut`. Writing through a "
                "by-value view would change the caller's data without the signature "
                "saying so.",
                "cannot %s through `%s`: it is a read-only view `%s`",
                what, root->name, typeStr(c, root->type));
        return true;
    }
    Expr *view = pathReadonlyView(e);
    if (view) {
        ckErrorAt(c, line, view->span, "Use a writable view to modify its elements.",
                  "cannot %s through a read-only view of type `%s`", what, typeStr(c, view->type));
        return true;
    }
    if (!root || root->mut || ckMutableSnapshot(c, root)) return false;
    if (root->patternBinding) {
        Expr *base = e;
        while (base->kind == EX_FIELD || base->kind == EX_INDEX)
            base = base->kind == EX_FIELD ? base->u.field.obj : base->u.index.obj;
        if (base->kind == EX_IDENT && base->projectedMember) {
            ckErrorAt(c, line, base->span, "Bind a writable local before changing the value.",
                      "cannot %s through `%s`, a read-only pattern binding", what, base->u.ident.srcName);
            return true;
        }
    }
    if (ttIsError(root->type) && root->type->cause) return true;
    if (e->kind == EX_IDENT) {
        if (root->declConst) {
            ckError(c, line,
                    "`const` is fixed before the program starts, so it has no writer. Use "
                    "`var` for a value you intend to change.",
                    "cannot assign to `%s`, which is a `const`", root->name);
        } else {
            ckErrorAt(c, line, e->span, arenaPrintf(c->arena,
                    "`%s` was declared with `let` on line %d. Use `var` if it needs to change.",
                    root->name, root->line),
                    "cannot assign to `%s`, which is a `let`", root->name);
        }
    } else {
        ckError(c, line,
                "`let` means the value is read-only: no reassignment, no field or element writes. "
                "Use `var` for a value you intend to write through.",
                "cannot %s through `%s`, which is a `let`", what, root->name);
    }
    return true;
}

/**
 * @brief Return a view type's element type.
 *
 * The view protocol is the two members `data` and `len`; a type is recognised as a view by
 * the name `slice` and exactly one type argument.
 *
 * @param t  Type to check.
 * @return   The element type; NULL when `t` is not a single-argument `slice` instance.
 */
Type *viewElemOf(Type *t) {
    if (!t || t->kind != TY_GENERIC || !t->sdef) return NULL;
    if (strcmp(t->sdef->name, "slice") != 0) return NULL;
    if (t->targs.len != 1) return NULL;
    return *(Type **)vecAt(&t->targs, 0);
}

/* Signature checks run at the definition site, so an error such as `fn !=` cannot surface
 * later in the C compiler as "invalid use of void expression". */
/**
 * @brief Check a constructor's signature at the definition site.
 *
 * Only the associated function named `new` of its type is checked. The return type must be
 * the owner itself, or `result<T, E>` whose first type argument is the owner (a fallible
 * constructor); otherwise the error is reported at the definition, even if nothing calls it
 * yet. Any other name (say `fn make`) is an ordinary associated function and may return
 * anything.
 *
 * A **fallible** constructor is the one exception: `result<T, E>` is accepted, because
 * opening a file, parsing text and allocating are all things that can fail, and the caller
 * then has to write `?` -- which is how extC says "this can fail" everywhere else. The error
 * type is the constructor's own choice.
 *
 * @param c  Checker.
 * @param f  Function definition being checked.
 */
void checkCtorSig(Checker *c, FuncDef *f) {
    if (!anIsAssoc(f) || !f->owner || strcmp(f->name, "new") != 0) return;
    Type *ret = f->ret;
    if (ret && (ret->kind == TY_STRUCT || ret->kind == TY_GENERIC) && ret->sdef == f->owner) return;
    /* `result<T, E>`: an enum whose first type argument is the owner. */
    if (ret && ret->kind == TY_ENUM && ret->edef && ret->targs.len >= 1) {
        Type *ok = *(Type **)vecAt(&ret->targs, 0);
        ok = ttBase(ok);
        if (ok && (ok->kind == TY_STRUCT || ok->kind == TY_GENERIC) && ok->sdef == f->owner) return;
    }
    Buf want;
    bufInit(&want, c->arena);
    bufPrintf(&want, "signature must be `fn new(...) -> %s` (or `-> result<%s, E>` for a"
                     " constructor that can fail)", DN(f->owner), DN(f->owner));
    ckErrorAt(c, f->line, f->nameSpan, bufCstr(&want),
            "the constructor `%s::new` must return `%s`", DN(f->owner), DN(f->owner));
}

/**
 * @brief Check an operator method's signature at the definition site.
 *
 * Only the comparison and arithmetic operators of the overloadable set (including `<<` and
 * `>>`) are checked; every other name passes. Exactly two parameters are required, and the
 * first must be a reference to the owner; a comparison must return `bool`, an arithmetic
 * operator must return a value of the owner type, and only `<<` and `>>` may return a
 * reference to it.
 *
 * Checking at the definition makes every use path safe: a `fn !=` with a wrong signature is
 * reported even when nothing calls it, and a generic `a != b` is settled before
 * instantiation, so codegen never receives a `!=` returning `void`.
 *
 * @param c  Checker.
 * @param f  Function definition being checked.
 */
void checkOperatorSig(Checker *c, FuncDef *f) {
    bool cmp   = isCmpOp(f->name);
    bool arith = isArithOp(f->name) || isBitOp(f->name);
    if ((!cmp && !arith) || !f->owner) return;

    const char *ret = cmp ? "bool" : f->owner->name;
    Buf want;
    bufInit(&want, c->arena);
    bufPrintf(&want, "signature must be `fn %s(self: ref T, other: A) -> %s`"
              " (A is any type)", f->name, ret);
    const char *wantS = bufCstr(&want);

    const char *why =
        "`a == b` gets used in `if` / `&&` / `||`, and extC has no implicit truthiness; "
        "`!=` is also derived by negating `==`. "
        "To return something else, use a different method name (`compare` / `diff` etc.) -- those are unrestricted.";
    const char *whyArith =
        "the result of `a + b` stands where `a` stood, so it has to have the same type; "
        "for a mixed operand type (`vec * f64`) write a named method, since extC does not convert implicitly.";

    if (f->params.len != 2) {
        ckErrorAt(c, f->line, f->nameSpan, wantS, "operator `%s` must take exactly 2 parameters", f->name);
        return;
    }
    if (cmp) {
        if (!f->ret || !ttIs(f->ret, "bool")) {
            ckErrorAt(c, f->line, f->nameSpan, why, "operator `%s` must return `bool`", f->name);
            return;
        }
    } else {
        /* The result must be the owner type. An arithmetic operator returns by **value**: the
         * checker fixes `a + b` to the operand type, and the result stands where `a` stood.
         *
         * The stream operators `<<` and `>>` may also return the owner type by **reference**:
         * a stateful stream needs that to chain (`fin >> x >> line`), because the result is
         * then the same object rather than a copy, and the position the first `>>` advanced
         * is where the second one continues reading; a copy would carry its own position and
         * leave the original untouched. Only these two names have the second form. Returning
         * a reference from `a + b` would put a reference where the language says a value
         * stands, and addition does not need it. */
        bool isStream = strcmp(f->name, "<<") == 0 || strcmp(f->name, ">>") == 0;
        Type *rb = f->ret ? ttBase(f->ret) : NULL;
        /* Same holder tolerance as the left operand below: an operator attached to a generic
         * **instance** (`impl slice<u8>`) returns that instance's type, whose `sdef` is the
         * generic declaration and not the holder. */
        bool retOk = rb && !ttIsError(rb) && rb->sdef == f->owner;
        if (!retOk && rb && planBuiltinHolder(f->owner) && f->owner->type)
            retOk = ttEquals(ttViewReadonly(c->tt, rb), ttViewReadonly(c->tt, f->owner->type));
        if (!retOk || (!isStream && f->ret->kind == TY_REF)) {
            ckErrorAt(c, f->line, f->nameSpan,
                    isStream ? "a stream operator may return the stream by value or by"
                               " reference (`-> T` or `-> mut ref T`)"
                             : whyArith,
                    "operator `%s` must return `%s`", f->name, f->owner->name);
            return;
        }
    }
    Param *p0 = *(Param **)vecAt(&f->params, 0);

    if (p0->type->kind != TY_REF) {
        ckErrorAt(c, p0->line, p0->nameSpan, wantS, "`self` of operator `%s` must be a reference", f->name);
        return;
    }
    Type *b0 = ttBase(p0->type);
    /* An operator attached with `impl slice<u8> { fn == ... }` lives in the instance's **holder**
     * declaration, which is not the body of `slice`; the receiver must therefore be compared with
     * the holder's target type instead of with `sdef`. `mut` is a permission and not identity
     * (see `ttViewReadonly`), so a writable view may use the read-only operator. */
    bool recvOk = b0 && !ttIsError(b0) && b0->sdef == f->owner;
    if (!recvOk && b0 && planBuiltinHolder(f->owner) && f->owner->type) {
        Type *want0 = ttViewReadonly(c->tt, f->owner->type);
        Type *got0 = ttViewReadonly(c->tt, b0);
        recvOk = ttEquals(got0, want0);
    }
    if (!recvOk) {
        ckErrorAt(c, f->line, f->nameSpan, wantS,
                "the left operand of operator `%s` must be `%s`", f->name, f->owner->name);
        return;
    }
    /* The right operand may be any type: that is what makes an operator definable more than
     * once on one type (`out << i64` next to `out << f64`), and it is matched on the
     * operand's exact type at every use.
     */
}

/**
 * @brief Check an expression in value position, where reading a reference
 * requires an explicit `*p`. The transfer check runs on the typed MIR.
 *
 * @param c  Checker.
 * @param e  Expression in value position.
 * @return   The value's type; when a reference appears in value position, the pointee type
 *           (the error has been reported by then).
 */
Type *checkValue(Checker *c, Expr *e) {
    Type *t = checkExpr(c, e);
    /* There is no implicit dereference: handing back a reference where a value is wanted is
     * an error, and the diagnostic asks for `*p`. The exceptions are expressions that want a
     * reference in the first place, `ref x` and `alloc<T>(n)` -- dereferencing those would
     * cancel the reference just asked for -- and member selection (`p.field` / `p.method()`),
     * which navigates rather than reading a value. */
    if (t && t->kind == TY_REF && e->kind != EX_REF && e->kind != EX_GENCALL) {
        ckError(c, e->line,
                t->nullable
                  ? "it is a nullable reference (`?ref T`) -- check it first:"
                    " `if p != null { ... *p ... }`"
                  : "write `*p` where the value is needed (`*p + 1`, `let v = *p`, `f(*p)`)",
                "`%s` is a **reference**, not a value -- dereference it first: `*p`",
                typeStr(c, t));
        return t->inner;
    }
    return t;
}

/**
 * @brief Check an expression against an expected type.
 *
 * When the expected type is an option or a result, a bare constructor is completed first;
 * borrowed stream results and references in value positions are rejected.
 *
 * @param c     Checker.
 * @param want  Type the context expects; NULL means any value will do.
 * @param e     Expression to check.
 * @return      The expression's type; when a reference appears in value position, the pointee
 *              type (the error has been reported by then).
 */
Type *checkInto(Checker *c, Type *want, Expr *e) {
    /* An expected type of `option<...>` / `result<...>` also accepts a bare constructor, so
     * `f(some(3))` and `var x: ?i32 = some(3)` both work: the type comes from the context and
     * the full name does not have to be written. */
    if (want) {
        desugarBareCtor(c, e, want);
        if (e->kind == EX_LAMBDA || exprNumberToken(e)) adoptContextType(e, want);
    }
    /* A call may need the context to infer its type arguments (`A` in `dup(3, u8(4))`
     * appears only in the return type). The expected type is installed here and the call takes
     * it before checking its arguments, so the sub-expressions' own checks do not see it. */
    Type *savedExpect = c->expectRet;
    c->expectRet = want;
    /* Forwarding to an explicitly nullable slot does not depend on a
     * non-null proof, even if earlier statements supplied one. */
    Type *got = want && want->kind == TY_REF && want->nullable
              ? ckDeclaredSlot(c, e) : checkExpr(c, e);
    c->expectRet = savedExpect;
    rejectStreamBorrow(c, e);
    /* As in `checkValue`: a reference where none is wanted is an error. */
    if (got && got->kind == TY_REF && (!want || want->kind != TY_REF)) {
        ckError(c, e->line,
                got->nullable ? "it is a nullable reference (`?ref T`) -- check it first:"
                                " `if p != null { ... *p ... }`"
                              : "write `*p` here",
                "`%s` is a **reference**, not a value -- dereference it first: `*p`",
                typeStr(c, got));
        return got->inner;
    }
    return got;
}

/**
 * @brief Check one argument of `print` or `println`; a reference is dereferenced here.
 *
 * Printing a reference can only mean printing the value it points at: exposing the address
 * itself is never what the program means. This is the only remaining value position that keeps
 * automatic dereferencing.
 *
 * @param c  Checker.
 * @param e  Argument expression.
 * @return   The printed value's type; for a reference argument, its pointee type, with the
 *           node marked as needing a dereference.
 */
Type *checkPrintArg(Checker *c, Expr *e) {
    Type *t = checkExpr(c, e);
    if (t && t->kind == TY_REF) {
        return t->inner;
    }
    return t;
}

/**
 * @brief Warn when a `@sharesStorage` binding is copied by value.
 *
 * Such a copy gives one storage a second name: a write through one is visible through the
 * other, and `release` on one leaves the other dangling. Only shapes that read an existing
 * value are reported (`var b = a` / `s.f` / `v[i]`); a freshly constructed value is not, and
 * neither are copies inside the library's own code -- the criterion is where the copy happens,
 * not where the type came from.
 *
 * @param c  Checker, for reporting.
 * @param e  Expression in value position.
 * @param t  Its type.
 */
void warnSharedCopy(Checker *c, Expr *e, Type *t) {
    StructDef *sd;
    if (!e || e->kind == EX_REF || !t) return;
    sd = structOf(ttBase(t));
    if (!sd || !sd->sharesStorage || !isPlace(e)) return;
    /* The library's own code is not reported -- the criterion is **where the copy happens**
     * (`c->ctx->path` is the file currently being checked), not where the type came from: a
     * container type naturally comes from the library, but the `var b = a` that goes wrong is
     * in the user's code. Without this, every compilation shows a run of warnings pointing
     * into stdlib and the real one is buried. */
    if (c->ctx && c->ctx->path && strstr(c->ctx->path, "stdlib")) return;
    /* A freshly constructed value is not a copy: `vector<i32>::new()`, `f()`, `x.m()` and a
     * struct literal all produce a brand-new container that shares no storage with an
     * existing one. Only "read something that already exists" (`var b = a` / `s.f` / `v[i]`)
     * is the copy worth pointing out. */
    if (e->kind != EX_IDENT && e->kind != EX_FIELD && e->kind != EX_INDEX) return;
    ckWarn(c, e->line,
           "Use `a.clone()` for an independent copy (explicitly O(n): one copy plus one new"
           " plate), or `ref a` / `mut ref a` to share it on purpose. Until then the two names"
           " are one storage: writing through one is visible through the other, and"
           " `release` on one leaves the other dangling.",
           "`%s` copies by value but **shares storage**: `var b = a` gives two names to one"
           " plate, not two containers", DN(sd));
}

/**
 * @brief Warn when an existing `@sharesStorage` value is handed over by value.
 *
 * Handing over an existing value makes the caller and this frame share one storage; a value
 * built inside this function body is a move and is not reported. The criterion is where the
 * binding was declared relative to the function's signature line: `sym->line <= curFunc->line`
 * means a parameter (outside this body), anything later was bound inside it; expressions that
 * read something existing (`s.f` / `v[i]`) always count as existing. Returns inside the
 * library's own code are not reported.
 *
 * The hard part is the line between "already existed" and "just built", which differs by one
 * word on the right-hand side:
 *   return v                    // v is a parameter or an outer variable => a **copy** is
 *                               // handed over, and both names share one storage
 *   var v = vector<i32>::new()  // a new value => handing it over is a move; there is no
 *                               // second name, so nothing is reported
 * Division of labour with the binding site: that one covers `var b = a` (a new name for one
 * plate), this one covers `return b` (the struct is copied as the value is handed over).
 * Together they cover every shape where what looks like an assignment is really sharing.
 *
 * @param c  Checker, for reporting.
 * @param e  Returned expression.
 * @param t  Its type.
 */
void warnSharedReturn(Checker *c, Expr *e, Type *t) {
    StructDef *sd;
    if (!e || e->kind == EX_REF || !t) return;
    sd = structOf(ttBase(t));
    if (!sd || !sd->sharesStorage || !isPlace(e)) return;
    if (c->ctx && c->ctx->path && strstr(c->ctx->path, "stdlib")) return;
    if (e->kind == EX_IDENT && c->curFunc) {
        Sym *sym = lookup(c, e->u.ident.name);
        /* Bound inside the function body => a new value; handing it over leaves no second
         * name. */
        if (sym && sym->line > c->curFunc->line) return;
    } else if (e->kind != EX_FIELD && e->kind != EX_INDEX) {
        /*
         * A call result, a literal, `alloc` and the like: none of them is "an existing one".
         */
        return;
    }
    ckWarn(c, e->line,
           "Return it as `ref T` / `mut ref T` (a borrow, no copy), or `return v.clone()` when"
           " the caller really needs its own container. Returning by value copies the value:"
           " the caller and this frame then name one storage.",
           "returning `%s` by value copies a `@sharesStorage` type: the caller gets the same"
           " plate, not its own", DN(sd));
}

/**
 * @brief Tell whether an expression is a stream-operator result that returns a reference.
 *
 * `fin >> x` hands back the same stream object, not a new value; a shift's result type is an
 * integer, so it never matches. It is not a value, and unlike `pickFirst(ref a, ref b)` --
 * where the user wrote `ref` and asked for a reference -- nothing was asked for here: the
 * borrow is the operator's own doing.
 *
 * @param e  Expression to check.
 * @return   `true` when this is a `<<` / `>>` binary operation whose type is a reference.
 */
bool isStreamBorrow(Expr *e) {
    if (!e || e->kind != EX_BIN || !e->u.bin.op) return false;
    const char *op = e->u.bin.op;
    if (op[0] != '<' && op[0] != '>') return false;
    return e->type && e->type->kind == TY_REF;
}

/**
 * @brief Reject keeping the borrowed result of a stream operator.
 *
 * No move took place: the borrow is the operator's own doing, and keeping it would give one
 * reader a second name while neither name sees the position.
 *
 * @param c  Checker.
 * @param e  Initializer, argument or return expression.
 * @return   `true` when it is a stream borrow and an error was reported.
 */
bool rejectStreamBorrow(Checker *c, Expr *e) {
    if (!isStreamBorrow(e)) return false;
    ckError(c, e->line,
            "The stream is not copied: `fin >> x` hands back `fin` itself, so there is"
            " nothing new to keep -- carry on with `fin`.",
            "a stream operator's result is a borrow of the stream, not a value -- it can"
            " only be chained (`fin >> x >> y`)");
    return true;
}

/**
 * @brief Check an expression that may be `e?`.
 *
 * `?` is legal in a few statement positions only; those positions come through this entry,
 * and every other expression is checked in value position.
 *
 * @param c  Checker.
 * @param e  Expression, possibly an EX_TRY node.
 * @return   The payload type when `?` unwrapped one, otherwise the value-position type.
 */
Type *checkMaybeTry(Checker *c, Expr *e) {
    if (e && e->kind == EX_TRY) return checkTryInner(c, e);
    return checkValue(c, e);
}

/**
 * @brief Check `e?` and forward the failure to the enclosing function.
 *
 * The operand must be an `option` or a `result`, and the enclosing function must return the
 * same kind -- for a `result`, with the identical error type. Inside `main`, and only when the
 * operand really carries a payload, the payload is unwrapped directly and a failure traps.
 *
 * @param c  Checker.
 * @param e  The `?` expression.
 * @return   The unwrapped payload type; the error type when the operand or the enclosing
 *           return type does not fit.
 */
Type *checkTryInner(Checker *c, Expr *e) {
    Type *ot = checkExpr(c, e->u.try_.operand);
    if (ttIsError(ot)) return ttError(c->tt);
    Type *ob = ttBase(ot);

    if (ot->kind == TY_REF && ot->nullable) {
        Type *ret = c->curFunc ? c->curFunc->ret : NULL;
        bool entry = c->curFunc && !c->curFunc->owner && !strcmp(c->curFunc->name, "main");
        if (!entry && (!ret || ret->kind != TY_REF || !ret->nullable)) {
            ckError(c, e->line, "Use `!` to trap, or `??` to supply a fallback.",
                    "`?` on a nullable reference requires a nullable reference return type");
            return ttError(c->tt);
        }
        Type *nn = ttRef(c->tt, ot->inner);
        nn->mut = ot->mut;
        e->type = nn;
        return nn;
    }

    /* A failure inside `main` **traps**: there is nothing to hand a failure to -- `main`
     * returns `i32` because C's entry point does -- and a program whose main step failed is
     * over anyway, so the honest thing is to say what went wrong and stop. The rule is
     * deliberately narrow: only `main`. Other functions still have to declare `result` to use
     * `?`, because there a failure has somewhere to go. */
    if (c->curFunc && !c->curFunc->owner && c->curFunc->name &&
        strcmp(c->curFunc->name, "main") == 0 &&
        /* ... and only when the operand really carries a payload: `5?` in `main` has none,
         * and without this guard `vecAt(&ob->targs, 0)` would read an empty vector and take
         * the compiler into a SIGSEGV. The guard lets the ordinary path below report the
         * honest "`?` needs an `option<...>` or `result<...>`" instead.
         */
        (isProtoType(ob, "option", 1) || isProtoType(ob, "result", 2))) {
        Type *payloadM = *(Type **)vecAt(&ob->targs, 0);
        e->type = payloadM;
        return payloadM;
    }

    Type *rt = (c->curFunc && c->curFunc->ret) ? ttBase(c->curFunc->ret) : NULL;
    /* The spelling of the enclosing return type, used in the diagnostic. */
    const char *fw = NULL;

    if (isProtoType(ob, "option", 1)) {
        if (!isProtoType(rt, "option", 1)) {
            fw = "option<...>";
            goto mismatch;
        }
    } else if (isProtoType(ob, "result", 2)) {
        if (!isProtoType(rt, "result", 2)) {
            fw = "result<..., E>";
            goto mismatch;
        }
        /* The error types have to be identical; otherwise forwarding the failure would
         * encode a conversion that does not exist. */
        Type *oe = *(Type **)vecAt(&ob->targs, 1);
        Type *re = *(Type **)vecAt(&rt->targs, 1);
        if (!ttEquals(oe, re)) {
            ckError(c, e->line,
                    "`?` forwards the failure as-is, so it cannot change the error type. "
                    "Use the same `E` in the return type.",
                    "`?` here would change the error type from `%s` to `%s`",
                    typeStr(c, oe), typeStr(c, re));
            return ttError(c->tt);
        }
    } else {
        ckError(c, e->line, "`?` works on the `option` / `result` from the prelude.",
                "`?` needs an `option<...>` or `result<...>`, found `%s`",
                typeStr(c, ot));
        return ttError(c->tt);
    }

    Type *payload = *(Type **)vecAt(&ob->targs, 0);
    e->type = payload;
    return payload;

mismatch:
    ckError(c, e->line,
            "`?` returns the failure from the enclosing function, so the two must be "
            "the same kind.",
            "`?` on `%s` needs the enclosing function to return `%s`, but it returns `%s`",
            typeStr(c, ot), fw,
            c->curFunc && c->curFunc->ret ? typeStr(c, c->curFunc->ret) : "void");
    return ttError(c->tt);
}

/**
 * @brief Depth computed from lexical block depth and the origin chain only, for the
 *        `EXTC_DBG_RHO` cross-check.
 *
 * Two of `targetDepth`'s inputs are deliberately ignored: the arena level of an allocation
 * site (the solver may still change it, so the block depth the site was born in is used
 * instead -- that number is stable and the solver only ever gives a site a longer life) and
 * the depth cached on the node (`targetDepth` writes that one itself, and it can keep a
 * stale value after a binding has been re-pointed).
 *
 * When the two disagree and `pure` is larger, the checker believes the value lives for less
 * time than it really does, so a store can be skipped and its allocation site never promoted.
 *
 * @param c     Checker (scope stack and type table).
 * @param e     Expression to measure.
 * @param hops  Recursion guard for cyclic origin chains (`a = b  b = a` is legal).
 * @param seen  Nodes already visited on this chain.
 * @return      Upper bound on the depth of the references the value may carry.
 */
static int targetDepthPure(Checker *c, Expr *e, int hops, Expr **seen) {
    if (!e) return 0;                 /* nothing to ask about: 0 is the honest answer */
    /* The budget and the cycle guard are fallbacks, and both answer `DEPTH_UNKNOWN` rather
     * than `0`: `0` means "lives the longest" and would point the conservative direction
     * backwards, whereas `DEPTH_UNKNOWN` means "cannot prove this lives long enough", which
     * the comparison side treats as a rejection. */
    if (hops >= 40) { EXTC_DBG_FALLBACK("targetDepthPure: recursion budget (40) exhausted"); return DEPTH_UNKNOWN; }
    for (int i = 0; i < hops; i++)
        if (seen[i] == e) { EXTC_DBG_FALLBACK("targetDepthPure: origin cycle"); return DEPTH_UNKNOWN; }
    seen[hops] = e;

    switch (e->kind) {
    case EX_SPLICE: return targetDepthPure(c, e->u.splice.value, hops + 1, seen);
    case EX_DYN:
        /* payload is copied into the pool, and the pool lives in the place the site names */
        return targetDepthPure(c, e->u.dynv.payload, hops + 1, seen);
    case EX_NEW:
    case EX_GENCALL:
        /* The block the site was born in. `lexicalLevel` is fixed when the node is first
         * checked and does not move afterwards. */
        return anLexicalLevel(e) > 0 ? anLexicalLevel(e) : 0;
    case EX_IDENT: {
        /* Follow the origin to the site it came from: a binding carries no depth of its
         * own, independent of that site. */
        Sym *sy = identBindOf(e);
        /* `!sy` means "this ident was never resolved", which should not happen inside the
         * checker (reaching here means another bug), while "no origin" is **legal**: a
         * parameter's origin is empty and its depth is 0 by construction. */
        if (!sy) {
            /* Optimistic here would claim the value lives as long as a parameter, which is the
             * direction that hides a dangling reference; every other unprovable shape answers
             * `DEPTH_UNKNOWN`, and this one must too. */
            EXTC_DBG_FALLBACK("targetDepthPure: unresolved ident");
            return DEPTH_UNKNOWN;
        }
        if (!sy->origin) return 0;
        return targetDepthPure(c, sy->origin, hops + 1, seen);
    }
    case EX_FIELD: {
        /* Take the depth recorded for the field; fall back to the object when the field
         * has no entry. */
        Sym *root = placeRoot(c, e);
        if (root) {
            for (int i = 0; i < root->nfields; i++)
                if (root->fields[i].name &&
                    strcmp(root->fields[i].name, e->u.field.name) == 0)
                    return root->fields[i].depth;
        }
        return targetDepthPure(c, e->u.field.obj, hops + 1, seen);
    }
    case EX_INDEX:
        return targetDepthPure(c, e->u.index.obj, hops + 1, seen);
    case EX_DEREF:
    case EX_SIGN:
        /* `*p` and `p!` denote the same storage as their operand. */
        return targetDepthPure(c, e->kind == EX_DEREF ? e->u.deref.operand
                                                       : e->u.sign.operand, hops + 1, seen);
    case EX_REF:
        /* A reference created here points into the current block. */
        return anLexicalLevel(e) > 0 ? anLexicalLevel(e) : 0;
    case EX_SLICE:
        /* A view carved out of a place lives as long as that place's block. */
        return targetDepthPure(c, e->u.slice.obj, hops + 1, seen);
    case EX_COALESCE: {
        int a = targetDepthPure(c, e->u.coalesce.main, hops + 1, seen);
        int b = targetDepthPure(c, e->u.coalesce.fallback, hops + 1, seen);
        return maxInt(a, b);
    }
    case EX_BLOCK:
        return targetDepthPure(c, e->u.block_.tail, hops + 1, seen);
    case EX_IF:
        return maxInt(targetDepthPure(c, e->u.if_.thenValue, hops + 1, seen),
                      targetDepthPure(c, e->u.if_.elseValue, hops + 1, seen));
    case EX_MATCH: {
        int a = targetDepthPure(c, e->u.match_.scrutinee, hops + 1, seen);
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av) a = maxInt(a, targetDepthPure(c, av, hops + 1, seen));
        }
        return a;
    }
    case EX_STRUCTLIT: {
        int d = 0;
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            d = maxInt(d, targetDepthPure(c, (*(FieldInit **)vecAt(&e->u.lit.inits, i))->value,
                                           hops + 1, seen));
        return d;
    }
    /*
     * A lambda's value is its environment: the field values are the reads that happen here;
     * the body belongs to the generated `call` method and is analysed there.
     */
    case EX_LAMBDA: {
        int d = 0;
        for (size_t i = 0; i < e->u.lambda.inits.len; i++)
            d = maxInt(d, targetDepthPure(c, (*(FieldInit **)vecAt(&e->u.lambda.inits, i))->value,
                                           hops + 1, seen));
        return d;
    }
    case EX_ARRAYLIT: {
        int d = 0;
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            d = maxInt(d, targetDepthPure(c, *(Expr **)vecAt(&e->u.arraylit.elems, i),
                                           hops + 1, seen));
        return d;
    }
    case EX_ENUMVAL: {
        int d = 0;
        for (size_t i = 0; i < e->u.enumval.args.len; i++)
            d = maxInt(d, targetDepthPure(c, *(Expr **)vecAt(&e->u.enumval.args, i),
                                           hops + 1, seen));
        return d;
    }
    case EX_CALL:
    case EX_ASSOC: {
        /* A call can only return a reference that came from an argument or from static
         * storage, so the deepest argument bounds the result. */
        Vec *args = e->kind == EX_CALL ? &e->u.call.args : &e->u.assoc.args;
        int d = 0;
        for (size_t i = 0; i < args->len; i++)
            d = maxInt(d, targetDepthPure(c, *(Expr **)vecAt(args, i), hops + 1, seen));
        return d;
    }
    case EX_METHOD: {
        int d = targetDepthPure(c, e->u.method.recv, hops + 1, seen);
        for (size_t i = 0; i < e->u.method.args.len; i++)
            d = maxInt(d, targetDepthPure(c, *(Expr **)vecAt(&e->u.method.args, i),
                                           hops + 1, seen));
        return d;
    }
    /* `?` and a conversion pass the operand's references through; an operator can only
     * carry what its operands carry. This arm feeds the cross-check oracle and the
     * data-flow facts, so all of these shapes have to answer.
     */
    case EX_TRY:   return targetDepthPure(c, e->u.try_.operand, hops + 1, seen);
    case EX_CONV:  return targetDepthPure(c, e->u.conv.operand, hops + 1, seen);
    case EX_UN:    return targetDepthPure(c, e->u.un.operand, hops + 1, seen);
    case EX_EXT: return targetDepthPure(c, e->u.ext_.call, hops + 1, seen);   /* `ext f(x)`: a spawned call */
    case EX_BIN: {
        int a = targetDepthPure(c, e->u.bin.left, hops + 1, seen);
        int b = targetDepthPure(c, e->u.bin.right, hops + 1, seen);
        return a > b ? a : b;
    }
    default:
        /* Scalars, string literals, `null`, `true`/`false`: nothing to point at. */
        return 0;
    }
}
