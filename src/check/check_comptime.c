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
 *      refused. A nominal read-only byte sequence can instead copy its contents.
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
        if (t->scalarBase || ttIsInteger(t) || ttIsFloat(t)) return true;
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
        /* MIR freezes the active tag and its individual payloads. Never
         * serialize a C union or read an inactive member. */
        TypeDef *td = t->edef;
        if (!td) return true;
        for (size_t i = 0; i < td->variants.len; i++) {
            Variant *v = *(Variant **)vecAt(&td->variants, i);
            if (v && c->ctx->mirTransfers) {
                for (size_t k = 0; k < v->types.len; ++k) {
                    Type *p = *(Type **)vecAt(&v->types, k);
                    if (t->targs.len) p = ttSubstitute(c->tt, p, &td->typeParams, &t->targs);
                    if (!ctValueTypeAt(c, p, line, what, depth + 1)) return false;
                }
            } else if (v && v->types.len > 0) {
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
        if (sd->releaseMethod || sd->copyMethod || sd->cloneMethod) {
            ckError(c, line,
                    "The type defines a copy, clone or release protocol. Copying its bytes can "
                    "duplicate or lose storage. Hand over the data itself, e.g. the elements of "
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
            Type *field = ctFieldType(c->tt, t, sd, fd);
            /* A nominal byte sequence crosses by value. Its host backing
             * store, epoch, mutability and address do not cross with it. */
            if (c->ctx->mirTransfers && sd->derived && sd->fields.len == 1 &&
                field && !field->mut && ttEquals(field, c->tSliceU8)) continue;
            if (!ctValueTypeAt(c, field, line, what, depth + 1))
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
 * @brief Validate one argument or binding initializer at the build-time boundary.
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
 * @param depth Recursion depth, for the argument cycle guard.
 * @param binding Check a module initializer silently. Its caller diagnoses the whole initializer.
 * @return      True when `a` is a constant expression.
 */
static bool ctConstExpr(Checker *c, Expr *a, int depth, bool binding) {
    if (!a) return true;
    if (!binding && depth > 64) { ctArgNotConstant(c, a, "this expression is nested too deeply"); return false; }
    switch (a->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL: return true;
    case EX_ENUMVAL:
        for (size_t i = 0; i < a->u.enumval.args.len; ++i)
            if (!ctConstExpr(c, *(Expr **)vecAt(&a->u.enumval.args, i), depth + 1, binding)) return false;
        return true;

    case EX_NULL:
        if (binding) return true;
        ctArgNotConstant(c, a, "a null reference cannot cross the boundary");
        return false;
    case EX_STR:
        if (binding) return true;
        ctArgNotConstant(c, a, "a string literal is a view, and a view cannot cross the boundary");
        return false;

    case EX_IDENT: {
        if (planCallee(a)) {
            if (!binding) ctArgNotConstant(c, a, "a function has no value at build time");
            return false;
        }
        Sym *s = lookup(c, a->u.ident.name);
        if (s && (s->declConst || s->comptimeBind)) return true;
        if (binding) return s && s->moduleSlot && !s->mut;
        ctArgNotConstant(c, a, arenaPrintf(c->arena, "`%s` is computed at run time",
                                          a->u.ident.srcName ? a->u.ident.srcName
                                                             : a->u.ident.name));
        return false;
    }

    case EX_BIN:
        return ctConstExpr(c, a->u.bin.left, depth + 1, binding) &&
               ctConstExpr(c, a->u.bin.right, depth + 1, binding);

    case EX_UN:
        return ctConstExpr(c, a->u.un.operand, depth + 1, binding);

    case EX_CONV:
        return ctConstExpr(c, a->u.conv.operand, depth + 1, binding);

    case EX_FIELD:
        return ctConstExpr(c, a->u.field.obj, depth + 1, binding);

    case EX_INDEX:
        return ctConstExpr(c, a->u.index.obj, depth + 1, binding) &&
               ctConstExpr(c, a->u.index.index, depth + 1, binding);

    case EX_ARRAYLIT:
        for (size_t i = 0; i < a->u.arraylit.elems.len; i++) {
            if (!ctConstExpr(c, *(Expr **)vecAt(&a->u.arraylit.elems, i), depth + 1, binding))
                return false;
        }
        return true;

    case EX_STRUCTLIT:
        for (size_t i = 0; i < a->u.lit.inits.len; i++) {
            FieldInit *fi = *(FieldInit **)vecAt(&a->u.lit.inits, i);
            if (fi && !ctConstExpr(c, fi->value, depth + 1, binding)) return false;
        }
        return true;

    case EX_SIGN: case EX_ASSOC:
        if (planCtSite(a) >= 0) return true;
        /* A checked conversion has no callable body or hidden effects.
         * Its sole operand still has to meet the enclosing boundary. */
        if (a->kind == EX_ASSOC && planConstruction(a))
            return ctConstExpr(c, *(Expr **)vecAt(&a->u.assoc.args, 0), depth + 1, binding);
        if (!binding) ctArgNotConstant(c, a, "this associated call is computed at run time");
        return false;
    case EX_CALL: {
        if (binding) return planCtSite(a) >= 0;
        FuncDef *callee = planCallee(a);
        if (callee && callee->isComptime) return true;
        ctArgNotConstant(c, a, "a call to a function that is not `@comptime` is computed at run time");
        return false;
    }

    default:
        if (!binding) ctArgNotConstant(c, a, "this expression is computed at run time");
        return false;
    }
}

/** @brief The closed body determines the lexical group. Within one group
 * the checker has already visited siblings left to right, inner call first. */
static const char *requestOrder(Checker *c, const char *path) {
    FuncDef *owner = c->curFunc;
    if (!owner) return NULL;
    Buf key;
    bufInit(&key, c->arena);
    bufPrintf(&key, "1:%s:%010d:%s.%s", path ? path : "", owner->line,
              owner->owner ? owner->owner->name : "", owner->name);
    for (size_t j = 0; j < owner->targs.len; j++)
        bufPrintf(&key, "/%s", ttMangle(c->tt, *(Type **)vecAt(&owner->targs, j)));
    return bufCstr(&key);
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
    Vec *args = e->kind == EX_ASSOC ? &e->u.assoc.args : &e->u.call.args;
    size_t n = args->len;
    if (n > f->params.len) n = f->params.len;
    for (size_t i = 0; i < n; i++) {
        Param *p  = *(Param **)vecAt(&f->params, i);
        Expr  *a  = *(Expr **)vecAt(args, i);
        if (!a) continue;
        Type *at = a->type ? a->type : (p ? p->type : NULL);
        /* The runner owns the literal backing bytes. No caller address
         * crosses the boundary. Bare views are never results. */
        if (c->ctx->mirTransfers && a->kind == EX_STR && p && ttEquals(p->type, c->tSliceU8)) continue;
        if (!ckCtValueType(c, at, a->line, "a comptime argument")) return;
        if (!ctConstExpr(c, a, 0, false)) return;
    }
    ckCtRecord(c, e, f, ret);
}

/** @brief Build-time methods and synthesized operations use the same
 * dependency order, input validation and content cache as ordinary calls. */
void ckCtRecord(Checker *c, Expr *e, FuncDef *f, Type *ret) {
    if (planCtSite(e) >= 0) return;
    const char *path = (c->ctx && c->ctx->path) ? c->ctx->path : NULL;
    int id = planCtAddCall(f, e, ret, e->line, path);
    if (id >= 0) {
        planSetCtSite(e, id);
        if (c->ctx->mirTransfers) planCtSetOrder(id, requestOrder(c, path));
    }
    else ckError(c, e->line, NULL, "cannot record a build-time call");
}

/** @brief Use the argument walk for the leaves of a build-time module binding. */
bool ckCtConstInit(Checker *c, Expr *e) {
    return ctConstExpr(c, e, 0, true);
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

typedef struct {
    Checker *checker;
    unsigned depth;
} LiteralEnv;

/** @brief Reuse the array length folder for arithmetic over declared constants. */
static bool literalName(void *ctx, const Expr *id, CxFoldValue *out, const char **why) {
    LiteralEnv *env = ctx;
    Checker *c = env->checker;
    /* A written generic argument may precede checkExpr. Once resolved,
     * the declaration at the original use wins over the current scope. */
    const char *name = id->u.ident.name;
    GlobalDef *g = planStaticBinding(id).moduleSlot;
    if (!g && !id->type) {
        Sym *s = lookup(c, name);
        if (s) g = s->moduleSlot;
    }
    if (planStaticInteger(g, out)) return true;
    *why = arenaPrintf(c->arena, "%s is not an integer constant", name);
    return false;
}

/** @brief The kind of a generic formal determines the kind of evidence supplied. */
static int formalSort(FuncDef *f, size_t index) {
    for (size_t i = 0; i < f->buildParams.len; i++) {
        CtParam *p = vecAt(&f->buildParams, i);
        if (p->formalIndex == index) return p->kind;
    }
    const char *key = *(const char **)vecAt(&f->typeParams, index);
    for (size_t i = 0; i < f->constParams.len; i++)
        if (!strcmp(key, *(const char **)vecAt(&f->constParams, i))) return CT_I64;
    return CT_TYPE;
}

/** @brief Resolve explicit type and value arguments in their own namespaces. */
Type *ckWrittenArgument(Checker *c, FuncDef *f, size_t index, Type *arg, int line) {
    int sort = formalSort(f, index);
    if (arg->kind != TY_VALUE && sort == CT_TYPE)
        return ttResolve(c->tt, c->ctx, arg, line, c->curParams);
    if (arg->kind == TY_VALUE && sort != CT_TYPE &&
        !strcmp(arg->inner->name, sort == CT_BOOL ? "bool" : "i64"))
        return ttValueArg(c->tt, sort == CT_BOOL ? c->tBool : c->tI64, arg->number);
    ckError(c, line, NULL, "generic argument %zu of %s expects %s", index + 1, f->name,
            sort == CT_TYPE ? "a type" : sort == CT_BOOL ? "a constant bool" : "a constant i64");
    return ttError(c->tt);
}

/** @brief Resolve an integer constant from the shared scalar folder. */
bool ckFoldInteger(Checker *c, Expr *e, int64_t *out, const char **why) {
    LiteralEnv names = {.checker = c};
    CxFoldEnv fold = {.lookup = literalName, .ctx = &names, .arena = c->arena};
    CxFold value = cxFoldExpr(&fold, e);
    if (why) *why = value.why;
    if (value.status != CXF_OK) return false;
    /* The positive magnitude of INT64_MIN is unsigned. Only a literal
     * with its own minus may use the contextual signed endpoint. */
    if (!cxCanWidenTo(&value.value, 64, true) && !literalFits(e, c->tI64)) return false;
    *out = (int64_t)value.value.v;
    return true;
}

/** @brief Follow normal comparison conversions, including a literal that fits
 * the opposite operand. Compare the full word without converting via float. */
static bool integerTest(LiteralEnv *names, Expr *e, bool *out) {
    CxFoldEnv env = {.lookup = literalName, .ctx = names, .arena = names->checker->arena};
    Expr *x = e->u.bin.left, *y = e->u.bin.right;
    CxFold l = cxFoldExpr(&env, x), r = cxFoldExpr(&env, y);
    if (l.status != CXF_OK || r.status != CXF_OK) return false;
    CxFoldValue a = l.value, b = r.value;
    if (!cxCanWidenTo(&a, b.bits, b.isSigned) && !cxCanWidenTo(&b, a.bits, a.isSigned) &&
        !(x->kind == EX_INT && cxLiteralFitsInt(x->u.ival, b.bits, b.isSigned)) &&
        !(y->kind == EX_INT && cxLiteralFitsInt(y->u.ival, a.bits, a.isSigned))) return false;
    bool negA = a.isSigned && (int64_t)a.v < 0;
    bool negB = b.isSigned && (int64_t)b.v < 0;
    bool lt = negA != negB ? negA : a.v < b.v;
    bool eq = negA == negB && a.v == b.v;
    const char *op = e->u.bin.op;
    if (!strcmp(op, "==")) *out = eq;
    else if (!strcmp(op, "!=")) *out = !eq;
    else if (!strcmp(op, "<")) *out = lt;
    else if (!strcmp(op, "<=")) *out = lt || eq;
    else if (!strcmp(op, ">")) *out = !lt && !eq;
    else if (!strcmp(op, ">=")) *out = !lt;
    else return false;
    return true;
}

/** @brief Both operands of a static argument must themselves be constants.
 * Erasing a boolean expression must never erase an unchecked run-time call. */
static bool literalBool(LiteralEnv *env, Expr *e, bool *out) {
    if (!e) return false;
    if (e->kind == EX_BOOL) {
        *out = e->u.bval;
        return true;
    }
    if (e->kind == EX_IDENT && !e->typeArg) {
        Sym *s = lookup(env->checker, e->u.ident.name);
        if (!s || !s->moduleSlot || !s->declConst || env->depth >= 64 ||
            (s->comptimeBind && planCtBinding(s->moduleSlot) >= 0) ||
            s->type != env->checker->tBool) return false;
        env->depth++;
        bool ok = literalBool(env, s->moduleSlot->init, out);
        env->depth--;
        return ok;
    }
    if (e->kind == EX_UN && !strcmp(e->u.un.op, "!")) {
        if (!literalBool(env, e->u.un.operand, out)) return false;
        *out = !*out;
        return true;
    }
    if (e->kind != EX_BIN) return false;
    const char *op = e->u.bin.op;
    bool both = !strcmp(op, "&&"), either = !strcmp(op, "||");
    bool x, y;
    if ((both || either || isEqualityOp(op)) && literalBool(env, e->u.bin.left, &x)) {
        if (!literalBool(env, e->u.bin.right, &y)) return false;
        if (both) *out = x && y;
        else if (either) *out = x || y;
        else *out = (x == y) == !strcmp(op, "==");
        return true;
    }
    return isCmpOp(op) && integerTest(env, e, out);
}

/** @brief Evaluate a closed boolean after substituting static formals. */
bool ckFoldBoolean(Checker *c, Expr *e, bool *out) {
    LiteralEnv names = {.checker = c};
    return literalBool(&names, e, out);
}

/** @brief Preserve a type as an identity when forwarding it to an erased
 * formal. A nested call is resolved exclusively in the type-procedure set. */
Type *ckTypeArgument(Checker *c, Expr *e, bool scalar) {
    if (scalar && e->kind != EX_CALL && !e->typeArg) {
        bool b;
        if (ckFoldBoolean(c, e, &b)) return ttValueArg(c->tt, c->tBool, b);
        int64_t n;
        if (ckFoldInteger(c, e, &n, NULL)) return ttValueArg(c->tt, c->tI64, n);
    }
    if (e->kind == EX_IDENT) {
        if (e->typeArg) return ttResolve(c->tt, c->ctx, e->typeArg, e->line, c->curParams);
        return ttResolve(c->tt, c->ctx, typeNamed(c->arena, e->u.ident.name), e->line, c->curParams);
    }
    if (e->kind == EX_CALL && e->u.call.callee && e->u.call.callee->kind == EX_IDENT) {
        Type *app = typeNamed(c->arena, e->u.call.callee->u.ident.name);
        app->applicationLine = e->line;
        vecInit(&app->targs, c->arena, sizeof(Type *));
        for (size_t i = 0; i < e->u.call.args.len; i++) {
            Type *arg = ckTypeArgument(c, *(Expr **)vecAt(&e->u.call.args, i), true);
            if (!arg || ttIsError(arg)) return arg;
            *(Type **)vecPush(&app->targs) = arg;
        }
        return ttResolve(c->tt, c->ctx, app, e->line, c->curParams);
    }
    return NULL;
}

/** @brief Extract a source-level build argument without evaluating any run-time code. */
static Type *argumentValue(Checker *c, CtParam *p, Expr *e) {
    if (p->kind == CT_TYPE) {
        Type *arg = ckTypeArgument(c, e, false);
        if (arg) return arg;
        ckError(c, e->line, NULL, "build-time argument %zu expects a type", p->position + 1);
    } else if (p->kind == CT_BOOL) {
        bool value;
        if (ckFoldBoolean(c, e, &value)) return ttValueArg(c->tt, c->tBool, value);
        ckError(c, e->line, NULL, "build-time argument %zu expects a constant bool", p->position + 1);
    } else {
        int64_t value;
        const char *why = NULL;
        if (ckFoldInteger(c, e, &value, &why)) return ttValueArg(c->tt, c->tI64, value);
        ckError(c, e->line, why, "build-time argument %zu expects a constant i64", p->position + 1);
    }
    return ttError(c->tt);
}

/** @brief A generator's first group supplies every static argument.
 * It has no run-time effects or evaluation order to preserve. */
bool ckGeneratorArguments(Checker *c, Expr *application, FuncDef *f, Vec *out) {
    Vec *args = &application->u.call.args;
    if (args->len != f->buildParams.len) {
        ckError(c, application->line, NULL, "%s expects %zu build-time argument(s), got %zu",
                FN(f), f->buildParams.len, args->len);
        return false;
    }
    vecInit(out, c->arena, sizeof(Type *));
    for (size_t i = 0; i < args->len; i++) {
        Type *arg = argumentValue(c, vecAt(&f->buildParams, i), *(Expr **)vecAt(args, i));
        if (!arg || ttIsError(arg)) return false;
        *(Type **)vecPush(out) = arg;
    }
    return true;
}

/** @brief Materialize erased arguments before arity checks, leaving the run-time
 * argument order and the generic checker's single specialization cache intact. */
bool ckBuildArguments(Checker *c, Expr *e, FuncDef *f) {
    size_t written = 0;
    for (size_t k = 0; k < f->buildParams.len; k++)
        written += ((CtParam *)vecAt(&f->buildParams, k))->position != SIZE_MAX;
    if (!written) return true;
    ExplicitTargs *list = NULL;
    for (size_t j = 0; j < c->explicitTargs.len; j++) {
        ExplicitTargs *cand = *(ExplicitTargs **)vecAt(&c->explicitTargs, j);
        if (cand->node == e) { list = cand; break; }
    }
    if (!list) {
        list = arenaAllocZero(c->arena, sizeof *list);
        list->node = e;
        vecInit(&list->targs, c->arena, sizeof(Type *));
        *(ExplicitTargs **)vecPush(&c->explicitTargs) = list;
    }
    if (list->targs.len == f->typeParams.len) return true;
    Vec *args = &e->u.call.args;
    size_t cursor = 0, next = 0;
    for (size_t j = 0; j < f->buildParams.len; j++) {
        CtParam *p = vecAt(&f->buildParams, j);
        if (p->position == SIZE_MAX) continue;
        if (p->position >= args->len) {
            ckError(c, e->line, NULL, "missing build-time argument %zu of %s", p->position + 1, f->name);
            return false;
        }
        while (cursor < p->position) {
            *(Expr **)vecAt(args, next++) = *(Expr **)vecAt(args, cursor++);
        }
        Type *arg = argumentValue(c, p, *(Expr **)vecAt(args, cursor++));
        if (ttIsError(arg)) return false;
        while (list->targs.len < p->formalIndex) *(Type **)vecPush(&list->targs) = NULL;
        *(Type **)vecPush(&list->targs) = arg;
    }
    while (cursor < args->len) *(Expr **)vecAt(args, next++) = *(Expr **)vecAt(args, cursor++);
    args->len = next;
    return true;
}
