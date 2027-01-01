/**
 * @file check_callback.c
 * @brief Recover an omitted closure parameter from its consumer's calling convention.
 *
 * This is an on-demand query, never a speculative body check. Follow a
 * callback through parameters and lexical aliases, substituting only known
 * signature arguments. Its normal closure environment, instance, ownership
 * checks and calls are still built by the ordinary checker.
 */

#include "check_internal.h"

typedef struct {
    Type *type;
    CheckOrigin origin;
} Input;

typedef struct {
    Checker *c;
    Expr *lambdaExpr;
    Vec types; /* Input per parameter, including the first use as evidence */
    unsigned remaining;
    bool failed;
} Expectation;

typedef struct {
    const char *name;
    Type *boundType;
    bool callback;
    bool writable;
} Binding;

typedef struct Frame {
    Expectation *expect;
    struct Frame *parent;
    FuncDef *fn;
    size_t formalIndex;
    Vec names, args; /* parallel substitutions, never contain nulls */
    Vec bindings; /* Binding, nearest definition last */
    AstVisit visit;
} Frame;

/** @brief Defer only the literals that actually need a signature. */
bool ckImplicitLambda(Expr *e) {
    if (!e || e->kind != EX_LAMBDA || e->u.lambda.sdef) return false;
    for (size_t i = 0; i < e->u.lambda.params.len; i++)
        if (!(*(Param **)vecAt(&e->u.lambda.params, i))->type) return true;
    return false;
}

/** @brief A concrete parameter annotation always wins. Inference requires agreement. */
static void witness(Frame *f, size_t i, Type *t, int line, SourceSpan span) {
    Expectation *q = f->expect;
    Param *p = *(Param **)vecAt(&q->lambdaExpr->u.lambda.params, i);
    if (p->type || !t || ttIsError(t) || ttHasParam(t) || t->kind == TY_NEVER || q->failed) return;
    Input *slot = vecAt(&q->types, i);
    Ctx *ctx = f->fn->ctx ? f->fn->ctx : q->c->ctx;
    if (!slot->type) {
        *slot = (Input){t, {ctx, line, span}};
    } else if (!ttEquals(slot->type, t)) {
        DiagLabel *prior = arenaAlloc(ctx->arena, sizeof *prior);
        *prior = (DiagLabel){.source = slot->origin.context,
            .location = {.line = slot->origin.line, .span = slot->origin.span,
                         .msg = "the first use supplies this parameter's type"}};
        ctxReport(ctx, (Diag){.line = line, .span = span, .related = prior,
            .category = "semantic", .code = "E0200",
            .msg = arenaPrintf(ctx->arena, "conflicting types for lambda parameter `%s`: `%s` and `%s`",
                               p->name, typeStr(q->c, slot->type), typeStr(q->c, t)),
            .note = "Make the callback arguments agree or write an explicit parameter type."});
        q->failed = true;
    }
}

/** @brief Look up a lexical name without consulting the caller's scope. */
static Binding *binding(Frame *f, Expr *e) {
    if (!e || e->kind != EX_IDENT) return NULL;
    for (size_t k = f->bindings.len; k; --k) {
        Binding *b = vecAt(&f->bindings, k - 1);
        if (!strcmp(b->name, e->u.ident.name)) return b;
    }
    return NULL;
}

/** @brief Substitute only the already inferred part of a resolved signature. */
static Type *concrete(Frame *f, Type *t) {
    return t && ttHasParam(t) ? ttSubstitute(f->expect->c->tt, t, &f->names, &f->args) : t;
}

/** @brief Read simple annotated locals in their declaring scope. Leave
 * type procedures and projections to the actual specialization. */
static Type *annotation(Frame *f, Type *t) {
    if (!t || t->applicationLine) return NULL;
    if (t->kind == TY_REF) {
        Type *inner = annotation(f, t->inner);
        if (!inner) return NULL;
        Type *r = ttRef(f->expect->c->tt, inner);
        r->mut = t->mut;
        r->nullable = t->nullable;
        return r;
    }
    if (t->kind != TY_UNRESOLVED) return concrete(f, t);
    if (!t->name || t->targs.len) return NULL;
    for (size_t i = 0; i < f->names.len; i++)
        if (!strcmp(t->name, *(const char **)vecAt(&f->names, i))) return *(Type **)vecAt(&f->args, i);
    return ttFromNameScoped(f->expect->c->tt, t->name);
}

/** @brief A named literal supplies its owner even before its fields are checked.
 * Never infer a record from the field names or instantiate a bare generic. */
static Type *recordLiteral(Frame *f, Expr *e) {
    TypeTable *tt = f->expect->c->tt;
    Type *t = NULL;
    if (e->typeArg) {
        t = annotation(f, e->typeArg);
    } else if (e->u.lit.name) {
        const char *name = e->u.lit.name;
        t = ttFromNameScoped(tt, name);
        if (!t) {
            const char *target = ttTypeAlias(tt, name, NULL);
            if (target) t = ttFromNameScoped(tt, target);
        }
    }
    StructDef *sd = structOf(t);
    return sd && !(t->kind == TY_STRUCT && sd->typeParams.len) ? t : NULL;
}

/** @brief Read only the successful value type. The ordinary checker validates
 * the fallback, enclosing return type, failure propagation and transfers. */
static Type *successType(Frame *f, ExprKind kind, Type *t) {
    if (!t || ttIsError(t)) return NULL;
    if (t->kind == TY_REF && t->nullable) {
        if (kind == EX_COALESCE) return t;
        Type *r = ttRef(f->expect->c->tt, t->inner);
        r->mut = t->mut;
        return r;
    }
    if (kind == EX_TRY) t = ttBase(t);
    if (isProtoType(t, "option", 1) || isProtoType(t, "result", 2))
        return *(Type **)vecAt(&t->targs, 0);
    return NULL;
}

/** @brief Substitution must not evaluate a type procedure or an array bound
 * while collecting evidence. Inspect only the signature, never record bodies. */
static bool deferredResult(Type *t) {
    if (!t || t->kind == TY_UNRESOLVED || t->applicationLine || ttIsError(t)) return true;
    if (t->kind == TY_ARRAY && t->bound) return true;
    if (t->kind == TY_REF || t->kind == TY_ARRAY) return deferredResult(t->inner);
    if (t->kind == TY_FN) {
        if (deferredResult(t->ret)) return true;
        for (size_t i = 0; i < t->params.len; i++)
            if (deferredResult(*(Type **)vecAt(&t->params, i))) return true;
    }
    for (size_t i = 0; i < t->targs.len; i++)
        if (deferredResult(*(Type **)vecAt(&t->targs, i))) return true;
    return false;
}

/** @brief Instantiate a signature fragment with only the witnesses already
 * known. Never feed a hole into substitution, nor evaluate type procedures
 * or bounds as a side effect of looking for contextual evidence. */
Type *ckKnownType(Checker *c, Type *formal, Vec *params, Vec *args) {
    if (!formal || deferredResult(formal)) return NULL;
    if (!ttHasParam(formal)) return formal;
    if (formal->kind == TY_PARAM) {
        for (size_t i = 0; i < args->len && i < params->len; i++) {
            if (strcmp(formal->param, *(const char **)vecAt(params, i))) continue;
            Type *got = *(Type **)vecAt(args, i);
            return got && !ttHasParam(got) && !deferredResult(got) ? got : NULL;
        }
        return NULL;
    }
    Vec names, known;
    vecInit(&names, c->arena, sizeof(const char *));
    vecInit(&known, c->arena, sizeof(Type *));
    for (size_t i = 0; i < args->len && i < params->len; i++) {
        Type *got = *(Type **)vecAt(args, i);
        if (!got || ttHasParam(got) || deferredResult(got)) continue;
        *(const char **)vecPush(&names) = *(const char **)vecAt(params, i);
        *(Type **)vecPush(&known) = got;
    }
    Type *t = ttSubstitute(c->tt, formal, &names, &known);
    return ttHasParam(t) || ttIsError(t) ? NULL : t;
}

/** @brief Read a declared method result fixed by the receiver alone. The
 * caller's substitutions do not apply to the method's own type parameters. */
static Type *methodResult(Frame *f, Type *recv, const char *name) {
    Type *owner = ttBase(recv);
    if (!owner || ttHasParam(owner) || (recv->kind == TY_REF && recv->nullable)) return NULL;
    FuncDef *fn = findMethod(owner, name);
    if (!funcIsMethod(fn) || (fn->isPrivate && fn->modName != f->fn->modName)) return NULL;
    StructDef *sd = structOf(owner);
    /* A callable field can take precedence over a method with the same name. */
    if (sd && findField(sd, name)) return NULL;
    Type *ret = fn->ret;
    if (deferredResult(ret)) return NULL;
    if (!ttHasParam(ret)) return ret;
    if (!sd || owner->kind != TY_GENERIC || fn->owner != sd) return NULL;
    ret = ttSubstitute(f->expect->c->tt, ret, &sd->typeParams, &owner->targs);
    return ttHasParam(ret) ? NULL : ret;
}

static Type *operandType(Frame *f, Expr *e);
static size_t inputSlot(FuncDef *next, Expr *arg, size_t index);
static void bindLocal(Frame *f, Stmt *s);

/** @brief Recover the return type of a nested generic call from signatures
 * alone. No specialization is requested, and unresolved evidence stays local. */
static Type *callResult(Frame *f, FuncDef *fn, Vec *args, Vec *written) {
    Type *ret = fn->ret;
    if (deferredResult(ret)) return NULL;
    if (!ttHasParam(ret)) return ret;
    if (!fn->typeParams.len || fn->codeProcedure || fn->buildParams.len ||
        args->len > fn->params.len || (written && written->len > fn->typeParams.len)) return NULL;
    Checker *c = f->expect->c;
    Vec values;
    vecInit(&values, c->arena, sizeof(Type *));
    for (size_t i = 0; i < fn->typeParams.len; ++i) {
        Type *seed = written && i < written->len ? annotation(f, *(Type **)vecAt(written, i)) : NULL;
        *(Type **)vecPush(&values) = seed;
    }
    /* An untyped token cannot override a type fixed by another argument. */
    for (int late = 0; late < 2; ++late) {
        for (size_t i = 0; i < args->len; ++i) {
            Expr *a = *(Expr **)vecAt(args, i);
            bool token = exprNumberToken(a) || a->kind == EX_STR || a->kind == EX_BOOL;
            if (token != late) continue;
            size_t slot = inputSlot(fn, a, i);
            if (slot >= fn->params.len) return NULL;
            Type *want = (*(Param **)vecAt(&fn->params, slot))->type;
            if (!ttHasParam(want) || (late && ckKnownType(c, want, &fn->typeParams, &values))) continue;
            Type *got = operandType(f, a);
            if (!got || ttHasParam(got) || ttIsError(got)) continue;
            if (want->kind == TY_REF && got->kind != TY_REF) want = want->inner;
            if (!unifyTParams(c->tt, &fn->typeParams, &values, want, got)) return NULL;
        }
    }
    return ckKnownType(c, ret, &fn->typeParams, &values);
}

/** @brief Use the checker's payload substitution and lexical scope for
 * expression arms, statement arms and desugared if-let alike. */
static void bindArm(Frame *f, Type *subject, MatchArm *arm) {
    Type *owner = ttBase(subject);
    Variant *v = owner && owner->kind == TY_ENUM && owner->edef && arm->variant && !arm->wildcard ?
                 findVariant(owner->edef, arm->variant) : NULL;
    for (size_t i = 0; i < arm->binds.len; ++i) {
        Type *t = v && i < v->types.len && !deferredResult(*(Type **)vecAt(&v->types, i))
                ? payloadType(f->expect->c->tt, owner, v, i) : NULL;
        *(Binding *)vecPush(&f->bindings) = (Binding){
            .name = *(const char **)vecAt(&arm->binds, i), .boundType = t
        };
    }
}

/** @brief Query a result type, not every read within the operand. For
 * example, a slice bound does not tell us the access mode of the slice.
 * Invocation discovery separately visits children through AstVisit.
 * Missing evidence leaves the input open for another use or an annotation. */
static Type *operandType(Frame *f, Expr *e) {
    if (!e) return NULL;
    Checker *c = f->expect->c;
    Binding *b = binding(f, e);
    if (b) return b->boundType;
    if (e->type && !ttIsError(e->type)) return concrete(f, e->type);
    switch (e->kind) {
    case EX_INT:
        if ((uint64_t)e->u.ival > INT64_MAX) return ttFromName(c->tt, "u64");
        return e->u.ival > INT32_MAX ? c->tI64 : c->tI32;
    case EX_FLOAT: return c->tF64;
    case EX_BOOL: return c->tBool;
    case EX_STR: return c->tSliceU8;
    case EX_STRUCTLIT: {
        if (!e->tupleLiteral) return recordLiteral(f, e);
        Vec parts;
        vecInit(&parts, c->arena, sizeof(Type *));
        for (size_t i = 0; i < e->u.lit.inits.len; ++i) {
            FieldInit *item = *(FieldInit **)vecAt(&e->u.lit.inits, i);
            Type *part = operandType(f, item->value);
            if (!part || ttIsError(part) || ttHasParam(part)) return NULL;
            *(Type **)vecPush(&parts) = part;
        }
        return ttTuple(c->tt, &parts);
    }
    case EX_BLOCK: {
        size_t mark = f->bindings.len;
        Stmt *body = e->u.block_.body;
        if (body && body->kind == ST_BLOCK)
            for (size_t i = 0; i < body->u.block.stmts.len; ++i) {
                Stmt *local = *(Stmt **)vecAt(&body->u.block.stmts, i);
                if (local->kind == ST_VAR) bindLocal(f, local);
            }
        Type *result = operandType(f, e->u.block_.tail);
        f->bindings.len = mark;
        return result;
    }
    /* With no outer expectation, the first non-diverging arm determines
     * the result. The ordinary body check still validates every other arm. */
    case EX_IF: {
        Type *t = operandType(f, e->u.if_.thenValue);
        return t && t->kind == TY_NEVER ? operandType(f, e->u.if_.elseValue) : t;
    }
    case EX_MATCH: {
        Type *subject = operandType(f, e->u.match_.scrutinee);
        for (size_t i = 0; i < e->u.match_.arms.len; ++i) {
            MatchArm *arm = *(MatchArm **)vecAt(&e->u.match_.arms, i);
            size_t mark = f->bindings.len;
            bindArm(f, subject, arm);
            Type *result = operandType(f, matchArmValue(arm));
            f->bindings.len = mark;
            if (!result || result->kind != TY_NEVER) return result;
        }
        return NULL;
    }
    case EX_COALESCE: return successType(f, e->kind, operandType(f, e->u.coalesce.main));
    case EX_TRY: return successType(f, e->kind, operandType(f, e->u.try_.operand));
    case EX_SIGN: return successType(f, e->kind, operandType(f, e->u.sign.operand));
    case EX_CONV:
        return e->u.conv.typeName ? ttFromNameScoped(c->tt, e->u.conv.typeName) : annotation(f, e->u.conv.type);
    case EX_BIN: {
        const char *op = e->u.bin.op;
        if (!op) return NULL;
        if (isCmpOp(op) || isLogicOp(op)) return c->tBool;
        if (!isArithOp(op) && !isBitOp(op)) return NULL;
        Expr *a = e->u.bin.left, *b = e->u.bin.right;
        Type *left = operandType(f, a), *right = operandType(f, b);
        if (!left || !right || ttHasParam(left) || ttHasParam(right)) return NULL;
        if (operatorOwner(left)) {
            FuncDef *m = findOp(c->tt, left, op, right, NULL);
            if (!m && left->scalarBase && literalFits(b, left->scalarBase))
                m = findOp(c->tt, left, op, left, NULL);
            if (!m) return NULL;
            if (isArithOp(op)) return left;
            return !deferredResult(m->ret) && !ttHasParam(m->ret) ? m->ret : NULL;
        }
        if (left->kind != TY_BUILTIN || right->kind != TY_BUILTIN ||
            !ttIsNumeric(left) || !ttIsNumeric(right)) return NULL;
        return ckNumericResult(e, left, right);
    }
    case EX_UN: {
        Type *operand = operandType(f, e->u.un.operand);
        if (!ckUnarySupported(operand, e->u.un.op)) return NULL;
        if (!strcmp(e->u.un.op, "-") && e->u.un.operand->kind == EX_INT) {
            uint64_t n = (uint64_t)e->u.un.operand->u.ival;
            if (n == (UINT64_C(1) << 31)) return c->tI32;
            if (n == (UINT64_C(1) << 63)) return c->tI64;
        }
        return operand;
    }
    case EX_FIELD: {
        Type *owner = ttBase(operandType(f, e->u.field.obj));
        if (owner && owner->kind == TY_ARRAY && !strcmp(e->u.field.name, "len")) return c->tI64;
        if (!owner || !owner->sdef) return NULL;
        FieldDef *field = findField(owner->sdef, e->u.field.name);
        return field ? ttQueryMember(c->tt, c->ctx, owner, field->type, field->line) : NULL;
    }
    case EX_INDEX: {
        Type *obj = ttBase(operandType(f, e->u.index.obj));
        if (!obj || findMethod(obj, "[]")) return NULL;
        return obj->kind == TY_ARRAY ? obj->inner : viewElemOf(obj);
    }
    case EX_REF: {
        Expr *place = e->u.ref.operand;
        /* Reborrowing a reference preserves its access mode. A simple
         * local instead contributes the let/var mode of its own binding. */
        if (place->kind == EX_DEREF) {
            Type *source = operandType(f, place->u.deref.operand);
            if (!source || source->kind != TY_REF || source->nullable) return NULL;
            return source;
        }
        Binding *local = binding(f, place);
        if (!local || !local->boundType || local->boundType->kind == TY_REF) return NULL;
        Type *r = ttRef(c->tt, local->boundType);
        r->mut = local->writable;
        return r;
    }
    case EX_DEREF: {
        Type *t = operandType(f, e->u.deref.operand);
        return t && t->kind == TY_REF ? t->inner : NULL;
    }
    case EX_METHOD: {
        Type *recv = operandType(f, e->u.method.recv);
        Type *owner = ttBase(recv);
        if (owner && (owner->kind == TY_ARRAY || ttIsViewType(owner)) && !e->u.method.args.len &&
            !strcmp(e->u.method.name, "len")) return c->tI64;
        return methodResult(f, recv, e->u.method.name);
    }
    case EX_CALL: {
        Expr *callee = e->u.call.callee;
        if (callee->kind != EX_IDENT || binding(f, callee)) return NULL;
        FuncDef *fn = findFunc(c, callee->u.ident.name);
        if (fn) return callResult(f, fn, &e->u.call.args, NULL);
        return ttFromNameScoped(c->tt, callee->u.ident.name);
    }
    case EX_GENCALL: {
        FuncDef *fn = findFunc(c, e->u.gencall.name);
        return fn ? callResult(f, fn, &e->u.gencall.args, &e->u.gencall.targs) : NULL;
    }
    /* The lexical and already-typed cases were answered above. An
     * unresolved name cannot inherit a binding from the caller. */
    case EX_IDENT: return NULL;
    /* Neither null nor a wide integer token has a default type. */
    case EX_NULL: case EX_WIDE_INT: return NULL;
    /* Leave element fitting and rest lengths to the array checker. */
    case EX_ARRAYLIT: return NULL;
    /* A new projection needs the actual place's write permission. An
     * allocation needs a resolved target, not the type of its count. */
    case EX_SLICE: case EX_NEW: return NULL;
    /* Owner, variant, trait and closure identity come from resolution.
     * Neither a payload nor a captured local is evidence of that identity. */
    case EX_ASSOC: case EX_ENUMVAL: case EX_DYN: case EX_LAMBDA: return NULL;
    /* ext is void. A splice has no single value before expansion. */
    case EX_EXT: case EX_SPLICE: return NULL;
    }
    return NULL;
}

static void consumer(Expectation *, Frame *, FuncDef *, size_t, Vec *);

/** @brief A forwarding body may be unresolved or already in formal order.
 * Labels identify the same formal on either representation. */
static size_t inputSlot(FuncDef *next, Expr *arg, size_t index) {
    if (arg->argLabel) return (size_t)paramIndexByName(next, arg->argLabel);
    return arg->trailingLambda ? next->params.len - 1 : index;
}

/** @brief A checked call already carries its erased arguments in the side table.
 * A selected template still has them in the source list. Use the same slot
 * mapping without editing that list or registering a speculative call. */
static bool forwardedArgs(Frame *f, FuncDef *next, Expr *site, Vec *args, size_t *index, Vec *values) {
    Checker *c = f->expect->c;
    for (size_t k = 0; k < c->explicitTargs.len; k++) {
        ExplicitTargs *item = *(ExplicitTargs **)vecAt(&c->explicitTargs, k);
        if (item->node != site) continue;
        for (size_t i = 0; i < item->targs.len; i++)
            *(Type **)vecPush(values) = *(Type **)vecAt(&item->targs, i);
        return true;
    }
    Expr *callback = *(Expr **)vecAt(args, *index);
    Vec inputs = *args;
    vecInit(args, c->arena, sizeof(Expr *));
    for (size_t i = 0; i < inputs.len; i++)
        *(Expr **)vecPush(args) = *(Expr **)vecAt(&inputs, i);
    Ctx *saved = c->ctx;
    if (f->fn->ctx) c->ctx = f->fn->ctx;
    bool ok = ckSplitBuildArguments(c, next, site->line, args, values);
    c->ctx = saved;
    if (!ok) { f->expect->failed = true; return false; }
    for (*index = 0; *index < args->len; ++*index)
        if (*(Expr **)vecAt(args, *index) == callback) return true;
    return false;
}

/** @brief Infer the signature of a forwarding call from its receiver and
 * other parameters. The callback itself supplies no evidence here. */
static void forward(Frame *f, FuncDef *next, Type *recv, Expr *site, size_t index) {
    Checker *c = f->expect->c;
    size_t offset = recv ? 1 : 0;
    if (!next || next->params.len <= offset) return;
    Vec inputs = recv ? site->u.method.args : site->u.call.args;
    Vec *args = &inputs, values;
    vecInit(&values, c->arena, sizeof(Type *));
    if (!recv && next->buildParams.len && !forwardedArgs(f, next, site, args, &index, &values)) return;
    size_t target = inputSlot(next, *(Expr **)vecAt(args, index), index + offset);
    if (target < offset || target >= next->params.len) return;
    Vec *params = funcTParams(next);
    while (params && values.len < params->len) *(Type **)vecPush(&values) = NULL;
    for (size_t i = 0; values.len && i < args->len + offset; i++) {
        if (i == index + offset) continue;
        Expr *arg = i < offset ? NULL : *(Expr **)vecAt(args, i - offset);
        size_t slot = arg ? inputSlot(next, arg, i) : 0;
        if (slot >= next->params.len) return;
        Param *p = *(Param **)vecAt(&next->params, slot);
        Type *got = arg ? operandType(f, arg) : recv;
        if (!got || ttHasParam(got)) continue;
        Type *want = p->type;
        if (want->kind == TY_REF && got->kind != TY_REF) want = want->inner;
        if (!unifyTParams(c->tt, params, &values, want, got)) return;
    }
    consumer(f->expect, f, next, target, &values);
}

/** @brief Respect payload shadowing separately in each match arm. */
static bool arms(Frame *f, Expr *scrutinee, Vec *list) {
    Type *subject = operandType(f, scrutinee);
    for (size_t i = 0; i < list->len; i++) {
        MatchArm *a = *(MatchArm **)vecAt(list, i);
        size_t mark = f->bindings.len;
        bindArm(f, subject, a);
        if (a->body && !f->visit.stmt(f, a->body)) return false;
        f->bindings.len = mark;
    }
    return true;
}

/** @brief A use is a direct invocation, .call, or forwarding to another formal. */
static bool invocation(void *ctx, Expr *e) {
    Frame *f = ctx;
    Expectation *q = f->expect;
    if (e->kind == EX_LAMBDA) {
        /* An explicitly typed inner callback can invoke a captured projection.
         * Shadow all its parameters, even when only some are annotated. */
        size_t mark = f->bindings.len;
        for (size_t i = 0; i < e->u.lambda.params.len; ++i) {
            Param *param = *(Param **)vecAt(&e->u.lambda.params, i);
            *(Binding *)vecPush(&f->bindings) = (Binding){
                .name = param->name, .boundType = annotation(f, param->type)
            };
        }
        bool ok = !e->u.lambda.body || f->visit.stmt(f, e->u.lambda.body);
        f->bindings.len = mark;
        return ok;
    }
    if (e->kind == EX_MATCH)
        return invocation(f, e->u.match_.scrutinee) && arms(f, e->u.match_.scrutinee, &e->u.match_.arms);
    bool method = e->kind == EX_METHOD;
    if (method || e->kind == EX_CALL) {
        Expr *obj = method ? e->u.method.recv : e->u.call.callee;
        Vec *args = method ? &e->u.method.args : &e->u.call.args;
        Binding *b = binding(f, obj);
        if (b && b->callback && (!method || !strcmp(e->u.method.name, "call"))) {
            if (args->len != q->types.len) {
                ckErrorAt(q->c, q->lambdaExpr->line, q->lambdaExpr->span, NULL,
                          "callback expects %zu parameter(s), lambda declares %zu", args->len, q->types.len);
                q->failed = true;
            }
            for (size_t i = 0; !q->failed && i < args->len; i++) {
                Expr *arg = *(Expr **)vecAt(args, i);
                witness(f, i, operandType(f, arg), arg->line, arg->span);
            }
        } else for (size_t i = 0; i < args->len; i++) {
            Binding *arg = binding(f, *(Expr **)vecAt(args, i));
            if (!arg || !arg->callback) continue;
            if (method) {
                Type *recv = operandType(f, obj);
                if (ttBase(recv)) forward(f, findMethod(ttBase(recv), e->u.method.name), recv, e, i);
            } else if (!b && obj->kind == EX_IDENT) {
                forward(f, findFunc(q->c, obj->u.ident.name), NULL, e, i);
            }
        }
    }
    return !q->failed && astWalkExprChildren(e, &f->visit);
}

/** @brief A local starts shadowing after its initializer. */
static void bindLocal(Frame *f, Stmt *s) {
    Binding *init = binding(f, s->u.var.init);
    Binding b = {.name = s->u.var.name, .callback = init && init->callback, .writable = s->u.var.mut};
    b.boundType = s->u.var.ann ? annotation(f, s->u.var.ann) : operandType(f, s->u.var.init);
    if (!b.writable && !s->u.var.ann) b.boundType = ckInferredLetType(f->expect->c->tt, b.boundType);
    *(Binding *)vecPush(&f->bindings) = b;
}

/** @brief Walk lexical scopes in source order. */
static bool statement(void *ctx, Stmt *s) {
    Frame *f = ctx;
    size_t mark = f->bindings.len;
    if (ckRangeBlock(s)) {
        /* Both initializers have their ordinary lexical scope. Only the
         * loop body sees the type selected from both ends of the range. */
        Vec *parts = &s->u.block.stmts;
        if (!statement(f, *(Stmt **)vecAt(parts, 0)) ||
            !statement(f, *(Stmt **)vecAt(parts, 1))) return false;
        Binding *index = vecAt(&f->bindings, mark);
        Binding *limit = vecAt(&f->bindings, mark + 1);
        index->boundType = ckRangeIndexType(index->boundType, limit->boundType);
        bool ok = statement(f, *(Stmt **)vecAt(parts, 2));
        f->bindings.len = mark;
        return ok;
    }
    if (s->kind == ST_MATCH)
        return invocation(f, s->u.match.scrutinee) && arms(f, s->u.match.scrutinee, &s->u.match.arms);
    if (!astWalkStmtChildren(s, &f->visit)) return false;
    if (s->kind == ST_BLOCK) f->bindings.len = mark;
    if (s->kind == ST_VAR) bindLocal(f, s);
    return true;
}

/** @brief An ordinary generic call needs no private tree. A static branch or a
 * deferred lexical fragment may change which calls even exist. */
static bool plainExpr(void *ctx, Expr *e) {
    return !e->macroLiteral && astWalkExprChildren(e, ctx);
}

/** @brief Visit ordinary statements until a staged control flow decision is required. */
static bool plainStmt(void *ctx, Stmt *s) {
    return (!s->control || s->control->operation == CT_ASSERT) && astWalkStmtChildren(s, ctx);
}

/** @brief Terminate recursive forwarding at a back edge. The per-query
 * budget bounds work even for a branching graph of forwarding functions. */
static void consumer(Expectation *q, Frame *parent, FuncDef *fn, size_t index, Vec *values) {
    if (q->failed) return;
    for (Frame *it = parent; it; it = it->parent)
        if (it->fn == fn && it->formalIndex == index) return;
    if (!q->remaining) {
        ckErrorAt(q->c, q->lambdaExpr->line, q->lambdaExpr->span, "Write the lambda parameter types explicitly.",
                  "too many forwarding calls to infer the callback signature");
        q->failed = true;
        return;
    }
    q->remaining--;
    Checker *c = q->c;
    Frame f = {.expect = q, .parent = parent, .fn = fn, .formalIndex = index,
               .visit = {invocation, statement, &f}};
    vecInit(&f.names, c->arena, sizeof(const char *));
    vecInit(&f.args, c->arena, sizeof(Type *));
    vecInit(&f.bindings, c->arena, sizeof(Binding));
    Vec *params = funcTParams(fn);
    for (size_t k = 0; params && k < params->len && k < values->len; k++) {
        Type *v = *(Type **)vecAt(values, k);
        if (!v) continue;
        *(const char **)vecPush(&f.names) = *(const char **)vecAt(params, k);
        *(Type **)vecPush(&f.args) = v;
    }
    Param *formal = *(Param **)vecAt(&fn->params, index);
    Type *sig = concrete(&f, formal->type);
    if (sig && sig->kind == TY_FN) {
        if (sig->params.len == q->types.len)
            for (size_t i = 0; i < q->types.len; i++)
                witness(&f, i, *(Type **)vecAt(&sig->params, i), formal->line, formal->nameSpan);
        return;
    }
    if (!fn->body || ttBase(formal->type)->kind != TY_PARAM) return;
    for (size_t i = 0; i < fn->params.len; i++) {
        Param *p = *(Param **)vecAt(&fn->params, i);
        *(Binding *)vecPush(&f.bindings) = (Binding){p->name, concrete(&f, p->type), i == index, true};
    }
    const char *saved = c->tt->curModName;
    c->tt->curModName = fn->modName;
    Stmt *body = fn->body;
    AstVisit plain = {plainExpr, plainStmt, &plain};
    if (fn->stagedBody && (fn->buildParams.len || fn->constParams.len || !plainStmt(&plain, body)))
        body = ckCallbackSelection(c, fn, values);
    if (body) statement(&f, body);
    else q->failed = true;
    c->tt->curModName = saved;
}

/** @brief Commit evidence only to this literal, never to the consumer template. */
bool ckInferCallback(Checker *c, Expr *literal, FuncDef *fn, size_t index, Vec *args) {
    Expectation q = {.c = c, .lambdaExpr = literal, .remaining = 64};
    vecInit(&q.types, c->arena, sizeof(Input));
    for (size_t i = 0; i < literal->u.lambda.params.len; i++) *(Input *)vecPush(&q.types) = (Input){0};
    /* The caller's lexical locals cannot shadow constants in the consumer. */
    Vec scopes = c->scopes;
    Vec *params = c->curParams;
    vecInit(&c->scopes, c->arena, sizeof(Scope *));
    c->curParams = NULL;
    consumer(&q, NULL, fn, index, args);
    c->curParams = params;
    c->scopes = scopes;
    if (q.failed) return false;
    for (size_t i = 0; i < q.types.len; i++)
        exprBindLambdaInput(literal, i, ((Input *)vecAt(&q.types, i))->type);
    return true;
}
