/* ============================================================================
 * check_threads.c -- the checker half of generic concurrency.
 *
 * The classic path checks lexical task lifetime, read-only lending and
 * message ownership here. In MIR, execution.c checks worker effects and
 * exclusive loans over backing storage. A snapshot may travel by explicit
 * handoff while the shared cell itself remains a synchronized handle.
 *
 * The shared-read half of the design (`shared<T>` / `snapshot<T>`, snapshot publication) lives here
 * too: it is the same protocol arrangement, and the safety question it answers -- what may be
 * copied into a snapshot's own storage -- is the channel rule applied again.
 *
 * The marker types `task<T>` and `chan<T>` are declared in the prelude (`stdlib/prelude.extc`),
 * exactly like `domain`: the shape is a contract, and the operations on it are *synthesized*
 * here (once per program) rather than written as library functions. A synthesized method is
 * indistinguishable from a declared one for every later pass, so `t.join()` and `c.send(v)` are
 * ordinary method calls -- method resolution, arity checks, substitution and diagnostics all
 * come for free -- while code generation recognises the method by the protocol number recorded
 * on it (see `planSetTaskProto` / `planSetChanProto`). That is the same arrangement the coroutine
 * protocol uses (`coroSetup`), which is what keeps the two special objects from growing a second
 * mechanism each.
 * ========================================================================== */

#include "check_internal.h"
#include "plan.h"          /* synthesized protocol numbers: planSetTaskProto / planSetChanProto */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ helpers ---- */

/**
 * @brief Build a `TY_PARAM` type naming one of the marker's own type parameters.
 *
 * Substitution matches on the parameter *name* (`ttSubstitute` compares `param`), so the
 * synthesized signatures have to spell `T` exactly as the prelude declaration does.
 *
 * @param c     Checker; owns the arena the node comes from.
 * @param name  The type parameter's name.
 * @return      The parameter type.
 */
static Type *ckParamType(Checker *c, const char *name) {
    Type *t = arenaAllocZero(c->arena, sizeof *t);
    t->kind = TY_PARAM;
    t->name = name;
    t->param = name;
    vecInit(&t->targs, c->arena, sizeof(Type *));
    return t;
}

/**
 * @brief Build the instance `sd<arg>`.
 *
 * @param c    Checker.
 * @param sd   The generic struct.
 * @param arg  Its single type argument.
 * @return     The interned instance.
 */
static Type *ckInstance(Checker *c, StructDef *sd, Type *arg) {
    Vec args;
    vecInit(&args, c->arena, sizeof(Type *));
    *(Type **)vecPush(&args) = arg;
    return ttGeneric(c->tt, sd, &args);
}

/**
 * @brief Build `ref inner` (or `mut ref inner`).
 *
 * @param c      Checker.
 * @param inner  Referenced type.
 * @param mut    True for a writable reference.
 * @return       The reference type.
 */
static Type *ckRefType(Checker *c, Type *inner, bool mut) {
    Type *t = arenaAllocZero(c->arena, sizeof *t);
    t->kind = TY_REF;
    t->inner = inner;
    t->mut = mut;
    vecInit(&t->targs, c->arena, sizeof(Type *));
    return t;
}

/**
 * @brief Build a parameter node for a synthesized method.
 *
 * @param c     Checker.
 * @param name  Source name (also the emitted name).
 * @param type  Parameter type.
 * @param line  Source line the parameter is attributed to.
 * @return      The parameter.
 */
static Param *ckParam(Checker *c, const char *name, Type *type, int line) {
    return paramNew(c->arena, name, type, line);
}

/**
 * @brief Start a synthesized method: owner, name, return type and an empty parameter list.
 *
 * The caller appends parameters and installs the result in `owner->methods`. Nothing is filled in
 * that a later pass requires to be present: signature resolution runs over these like any other
 * method (`resolveSignature`), which is exactly the point.
 *
 * @param c      Checker.
 * @param owner  Struct the method attaches to.
 * @param name   Method name.
 * @param ret    Return type; NULL means `void`.
 * @param line   Source line to attribute.
 * @return       The method.
 */
static FuncDef *ckMethod(Checker *c, StructDef *owner, const char *name, Type *ret, int line) {
    FuncDef *pm = arenaAllocZero(c->arena, sizeof *pm);
    pm->name = name;
    pm->owner = owner;
    pm->line = line;
    pm->ret = ret;
    vecInit(&pm->params, c->arena, sizeof(Param *));
    vecInit(&pm->typeParams, c->arena, sizeof(const char *));
    return pm;
}

/**
 * @brief Build `option<elem>` from the prelude declaration.
 *
 * @param c     Checker.
 * @param elem  Payload type.
 * @return      The enum instance; `ttError` when the prelude is broken (the missing `option` is
 *              reported elsewhere, at the first use).
 */
Type *ckOptionOf(Checker *c, Type *elem) {
    Type *base = ttFromName(c->tt, "option");
    if (!base || base->kind != TY_ENUM || !base->edef) return ttError(c->tt);
    Vec args;
    vecInit(&args, c->arena, sizeof(Type *));
    *(Type **)vecPush(&args) = elem;
    return ttEnumGeneric(c->tt, base->edef, &args);
}

/* ------------------------------------------------------------- the protocol ---- */

/**
 * @brief Synthesize the `task`/`chan` method sets once per program.
 *
 * Called from `checkModule` after every struct has been interned (the markers have to resolve by
 * name) and before any body is checked (a call site has to find the methods). Guarded on
 * `c->taskDef`, so a second call is a no-op; there is only one program-wide marker, unlike the
 * per-function coroutine protocol.
 *
 * The protocol, and why each parameter has the shape it has:
 *
 *   task<T>::join(self: ref task<T>) -> T        -- read the finished result; idempotent
 *   chan<T>::withCap(capacity: i64) -> chan<T>   -- the constructor; no `self` (associated call)
 *   chan<T>::send(self: mut ref chan<T>, v: T) -> bool   -- false means the channel is closed
 *   chan<T>::recv(self: mut ref chan<T>) -> option<T>    -- blocks; none = closed and empty
 *   chan<T>::tryRecv(self: mut ref chan<T>) -> option<T> -- never blocks
 *   chan<T>::close(self: mut ref chan<T>)                -- no more sends; receivers drain
 *   chan<T>::fd(self: ref chan<T>) -> i64                -- the handle a `coro::loop` waits on
 *
 * `join` takes `self: ref` rather than consuming the handle: a reference is what the method
 * syntax can express on a `let` binding, and an idempotent join is the friendlier rule -- a
 * second join returns the same finished value instead of being a use-after-move. `send`/`recv`
 * take `mut ref` because they change the channel's state and the binding has to be `var`.
 *
 * @param c  Checker.
 */
void ckThreadsSetup(Checker *c) {
    if (c->taskDef && c->taskDef->methods.len > 0) return;
    Type *unitT = ttFromName(c->tt, "unit");
    Type *taskT = ttFromName(c->tt, "task");
    Type *chanT = ttFromName(c->tt, "chan");
    Type *cellT = ttFromName(c->tt, "shared");
    Type *snapT = ttFromName(c->tt, "snapshot");
    bool ok = unitT && unitT->kind == TY_STRUCT && unitT->sdef &&
              taskT && taskT->kind == TY_STRUCT && taskT->sdef &&
              chanT && chanT->kind == TY_STRUCT && chanT->sdef &&
              cellT && cellT->kind == TY_STRUCT && cellT->sdef &&
              snapT && snapT->kind == TY_STRUCT && snapT->sdef;
    if (!ok) {
        ckError(c, 1,
                "The marker types are part of the language contract, the same way `domain` is: their"
                " shape lives in stdlib/prelude.extc and their methods are synthesized by the"
                " compiler.",
                "the prelude (stdlib/prelude.extc) must declare `task<T>`, `chan<T>`, `shared<T>`"
                " and `snapshot<T>`");
        return;
    }
    c->tUnit   = unitT;
    c->taskDef = taskT->sdef;
    c->chanDef = chanT->sdef;
    c->cellDef = cellT->sdef;
    c->snapDef = snapT->sdef;
    /* Types are interned in one table for the whole program, so the *second* module checked finds
     * the same `task` struct the first one already gave a protocol to; the methods are the one
     * thing that must not be pushed twice. */
    if (c->taskDef->methods.len > 0) return;

    const char *pn = c->taskDef->typeParams.len > 0
        ? *(const char **)vecAt(&c->taskDef->typeParams, 0) : "T";
    Type *tp      = ckParamType(c, pn);
    Type *taskIns = ckInstance(c, c->taskDef, tp);
    Type *chanIns = ckInstance(c, c->chanDef, tp);
    Type *tbool   = ttFromName(c->tt, "bool");
    Type *ti64    = ttFromName(c->tt, "i64");

    /* `task<T>::join` */
    {
        int line = c->taskDef->line;
        FuncDef *pm = ckMethod(c, c->taskDef, "join", tp, line);
        planSetTaskProto(pm, 1);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", ckRefType(c, taskIns, false), line);
        *(FuncDef **)vecPush(&c->taskDef->methods) = pm;
    }
    /* `chan<T>` protocol. Every method is recognized by its own number, so a renamed method cannot
     * silently turn into another operation. */
    {
        int line = c->chanDef->line;
        Type *mutc = ckRefType(c, chanIns, true);
        Type *ro   = ckRefType(c, chanIns, false);
        Type *opto = ckOptionOf(c, tp);

        FuncDef *pm = ckMethod(c, c->chanDef, "withCap", chanIns, line);
        planSetChanProto(pm, 1);
        *(Param **)vecPush(&pm->params) = ckParam(c, "capacity", ti64, line);
        *(FuncDef **)vecPush(&c->chanDef->methods) = pm;

        pm = ckMethod(c, c->chanDef, "send", tbool, line);
        planSetChanProto(pm, 2);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", mutc, line);
        *(Param **)vecPush(&pm->params) = ckParam(c, "v", tp, line);
        *(FuncDef **)vecPush(&c->chanDef->methods) = pm;

        pm = ckMethod(c, c->chanDef, "recv", opto, line);
        planSetChanProto(pm, 3);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", mutc, line);
        *(FuncDef **)vecPush(&c->chanDef->methods) = pm;

        pm = ckMethod(c, c->chanDef, "tryRecv", opto, line);
        planSetChanProto(pm, 4);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", mutc, line);
        *(FuncDef **)vecPush(&c->chanDef->methods) = pm;

        pm = ckMethod(c, c->chanDef, "close", NULL, line);
        planSetChanProto(pm, 5);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", mutc, line);
        *(FuncDef **)vecPush(&c->chanDef->methods) = pm;

        pm = ckMethod(c, c->chanDef, "fd", ti64, line);
        planSetChanProto(pm, 6);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", ro, line);
        *(FuncDef **)vecPush(&c->chanDef->methods) = pm;
    }
    /* `shared<T>` / `snapshot<T>`: the shared-read half. The protocol is
     *
     *   shared<T>::new() -> shared<T>                            -- the one constructor; associated call
     *   shared<T>::publish(self: mut ref shared<T>, v: slice<T>) -- copy n elements in, swap, release
     *   shared<T>::snapshot(self: ref shared<T>) -> snapshot<T>      -- take the current one, count a reader
     *   shared<T>::generation(self: ref shared<T>) -> i64        -- how many publishes so far
     *   snapshot<T>::len(self: ref snapshot<T>) -> i64
     *   snapshot<T>::at(self: ref snapshot<T>, i: i64) -> T
     *   snapshot<T>::release(self: mut ref snapshot<T>)              -- leave early; clears the handle
     *   snapshot<T>::clone(self: ref snapshot<T>) -> snapshot<T>     -- a second owner of one view
     *
     * `snapshot` takes the cell by `ref`: the reader does not change the cell, it only counts
     * itself on the snapshot the cell currently holds. `release` takes `mut ref` because it
     * gives the count back and writes NULL over the handle; that is what makes a second release
     * and the block-end release harmless. The handle is `@noCopy` (one owner), so `clone` is the
     * only way to get a second one. The element type is the cell rule applied again: what may be
     * copied in is exactly what may cross a channel (R7). */
    {
        Type *cellIns = ckInstance(c, c->cellDef, tp);
        Type *snapIns = ckInstance(c, c->snapDef, tp);
        Type *mutc    = ckRefType(c, cellIns, true);
        Type *roc     = ckRefType(c, cellIns, false);
        Type *ros     = ckRefType(c, snapIns, false);
        Type *muts    = ckRefType(c, snapIns, true);
        Type *sliceBase = ttFromName(c->tt, "slice");
        Type *sliceT  = (sliceBase && sliceBase->sdef) ? ckInstance(c, sliceBase->sdef, tp) : tp;
        int line      = c->cellDef->line;

        FuncDef *pm = ckMethod(c, c->cellDef, "new", cellIns, line);
        planSetCellProto(pm, 1);
        *(FuncDef **)vecPush(&c->cellDef->methods) = pm;

        pm = ckMethod(c, c->cellDef, "publish", NULL, line);
        planSetCellProto(pm, 2);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", mutc, line);
        *(Param **)vecPush(&pm->params) = ckParam(c, "v", sliceT, line);
        *(FuncDef **)vecPush(&c->cellDef->methods) = pm;

        pm = ckMethod(c, c->cellDef, "snapshot", snapIns, line);
        planSetCellProto(pm, 3);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", roc, line);
        *(FuncDef **)vecPush(&c->cellDef->methods) = pm;

        pm = ckMethod(c, c->cellDef, "generation", ti64, line);
        planSetCellProto(pm, 4);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", roc, line);
        *(FuncDef **)vecPush(&c->cellDef->methods) = pm;

        if (c->ctx->mirTransfers) {
            pm = ckMethod(c, c->cellDef, "read", tp, line);
            planSetCellProto(pm, 5);
            *(Param **)vecPush(&pm->params) = ckParam(c, "self", roc, line);
            *(Param **)vecPush(&pm->params) = ckParam(c, "i", ti64, line);
            *(FuncDef **)vecPush(&c->cellDef->methods) = pm;

            pm = ckMethod(c, c->cellDef, "adopt", NULL, line);
            planSetCellProto(pm, 6);
            *(Param **)vecPush(&pm->params) = ckParam(c, "self", mutc, line);
            *(Param **)vecPush(&pm->params) = ckParam(c, "version", snapIns, line);
            *(FuncDef **)vecPush(&c->cellDef->methods) = pm;
        }

        pm = ckMethod(c, c->snapDef, "len", ti64, line);
        planSetSnapProto(pm, 1);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", ros, line);
        *(FuncDef **)vecPush(&c->snapDef->methods) = pm;

        pm = ckMethod(c, c->snapDef, "at", tp, line);
        planSetSnapProto(pm, 2);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", ros, line);
        *(Param **)vecPush(&pm->params) = ckParam(c, "i", ti64, line);
        *(FuncDef **)vecPush(&c->snapDef->methods) = pm;

        pm = ckMethod(c, c->snapDef, "release", NULL, line);
        planSetSnapProto(pm, 3);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", muts, line);
        *(FuncDef **)vecPush(&c->snapDef->methods) = pm;

        pm = ckMethod(c, c->snapDef, "clone", snapIns, line);
        planSetSnapProto(pm, 4);
        *(Param **)vecPush(&pm->params) = ckParam(c, "self", ros, line);
        *(FuncDef **)vecPush(&c->snapDef->methods) = pm;
    }
}

/**
 * @brief Build `task<elem>` for a `spawn` call.
 *
 * @param c     Checker.
 * @param elem  The callee's return type; NULL means the call returns nothing and `unit` is used.
 * @return      The interned `task<elem>`.
 */
Type *ckTaskType(Checker *c, Type *elem) {
    if (!c->taskDef) return ttError(c->tt);
    return ckInstance(c, c->taskDef, elem ? elem : c->tUnit);
}

/* -------------------------------------------------------- what may be sent ---- */

#define CK_TRANSFER_DEPTH 8     /* structural recursion cap: a deeper type is refused, not overflowed */

static bool ckTransferableAt(Checker *c, Type *t, int depth, bool allowView);

/**
 * @brief Tell whether every field of a struct instance may cross a thread boundary.
 *
 * Fields are read through the instance's substitution: `block<T>` is judged by its `T`, not by the
 * parameter name in the declaration.
 *
 * @param c      Checker.
 * @param sd     The struct.
 * @param targs  The instance's type arguments, or NULL for a non-generic struct.
 * @param depth  Recursion depth.
 * @param allowView  Judge a view as transferable (a task's result may be one: the storage it
 *                   names is either frozen parent memory or memory the task's arena owns, and
 *                   that arena merges into the parent at join).
 * @return       True when every field is transferable.
 */
static bool ckFieldsTransferable(Checker *c, StructDef *sd, Vec *targs, int depth, bool allowView) {
    for (size_t i = 0; i < sd->fields.len; i++) {
        FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
        Type *ft = fd->type;
        if (!ft) continue;
        if (targs && sd->typeParams.len > 0)
            ft = ttSubstitute(c->tt, ft, &sd->typeParams, targs);
        if (!ckTransferableAt(c, ft, depth + 1, allowView)) return false;
    }
    return true;
}

/**
 * @brief Tell whether an `@owning` struct's fields may travel to another thread.
 *
 * The struct promises that every pointer it carries points into storage the value owns, so a
 * **view** field is not refused the way a borrowed view is: the receiver gets the extent along
 * with the handle. What still has to hold is that the extent's **element** type may travel --
 * that is what the receiver reads and drops -- and that every other field obeys the ordinary
 * rule (a `ref` field still refuses: nothing promises its target came along).
 *
 * `option` is transparent here: `?mut slice<u8>` (what an inline-or-heap string carries) is
 * "maybe a view into the owned extent", so the payload is judged, exactly as a bare view is.
 *
 * @param c      Checker.
 * @param sd     The owning struct.
 * @param targs  The instance's type arguments, or NULL for a non-generic struct.
 * @param depth  Recursion depth.
 * @return       True when the value may be handed to another thread.
 */
static bool ckOwnedFieldsTransferable(Checker *c, StructDef *sd, Vec *targs, int depth) {
    for (size_t i = 0; i < sd->fields.len; i++) {
        FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
        Type *ft = fd->type;
        if (!ft) continue;
        if (targs && sd->typeParams.len > 0)
            ft = ttSubstitute(c->tt, ft, &sd->typeParams, targs);
        while (isProtoType(ft, "option", 1) && ft->targs.len == 1)
            ft = *(Type **)vecAt(&ft->targs, 0);
        if (ttIsViewType(ft)) {
            Type *elem = ft->targs.len > 0 ? *(Type **)vecAt(&ft->targs, 0) : NULL;
            if (!ckTransferableAt(c, elem, depth + 1, false)) return false;
            continue;
        }
        if (!ckTransferableAt(c, ft, depth + 1, false)) return false;
    }
    return true;
}

/**
 * @brief The structural rule behind `ckTransferable` (recursion with a cap).
 *
 * @param c      Checker.
 * @param t      Type to judge.
 * @param depth  Recursion depth.
 * @param allowView  Judge a view as transferable.
 * @return       True when a copy of a value of this type may cross a thread boundary.
 */
static bool ckTransferableAt(Checker *c, Type *t, int depth, bool allowView) {
    if (!t) return true;
    if (depth > CK_TRANSFER_DEPTH) return false;
    switch (t->kind) {
    /* Not decided here: a type parameter is judged once per instantiation, and the rules are
     * re-checked at the annotation that names the concrete type. Being permissive now cannot make
     * a concrete program unsound -- every concrete `chan<X>` is validated when it is written. */
    case TY_UNRESOLVED:
    case TY_PARAM:
    case TY_ERROR:
    case TY_ANY:
    case TY_VOID:
    case TY_BUILTIN:
        return true;
    case TY_VALUE: case TY_NEVER:
    case TY_REF:
    case TY_FN:
    case TY_DYN:
        return false;
    case TY_ARRAY:
        return ckTransferableAt(c, t->inner, depth + 1, allowView);
    case TY_ENUM: {
        TypeDef *ed = t->edef;
        if (!ed) return false;
        for (size_t i = 0; i < ed->variants.len; i++) {
            Variant *v = *(Variant **)vecAt(&ed->variants, i);
            for (size_t k = 0; k < v->types.len; k++) {
                Type *pt = *(Type **)vecAt(&v->types, k);
                if (!pt) continue;
                if (t->targs.len > 0)
                    pt = ttSubstitute(c->tt, pt, &ed->typeParams, &t->targs);
                if (!ckTransferableAt(c, pt, depth + 1, allowView)) return false;
            }
        }
        return true;
    }
    case TY_STRUCT:
    case TY_GENERIC: {
        Type *g = t;
        /* A view is a window into someone else's storage: the pointer would stay valid in the
         * sender's arena and meaningless -- or worse, still writable -- in the receiver's. */
        if (ttIsViewType(g)) return allowView;
        StructDef *sd = g->sdef;
        if (!sd) return false;
        if (sd == c->taskDef) return false;      /* a handle names one nursery; it does not travel */
        if (sd == c->chanDef) return true;       /* the one shareable handle: internally synchronized */
        if (sd == c->cellDef) return true;       /* sharing the cell is what a snapshot is for */
        if (sd == c->snapDef) return false;      /* one reader's handle: a copy would release twice */
        /* A coroutine handle (or a coroutine frame) is a resumable control flow; it has no meaning
         * on another thread in v1. */
        if (sd->name && strcmp(sd->name, "coroutine") == 0) return false;
        if (planCoroOf(sd)) return false;
        Vec *targs = g->targs.len > 0 ? &g->targs : NULL;
        /* An `@owning` value keeps every pointer inside storage it owns and hands that storage
         * back in its own drop, so moving it to another thread moves the storage too. `@buffer`
         * is the same promise stated for the `new T[n]` family (its views cover the owned
         * extent), so it takes the same path. */
        if (sd->owning || sd->buffer) return ckOwnedFieldsTransferable(c, sd, targs, depth);
        return ckFieldsTransferable(c, sd, targs, depth, allowView);
    }
    }
    return false;
}

/**
 * @brief Tell whether a value of this type can cross a thread boundary (R7).
 *
 * The rule is ownership, stated structurally: scalars and enums whose payloads are scalars are
 * fine; arrays are judged by their element; a struct is judged field by field through its
 * substitution; anything that *points* -- `ref`, a view, a function value, a dynamic value, a task
 * handle, a coroutine -- is refused. A value the receiver can use without anything of the sender
 * staying alive is exactly what this admits, and nothing else.
 *
 * @param c  Checker.
 * @param t  The type to ask about.
 * @return   true when a value of this type may be handed to another thread.
 */
bool ckTransferable(Checker *c, Type *t) {
    return ckTransferableAt(c, t, 0, false);
}

/* ------------------------------------------------- written type annotations ---- */

static void ckValidateTypeAt(Checker *c, Type *t, int line, int depth);

/**
 * @brief Recursive half of `ckValidateThreadType`.
 *
 * @param c      Checker.
 * @param t      Type to walk.
 * @param line   Source line for diagnostics.
 * @param depth  Recursion depth.
 */
static void ckValidateTypeAt(Checker *c, Type *t, int line, int depth) {
    if (!t || depth > CK_TRANSFER_DEPTH) return;
    switch (t->kind) {
    case TY_REF:
        ckValidateTypeAt(c, t->inner, line, depth + 1);
        return;
    case TY_ARRAY:
        ckValidateTypeAt(c, t->inner, line, depth + 1);
        return;
    case TY_FN:
        for (size_t i = 0; i < t->params.len; i++)
            ckValidateTypeAt(c, *(Type **)vecAt(&t->params, i), line, depth + 1);
        ckValidateTypeAt(c, t->ret, line, depth + 1);
        return;
    case TY_STRUCT:
    case TY_GENERIC: {
        StructDef *sd = t->sdef;
        if (sd == c->taskDef && c->nurseryDepth == 0) {
            ckError(c, line,
                    "A task handle names a running task inside one nursery block. Letting the type"
                    " out -- a parameter, a return type, a field, a variable outside the block --"
                    " would let code join it after the nursery has left, or leave with the task"
                    " still running.",
                    "task handle escapes its nursery");
            return;
        }
        if (sd == c->chanDef && t->targs.len > 0) {
            Type *elem = *(Type **)vecAt(&t->targs, 0);
            if (!ckTransferable(c, elem)) {
                ckError(c, line,
                        "A value handed to another thread has to own everything it points at."
                        " References and views point into the sender's frames, which the receiver"
                        " cannot use -- and must not be able to write.",
                        "`%s` cannot cross a channel", typeStr(c, elem));
            }
        }
        if ((sd == c->cellDef || sd == c->snapDef) && t->targs.len > 0) {
            Type *elem = *(Type **)vecAt(&t->targs, 0);
            if (!ckTransferable(c, elem)) {
                ckError(c, line,
                        "A snapshot copies its elements into storage of its own, so an element"
                        " has to own everything it points at: a reference or a view would point"
                        " into the publisher's frames.",
                        "`%s` cannot be published in a snapshot", typeStr(c, elem));
            } else if (typeHasDrop(c, elem, 0)) {
                /* The snapshot is a byte array: publishing copies the bytes and releasing frees
                 * the array, so a hook would never run -- and a header copied out of the
                 * publisher's slice would name storage that slice still owns. */
                ckError(c, line,
                        "A snapshot stores bytes it frees itself, so it cannot run an element's"
                        " `@drop`: the bytes published would name storage the publisher keeps."
                        " Publish an element with no drop hook, or move an owning value to one"
                        " thread through a channel instead.",
                        "`%s` has a `@drop` and cannot be published in a snapshot",
                        typeStr(c, elem));
            }
        }
        for (size_t i = 0; i < t->targs.len; i++)
            ckValidateTypeAt(c, *(Type **)vecAt(&t->targs, i), line, depth + 1);
        return;
    }
    case TY_ENUM:
        for (size_t i = 0; i < t->targs.len; i++)
            ckValidateTypeAt(c, *(Type **)vecAt(&t->targs, i), line, depth + 1);
        return;
    /* kind-default: only REF/ARRAY (recurse through the pointee), FN (parameters and result) and
     * the struct/enum shapes (handles, channel elements, type arguments) take part in the rules;
     * every other kind is a plain value that carries no type argument a thread rule could read. */
    default:
        return;
    }
}

/**
 * @brief Validate a written type against the thread rules (R7/R8/R9).
 *
 * Called wherever a written type is resolved -- a variable, a parameter, a return type, a global, a
 * struct field, an expression that names a type -- so the rule is stated once instead of per
 * syntax position, and so `let t: task<i64>` outside a nursery is refused for every spelling.
 *
 * @param c     Checker.
 * @param t     The resolved type; NULL is ignored.
 * @param line  Source line for the diagnostic.
 */
void ckValidateThreadType(Checker *c, Type *t, int line) {
    if (!c->taskDef || !t || ttIsError(t)) return;
    ckValidateTypeAt(c, t, line, 0);
}

/* -------------------------------------------------------------- the nursery ---- */

/** @brief The lend stack is a stack: a nursery records its mark and unwinds to it. */
size_t ckLendMark(Checker *c) { return c->lendRestore.len; }

/**
 * @brief Follow a lent value back to the binding its storage lives in (R3).
 *
 * The walk starts with `placeRoot`, the same walk the write checks use, so "the binding the
 * argument came from" means one thing in both places; it then crosses the shapes that only
 * wrap the same storage (a field, an element, a range slice, a `view()` family receiver). The
 * freeze has to follow the **storage**, not the view expression: writing through the container
 * (`v[0] = 1` after `spawn sum(v.view())`) reaches the same bytes the task reads.
 *
 * @param c  Checker.
 * @param e  Expression whose borrowed storage is wanted.
 * @return   The binding the storage hangs on, or NULL when no name reaches it (a call result,
 *           a temporary `new` block, a dereference, or a hop budget of 16).
 */
static Sym *ckLendRoot(Checker *c, Expr *e) {
    for (int hops = 0; e && hops < 16; hops++) {
        Sym *root = placeRoot(c, e);
        if (root) return root;
        switch (e->kind) {
        case EX_SLICE: e = e->u.slice.obj; continue;
        case EX_INDEX: e = e->u.index.obj; continue;
        case EX_FIELD: e = e->u.field.obj; continue;
        case EX_SIGN:  e = e->u.sign.operand; continue;
        case EX_TRY:   e = e->u.try_.operand; continue;
        case EX_METHOD:
            /* The explicit view spellings borrow the receiver's storage (custom containers use
             * the same names; tests/ops/lend_custom.extc is the shape); any other call is treated
             * as returning new storage and has no root to freeze. */
            if (e->u.method.recv && e->u.method.name &&
                (strcmp(e->u.method.name, "view") == 0 ||
                 strcmp(e->u.method.name, "viewMut") == 0 ||
                 strcmp(e->u.method.name, "asSlice") == 0 ||
                 strcmp(e->u.method.name, "asMutSlice") == 0))
                { e = e->u.method.recv; continue; }
            return NULL;
        default: return NULL;
        }
    }
    return NULL;
}

/**
 * @brief Follow a view binding to the storage it was borrowed from (R3).
 *
 * `let s = v.view()` stages the same storage under a second name, and the parent can still write
 * it through the container. Freezing only `s` would leave those bytes writable while the task
 * reads them (tests/threads/neg_lend_view_alias.extc), so the freeze continues from the binding's
 * recorded initializer to the storage root. Every step moves to an earlier expression, so the
 * chain is finite; the depth cap is belt and braces.
 *
 * @param c      Checker.
 * @param e      Expression whose borrowed storage is wanted.
 * @param depth  Recursion depth so far.
 * @return       The storage root, or NULL when no name reaches it.
 */
static Sym *ckLendViewRoot(Checker *c, Expr *e, int depth) {
    Sym *root = ckLendRoot(c, e);
    if (root && root->viewSrc && depth < 8) {
        Sym *outer = ckLendViewRoot(c, root->viewSrc, depth + 1);
        if (outer) return outer;
    }
    return root;
}

/** @brief Freeze one binding for the nursery opened at @p line. */
static void ckLendFreeze(Checker *c, Sym *root, int line) {
    CkLend *l = (CkLend *)vecPush(&c->lendRestore);
    l->root = root;
    l->prevLine = root->lentLine;
    root->lentLine = line;
}

/**
 * @brief Freeze the bindings a read-only lent value is rooted at (R3).
 *
 * A borrow the freeze cannot follow to a binding is refused here: accepting it would hand the
 * task bytes the parent can still write through a name the freeze never saw.
 *
 * @param c      Checker.
 * @param arg    Argument expression, already checked.
 * @param ptype  Callee parameter type; NULL falls back to the argument's own type.
 * @param line   Line of the `spawn`.
 */
void ckLendArg(Checker *c, Expr *arg, Type *ptype, int line) {
    if (!arg) return;
    Type *t = ptype ? ptype : arg->type;
    if (!t) return;
    bool ro = (ttIsViewType(t) && !t->mut) || (t->kind == TY_REF && !t->mut);
    if (!ro) return;
    Sym *root = ckLendViewRoot(c, arg, 0);
    if (!root) {
        ckError(c, arg->line,
                "A read-only borrow handed to a task is frozen until the nursery ends, and the"
                " freeze follows the binding the borrowed storage lives in. This borrow is over"
                " storage no binding names, so the task and the parent could touch the same bytes:"
                " bind the storage first, or hand the task its own copy.",
                "cannot lend a value to a task: the borrowed storage has no binding to freeze");
        return;
    }
    /* Freeze the storage root and, when the argument reaches it through a staged name, that name
     * too: `drop s` while the task reads through `s` stays refused. */
    Sym *named = placeRoot(c, arg);
    ckLendFreeze(c, root, line);
    if (named && named != root) ckLendFreeze(c, named, line);
}

/** @brief Pop the lends recorded inside this nursery, restoring the previous freeze state. */
void ckLendUnwind(Checker *c, size_t mark) {
    while (c->lendRestore.len > mark) {
        CkLend *l = (CkLend *)vecAt(&c->lendRestore, c->lendRestore.len - 1);
        l->root->lentLine = l->prevLine;
        c->lendRestore.len--;
    }
}
/* ------------------------------------------------------- block tasks (spawn { ... }) ---- */

/**
 * @brief What a block task's capture walk needs: the block's own names, and the names it has
 *        already been given.
 */
typedef struct {
    Checker *c;
    Expr    *site;       /* the `spawn { ... }` call, which receives the captures as arguments */
    FuncDef *f;          /* the private function the block became */
    Vec      declared;   /* const char*: names the block itself declares */
    Vec      captured;   /* const char*: names handed over so far, in first-use order */
} CkBlockQ;

/**
 * @brief Tell whether a name is in one of the walk's name tables.
 *
 * @param names  Table of `const char *`.
 * @param n      Name to look for.
 * @return       True when the table holds the name.
 */
static bool ckBlockNamed(Vec *names, const char *n) {
    for (size_t i = 0; i < names->len; i++)
        if (strcmp(*(const char **)vecAt(names, i), n) == 0) return true;
    return false;
}

/**
 * @brief Collect the names a block task's body declares itself.
 *
 * A name declared inside the block is not a capture: it comes into existence on the task's own
 * stack. `match` arm payloads count as declarations for the same reason a `let` does.
 *
 * @param ctx  The `CkBlockQ` owning the tables.
 * @param s    Statement to inspect.
 * @return     True to keep walking; collection never rejects.
 */
static bool ckBlkDeclStmt(void *ctx, Stmt *s) {
    CkBlockQ *q = (CkBlockQ *)ctx;
    if (s->kind == ST_VAR && s->u.var.name) *(const char **)vecPush(&q->declared) = s->u.var.name;
    if (s->kind == ST_MATCH) {
        for (size_t i = 0; i < s->u.match.arms.len; i++) {
            MatchArm *arm = *(MatchArm **)vecAt(&s->u.match.arms, i);
            for (size_t k = 0; k < arm->binds.len; k++)
                *(const char **)vecPush(&q->declared) = *(const char **)vecAt(&arm->binds, k);
        }
    }
    AstVisit v = { NULL, ckBlkDeclStmt, ctx };
    return astWalkStmtChildren(s, &v);
}

static bool ckBlkUseStmt(void *ctx, Stmt *s);
static bool ckBlkUseExpr(void *ctx, Expr *e);

/**
 * @brief Walk a statement's children and hand every expression to `ckBlkUseExpr`.
 *
 * @param ctx  The `CkBlockQ` owning the tables.
 * @param s    Statement to walk.
 * @return     False when a child was refused, which stops the walk.
 */
static bool ckBlkUseStmt(void *ctx, Stmt *s) {
    AstVisit v = { ckBlkUseExpr, ckBlkUseStmt, ctx };
    return astWalkStmtChildren(s, &v);
}

/**
 * @brief Record one name the block task's body reads from its surroundings as a capture.
 *
 * The value is handed over at the spawn site, so it is the ordinary `spawn` argument rules that
 * judge it (R2 at the call, R3's freeze through `ckLendArg`); this walk only decides
 * *what* is captured and refuses the two things that have no value to hand over.
 *
 * @param ctx  The `CkBlockQ` owning the tables.
 * @param e    Expression node to inspect.
 * @return     False when the walk must stop (a diagnostic was reported).
 */
static bool ckBlkUseExpr(void *ctx, Expr *e) {
    CkBlockQ *q = (CkBlockQ *)ctx;
    if (e->kind == EX_LAMBDA) {
        ckError(q->c, e->line,
                "A lambda carries a pointer to the frame it was written in, so handing it to a"
                " task would hand over a stack the task does not own. Call a top-level function"
                " instead, or send the value the lambda would have read.",
                "a task block cannot take a lambda");
        return false;
    }
    if (e->kind == EX_IDENT && e->u.ident.name && !ckBlockNamed(&q->declared, e->u.ident.name)) {
        const char *n = e->u.ident.name;
        Sym *sym = lookup(q->c, n);
        /* An unknown name is the ordinary check's diagnostic ("unknown name"), with a better
         * message than this walk could give; leave it to that pass. */
        if (ckStaticStorage(sym) && (!sym->declConst || sym->mut)) {
            ckError(q->c, e->line,
                    "A task runs on another thread, so a module-level binding is storage shared"
                    " with every thread rather than a value to copy -- that is exactly what the"
                    " concurrency model keeps out of a task body. Pass the value in at the spawn"
                    " site, or send it over a channel.",
                    "a task block cannot use the module-level binding `%s`", n);
            return false;
        }
        if (sym && !ckBlockNamed(&q->captured, n)) {
            *(const char **)vecPush(&q->captured) = n;
            *(Param **)vecPush(&q->f->params) = paramNew(q->c->arena, n, sym->type, q->site->line);
            *(Expr **)vecPush(&q->site->u.call.args) = exprIdent(q->c->arena, n, q->site->line);
        }
    }
    AstVisit v = { ckBlkUseExpr, ckBlkUseStmt, ctx };
    return astWalkExprChildren(e, &v);
}

/**
 * @brief Fill a block task's parameters with the names its block captures.
 *
 * The block was parsed into a private function (`parseSpawnBlock`), which is the reason this can
 * be done at all: the block's body already has a function of its own, so the captures become
 * parameters and the spawn site becomes an ordinary call with arguments. Every rule that judges a
 * `spawn` argument then applies unchanged, and the second body pass checks the block like any
 * other function body.
 *
 * @param c  Checker.
 * @param e  The `spawn { ... }` call expression.
 * @param f  The private function the parser made for that block.
 * @return   True when the capture set was filled in; false after a diagnostic.
 */
bool ckTaskBlockLower(Checker *c, Expr *e, FuncDef *f) {
    if (c->curParams && c->curParams->len > 0) {
        ckError(c, e->line,
                "A generic body is checked once per instantiation and a capture's type can name a"
                " type parameter, so a block task inside one would need its own per-instance"
                " function. The first version keeps block tasks out of generics.",
                "cannot use a `spawn` block inside a generic function");
        return false;
    }
    CkBlockQ q;
    q.c = c;
    q.site = e;
    q.f = f;
    vecInit(&q.declared, c->arena, sizeof(const char *));
    vecInit(&q.captured, c->arena, sizeof(const char *));
    { AstVisit v = { NULL, ckBlkDeclStmt, &q }; astWalkStmtChildren(f->body, &v); }
    bool ok;
    { AstVisit v = { ckBlkUseExpr, ckBlkUseStmt, &q }; ok = astWalkStmtChildren(f->body, &v); }
    if (!ok) return false;
    /* Marked last, so a block whose capture walk stopped early is not checked in the second body
     * pass with half a signature. */
    planSetTaskBlockLowered(f, true);
    return true;
}

/**
 * @brief Check one `nursery { ... }` block.
 *
 * The block is a scope, not a statement with a value: every task spawned in it has finished when
 * the block ends, and a task handle is only allowed to name a local of the block. Two early exits
 * are refused for the same reason the `par` worker refuses them: leaving the block before the
 * tasks are joined would leave threads running while their owner's frames disappear. v1 refuses
 * them conservatively rather than cancelling (cancellation is a later milestone, and a trap is
 * replayed at the nursery's exit, not in the middle).
 *
 * @param c  Checker.
 * @param s  The `ST_NURSERY` statement.
 */
void ckCheckNursery(Checker *c, Stmt *s) {
    if (!s->u.nursery_.body) return;
    if (c->curParams && c->curParams->len > 0) {
        ckError(c, s->line,
                "A generic body is checked once per instantiation and the nursery's contents are"
                " emitted per instance; the first version keeps threads out of generics, the same"
                " way it keeps `par` out.",
                "cannot use `nursery` inside a generic function");
        return;
    }
    if (c->curFunc && planIsCoro(c->curFunc)) {
        ckError(c, s->line,
                "Joining the tasks in the nursery waits, and a coroutine body may not block the loop"
                " it is driven by.",
                "cannot use `nursery` inside a coroutine");
        return;
    }
    int savedLoop = c->nurseryLoopDepth;
    c->nurseryLoopDepth = 0;
    /* The nursery's close merges each task's arena into the frame's home arena, so the frame
     * needs one: this is what makes `__extc_home` exist in the generated function. */
    planSetUsesHome(c->curFunc, true);
    /* R3: a read-only value handed to a task stays frozen until this block ends. The mark is
     * taken before the body, so every lend recorded while checking it is undone on the way
     * out -- including the ones a nested nursery already undid inside. */
    size_t lends = ckLendMark(c);
    c->nurseryDepth++;
    checkStmt(c, s->u.nursery_.body);
    c->nurseryDepth--;
    ckLendUnwind(c, lends);
    c->nurseryLoopDepth = savedLoop;
}

/**
 * @brief Tell whether a task's result may cross back to the parent thread (R7/R9, result side).
 *
 * The rule is `ckTransferable` with one relaxation: a **view** may come back. A task's result
 * that is a view names either memory the parent lent it read-only (frozen for the nursery's
 * lifetime, so still valid) or memory the task's own arena owns (and that arena merges into the
 * parent's at join, so the parent's frame releases it). References are still refused: a `ref`
 * would name a single stack slot whose owner may already be gone, and nothing in the type says
 * which arena holds it.
 *
 * @param c  Checker.
 * @param t  The result type.
 * @return   true when the value may be read by the parent after join.
 */
bool ckTaskResult(Checker *c, Type *t) {
    return ckTransferableAt(c, t, 0, true);
}
