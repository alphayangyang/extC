/* ============================================================================
 * comptime.c -- the checker's half of `@comptime`.
 *
 * `@comptime` is not a subset of extC: it is the same language run at another time, and the only
 * thing special about it is the boundary. A value may leave that world; a reference may not,
 * because the world it points into does not exist yet when the product runs. The design page lives in the
 * docs repository, and this file answers the three static questions
 * that page leaves to the checker:
 *
 *   1. Is the result a **value**? -- numbers, booleans, enums, fixed arrays, and structs of those.
 *      A reference, a view, a runtime handle, or a type that owns storage (it has a `@drop`) is
 *      refused: its bytes are not its value.
 *   2. Is every argument a **constant expression**? -- the evaluator is A3's, shared with array
 *      lengths, so "compile-time known" has one meaning in the language and one implementation.
 *   3. Where are the **call sites**? -- recorded in the plan's site table. Emission runs each
 *      closure once, at build time, and puts the answer into the product as a constant.
 *
 * Inside a `@comptime` function body nothing here applies: the body is build-time code, where a
 * reference, a loop, a heap allocation and a call with run-time arguments are all ordinary. Only
 * the value those bodies hand back crosses the boundary.
 * ========================================================================== */

#include "check_internal.h"
#include "constfold.h"   /* A3: the integer folding evaluator, shared with array lengths */
#include "plan.h"        /* the site table: planCtAddCall / planSetCtSite */

#include <string.h>

/* The type walker follows struct fields, so a recursive struct type would recurse forever. A
 * finite-size value type cannot really be infinite (the language rejects a struct that contains
 * itself), so the cap is a guard against a malformed program, not a rule. */
#define CT_DEPTH_CAP 32

/**
 * @brief Resolve one field's type in an instance of a generic struct.
 *
 * A generic struct's field types are written in terms of its type parameters, so walking the
 * fields of `pair<i64>` has to substitute the arguments first. This is the same rule the value
 * checks use when they ask whether a field holds a reference.
 *
 * @param tt    Type table.
 * @param base  The struct instance being walked, or NULL for the declaration itself.
 * @param sd    The struct declaration.
 * @param fd    The field to resolve.
 * @return      The field's type with the instance's arguments substituted.
 */
static Type *ctFieldType(TypeTable *tt, Type *base, StructDef *sd, FieldDef *fd) {
    if (!fd) return NULL;
    if (base && base->kind == TY_GENERIC && base->sdef == sd &&
        base->targs.len == sd->typeParams.len)
        return ttSubstitute(tt, fd->type, &sd->typeParams, &base->targs);
    return fd->type;
}

/**
 * @brief Report the first place a type fails the build-time value boundary.
 *
 * @param c     The checker, for the diagnostic.
 * @param t     Type to walk; NULL counts as a value.
 * @param line  Source line the diagnostic points at.
 * @param what  What crossed the boundary, for the message (`a comptime result`).
 * @param depth Recursion depth, for the cycle guard.
 * @return      True when the type may cross the boundary.
 */
static bool ctValueTypeAt(Checker *c, Type *t, int line, const char *what, int depth) {
    if (!t || t->kind == TY_ERROR || t->kind == TY_UNRESOLVED) return true;
    if (depth > CT_DEPTH_CAP) return true;
    switch (t->kind) {
    case TY_VOID:
        ckError(c, line,
                "the result is the value that crosses the boundary, so it has to be data; a "
                "function that computes nothing has nothing to hand over.",
                "%s cannot be `unit`", what);
        return false;

    case TY_BUILTIN:
        if (ttIsInteger(t) || ttIsFloat(t)) return true;
        if (t->name && strcmp(t->name, "bool") == 0) return true;
        ckError(c, line,
                "a boundary value is plain data: integers, floats, bools, enums, fixed arrays, "
                "and structs of those.",
                "%s cannot contain `%s`", what, t->name ? t->name : "?");
        return false;

    case TY_REF:
        ckError(c, line,
                "a reference points into storage that exists only while the compiler is running, "
                "so there is nothing in the product for it to point at. Copy the value out.",
                "%s cannot contain a reference", what);
        return false;

    case TY_FN:
    case TY_DYN:
    case TY_ANY:
    case TY_PARAM:
        ckError(c, line,
                "a boundary value is plain data; a function value, a dynamic value, and an "
                "unresolved type parameter have no byte sequence that means the same thing later.",
                "%s cannot contain a value of this kind", what);
        return false;

    case TY_ENUM: {
        /* A plain enum is one C integer and crosses the boundary as its own number. An enum
         * with payloads is a tag plus a union, and the packer would have to know that layout;
         * until it does, only plain enums cross. */
        TypeDef *td = t->edef;
        if (!td) return true;
        for (size_t i = 0; i < td->variants.len; i++) {
            Variant *v = *(Variant **)vecAt(&td->variants, i);
            if (v && v->types.len > 0) {
                ckError(c, line,
                        "Only a plain enum crosses the build-time boundary: an enum with payloads"
                        " is laid out as a tag and a union, and this compiler has no way to write"
                        " that down that does not depend on the layout. Pass the payloads as a"
                        " struct instead.",
                        "%s cannot contain the payload enum `%s`", what, t->name ? t->name : "?");
                return false;
            }
        }
        return true;
    }

    case TY_ARRAY:
        return ctValueTypeAt(c, t->inner, line, what, depth + 1);

    case TY_STRUCT:
    case TY_GENERIC: {
        StructDef *sd = t->sdef ? t->sdef : structOf(t);
        if (!sd) return true;
        if (sd == c->sliceDef || ttIsViewType(t)) {
            ckError(c, line,
                    "a view points into storage the build owned; the product has no such storage. "
                    "Copy the elements out instead.",
                    "%s cannot contain a view", what);
            return false;
        }
        if (sd == c->taskDef || sd == c->chanDef || sd == c->cellDef || sd == c->snapDef) {
            ckError(c, line,
                    "a handle names a live runtime object; its bytes mean nothing to a program "
                    "that has not built that object yet.",
                    "%s cannot contain `%s`: it is a runtime handle, not a value",
                    what, DN(sd));
            return false;
        }
        if (sd->dropHook || sd->valueCopy) {
            ckError(c, line,
                    "a value whose type has a `@drop` owns storage, so copying its bytes would "
                    "duplicate or lose that storage. Hand over the data itself, e.g. the elements of "
                    "a buffer.",
                    "%s cannot contain `%s`: it owns storage", what, DN(sd));
            return false;
        }
        if (sd->owning || sd->buffer || sd->sharesStorage) {
            ckError(c, line,
                    "a value that carries pointers to its own storage cannot be written down as "
                    "bytes; only what it points at can.",
                    "%s cannot contain `%s`: its bytes are not its value", what, DN(sd));
            return false;
        }
        for (size_t i = 0; i < sd->fields.len; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
            if (!ctValueTypeAt(c, ctFieldType(c->tt, t, sd, fd), line, what, depth + 1))
                return false;
        }
        return true;
    }

    /* kind-default: only TY_ERROR reaches this arm, because the guard above answers it; error
     * recovery keeps checking, so answer true and let the error diagnostic stand. */
    default:
        return true;
    }
}

/**
 * @brief Ask whether a type may cross the build-time boundary as a value.
 *
 * @param c     The checker, for the diagnostic.
 * @param t     Type to walk; NULL counts as a value.
 * @param line  Source line the diagnostic points at.
 * @param what  What crossed the boundary (`a comptime result` / `a comptime argument`).
 * @return      True when the type may cross.
 */
bool ckCtValueType(Checker *c, Type *t, int line, const char *what) {
    return ctValueTypeAt(c, t, line, what, 0);
}

/**
 * @brief Check the declaration half of a `@comptime` function.
 *
 * The parser has already refused the annotations that make no sense on one (`@export`,
 * `@module`, `@builtin`, generic, coroutine); what is left is the one property the boundary
 * needs: the function has to hand a value back.
 *
 * @param c  The checker.
 * @param f  The function declaration being checked.
 */
void ckCtFuncDecl(Checker *c, FuncDef *f) {
    if (!f || !f->isComptime) return;
    if (!f->body) {
        ckError(c, f->line,
                "a `@comptime` function runs while the program is built, so its body has to be "
                "part of the source.",
                "a `@comptime` function needs a body");
        return;
    }
    Type *ret = f->ret ? f->ret : ttVoid(c->tt);
    if (ttIsError(ret)) return;
    if (!ckCtValueType(c, ret, f->line, "a comptime result")) return;
}

/**
 * @brief Report a subexpression that is not a compile-time constant.
 *
 * @param c   The checker.
 * @param a   The offending expression.
 * @param why What is wrong with it, for the message.
 */
static void ctArgNotConstant(Checker *c, Expr *a, const char *why) {
    ckError(c, a->line,
            "move the computation into a `@comptime fn` and call it here; a call is materialised "
            "into a constant at build time.",
            "comptime call must have constant arguments: %s", why);
}

/**
 * @brief Walk one argument and decide whether it is a constant expression.
 *
 * The definition is semantic, not a syntax whitelist: literals, enum variants, constants declared
 * in this module or imported, arithmetic and other operators on those, array / struct literals of
 * those, field and index reads of those, and calls to `@comptime` functions (which materialise into
 * constants themselves). A local `let` is not one: it is computed at run time, even when the value
 * could be folded -- the language has no constant propagation, and pretending it does would make
 * the rule depend on an optimizer.
 *
 * @param c     The checker.
 * @param a     The argument expression.
 * @param depth Recursion depth, for the cycle guard.
 * @return      True when `a` is a constant expression.
 */
static bool ctConstExpr(Checker *c, Expr *a, int depth) {
    if (!a) return true;
    if (depth > 64) { ctArgNotConstant(c, a, "this expression is nested too deeply"); return false; }
    switch (a->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_ENUMVAL:
        return true;

    case EX_STR:
        ctArgNotConstant(c, a, "a string literal is a view, and a view cannot cross the boundary");
        return false;

    case EX_IDENT: {
        if (planCallee(a)) {
            ctArgNotConstant(c, a, "a function has no value at build time");
            return false;
        }
        Sym *s = lookup(c, a->u.ident.name);
        if (s && (s->declConst || s->comptimeBind)) return true;
        ctArgNotConstant(c, a, arenaPrintf(c->arena, "`%s` is computed at run time",
                                          a->u.ident.srcName ? a->u.ident.srcName
                                                             : a->u.ident.name));
        return false;
    }

    case EX_BIN:
        return ctConstExpr(c, a->u.bin.left, depth + 1) &&
               ctConstExpr(c, a->u.bin.right, depth + 1);

    case EX_UN:
        return ctConstExpr(c, a->u.un.operand, depth + 1);

    case EX_CONV:
        return ctConstExpr(c, a->u.conv.operand, depth + 1);

    case EX_FIELD:
        return ctConstExpr(c, a->u.field.obj, depth + 1);

    case EX_INDEX:
        return ctConstExpr(c, a->u.index.obj, depth + 1) &&
               ctConstExpr(c, a->u.index.index, depth + 1);

    case EX_ARRAYLIT:
        for (size_t i = 0; i < a->u.arraylit.elems.len; i++) {
            if (!ctConstExpr(c, *(Expr **)vecAt(&a->u.arraylit.elems, i), depth + 1))
                return false;
        }
        return true;

    case EX_STRUCTLIT:
        for (size_t i = 0; i < a->u.lit.inits.len; i++) {
            FieldInit *fi = *(FieldInit **)vecAt(&a->u.lit.inits, i);
            if (fi && !ctConstExpr(c, fi->value, depth + 1)) return false;
        }
        return true;

    case EX_CALL: {
        FuncDef *callee = planCallee(a);
        if (callee && callee->isComptime) return true;
        ctArgNotConstant(c, a, "a call to a function that is not `@comptime` is computed at run time");
        return false;
    }

    default:
        ctArgNotConstant(c, a, "this expression is computed at run time");
        return false;
    }
}

/**
 * @brief Check one `@comptime` call that a `@comptime` function has to materialise.
 *
 * Called only from run-time code (a function body or a module-level initializer). It does three
 * things, in order, and stops at the first failure: the result has to be a value, every argument
 * has to be a value and a constant expression, and the site is recorded so emission can run the
 * closure once and substitute the answer.
 *
 * @param c  The checker.
 * @param e  The call expression (already type checked).
 * @param f  The `@comptime` function being called.
 */
void ckCtCall(Checker *c, Expr *e, FuncDef *f) {
    if (!c || !e || !f || !f->isComptime) return;
    if (c->inComptime) return;   /* build-time code calls with ordinary values */
    Type *ret = f->ret ? f->ret : ttVoid(c->tt);
    if (!ckCtValueType(c, ret, e->line, "a comptime result")) return;
    size_t n = e->u.call.args.len;
    if (n > f->params.len) n = f->params.len;
    for (size_t i = 0; i < n; i++) {
        Param *p  = *(Param **)vecAt(&f->params, i);
        Expr  *a  = *(Expr **)vecAt(&e->u.call.args, i);
        if (!a) continue;
        Type *at = a->type ? a->type : (p ? p->type : NULL);
        if (!ckCtValueType(c, at, a->line, "a comptime argument")) return;
        if (!ctConstExpr(c, a, 0)) return;
    }
    const char *path = (c->ctx && c->ctx->path) ? c->ctx->path : NULL;
    int id = planCtAddCall(f, e, ret, e->line, path);
    if (id >= 0) planSetCtSite(e, id);
}

/**
 * @brief Decide whether a module-level initializer can be evaluated at build time.
 *
 * A `@comptime` binding is a static object in the generated C, so its initializer still has to be a
 * constant in C's sense -- with one extension: a call to a `@comptime` function counts, because that
 * call is replaced by a constant. This predicate is the shape test only; the value boundary and the
 * argument rules are enforced where the call and the binding were checked.
 *
 * @param e  The initializer expression.
 * @return   True when every leaf of the initializer is a constant or a materialised call.
 */
bool ckCtConstInit(Expr *e) {
    if (!e) return true;
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_STR:
    case EX_ENUMVAL:
    case EX_NULL:
        return true;
    case EX_IDENT:
        return planCallee(e) == NULL;   /* a constant name; the checker has resolved it */
    case EX_BIN:
        return ckCtConstInit(e->u.bin.left) && ckCtConstInit(e->u.bin.right);
    case EX_UN:
        return ckCtConstInit(e->u.un.operand);
    case EX_CONV:
        return ckCtConstInit(e->u.conv.operand);
    case EX_FIELD:
        return ckCtConstInit(e->u.field.obj);
    case EX_INDEX:
        return ckCtConstInit(e->u.index.obj) && ckCtConstInit(e->u.index.index);
    case EX_ARRAYLIT:
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            if (!ckCtConstInit(*(Expr **)vecAt(&e->u.arraylit.elems, i))) return false;
        return true;
    case EX_STRUCTLIT:
        for (size_t i = 0; i < e->u.lit.inits.len; i++) {
            FieldInit *fi = *(FieldInit **)vecAt(&e->u.lit.inits, i);
            if (fi && !ckCtConstInit(fi->value)) return false;
        }
        return true;
    case EX_CALL:
        return planCtSite(e) >= 0;
    default:
        return false;
    }
}

/**
 * @brief Check the declared type of one `@comptime` module-level binding.
 *
 * @param c  The checker.
 * @param g  The binding, with its annotation already resolved.
 */
void ckCtGlobal(Checker *c, GlobalDef *g) {
    if (!c || !g || !g->isComptime) return;
    if (!g->ann || ttIsError(g->ann)) return;
    Ctx *saved = c->ctx;
    if (g->ctx) c->ctx = g->ctx;
    (void)ckCtValueType(c, g->ann, g->line, "a comptime binding");
    c->ctx = saved;
}
