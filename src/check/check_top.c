/* Top level: function bodies, generic instantiation, deferred checks.
 *
 * This is the last checking pass. It validates every declaration for duplicate
 * names, computes the effect summary of every function (does it reach an allocator,
 * can a reference it hands out escape), instantiates generic functions at each call
 * site, and checks each function body and global initializer for lifetimes and
 * arena levels.
 */

#include "semantic.h"
#include "dbg.h"
#include "check_internal.h"
#include "constfold.h"
#include "parser.h"
#include "typelayer.h"   /* the pool questions below are shared with codegen */
#include "plan.h"          /* plan/analysis products: written through setters, read through accessors */
#include <stdio.h>
#include <stdlib.h>   /* getenv (the EXTC_DUMP_EFFECTS debug switch) */
#include <time.h>

/* Defined further down; the call-site publication needs it (INV-K). */
static void noteFieldSrc(Checker *c, Sym *root, const char *field, int d2, Expr *src);

/**
 * @brief Whether phase timing is enabled (environment variable `EXTC_DBG_TIME`).
 *
 * The environment is read only once.
 *
 * @return  1 when enabled; 0 otherwise.
 */
static int ctOn(void) { static int v = -1; if (v < 0) v = getenv("EXTC_DBG_TIME") != NULL; return v; }

/**
 * @brief Process CPU time in seconds.
 *
 * @return  CPU seconds consumed since process start.
 */
static double ctNow(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

/**
 * @brief Print one phase's elapsed time; does nothing while the switch is off.
 *
 * @param n   Phase name.
 * @param t0  CPU seconds at the start of the phase.
 */
static void ctPhase(const char *n, double t0) { if (ctOn()) fprintf(stderr, "[time] %-9s %.3f s\n", n, ctNow() - t0); }

/**
 * @brief Fetch the type parameter list visible to a function or method.
 *
 * A method sees its owning struct's type parameters, a free function its own; every place in a
 * function body that resolves a type asks only here.
 *
 * @param f  Function or method; NULL allowed.
 * @return   The parameter table to instantiate; NULL when not generic.
 */
Vec *funcTParams(FuncDef *f) {
    if (!f) return NULL;
    if (f->typeParams.len) return &f->typeParams;
    if (f->owner) return &f->owner->typeParams;
    return NULL;
}

/* Forward declarations: the effect-summary walk and the escape analysis call each
 * other, so one of them has to be declared ahead of its definition. */
/**
 * @brief Tell whether two declarations come from the same module.
 *
 * @param a  Module name; NULL means the root file (or the prelude).
 * @param b  Module name; NULL means the root file (or the prelude).
 * @return   True for equal module names. A root expression can carry the explicit
 *           empty spelling even when its declaration uses NULL.
 */
static bool sameModule(const char *a, const char *b) {
    return a == b || !strcmp(a ? a : "", b ? b : "");
}

int  paramIndexByName(FuncDef *f, const char *name);   /* only used when only a name is available; use `paramIndexOfExpr` when an expression is available */
static bool exprIsFresh(Expr *e);   /* used by the call-site publication (INV-K) */

/* ------------------------------------------------------------------- top level */

/* The ordinary checker shares a single body across instances. A call
 * through an opaque parameter can change the types of the arguments and
 * inferred locals, so request a concrete body before checking that call.
 * This scan selects a checking strategy only. Name resolution and all
 * permissions are checked on the selected body, including shadowing. */
typedef struct {
    AstVisit visit;
    FuncDef *func;
    TypeTable *tt;
    Vec seen; /* declarations visited through annotations of generic locals */
    Vec names; /* const char *: opaque parameters and their local aliases */
} CallScan;

/** @brief Resolve a projection through nested generic products for the checking-strategy
 * scan only. The concrete checker still resolves names, mutability and all uses. */
static Type *projectedParameter(CallScan *scan, Expr *obj) {
    if (!obj) return NULL;
    if (obj->kind == EX_IDENT) {
        int i = paramIndexByName(scan->func, obj->u.ident.name);
        if (i < 0) return NULL;
        Param *param = *(Param **)vecAt(&scan->func->params, (size_t)i);
        return ttBase(param->type);
    }
    if (obj->kind != EX_FIELD) return NULL;
    Type *parent = projectedParameter(scan, obj->u.field.obj);
    if (!parent || parent->kind != TY_GENERIC || !parent->sdef ||
        !ttArgsHaveParam(&parent->targs)) return NULL;
    FieldDef *field = findField(parent->sdef, obj->u.field.name);
    if (!field || !field->type) return NULL;
    return ttBase(ttSubstitute(scan->tt, field->type, &parent->sdef->typeParams, &parent->targs));
}

/** @brief A generic record may hold the callback in a field, including self.f. */
static bool opaqueField(CallScan *scan, Expr *obj, const char *name) {
    Type *t = projectedParameter(scan, obj);
    if (!t || t->kind != TY_GENERIC || !t->sdef || !ttArgsHaveParam(&t->targs)) return false;
    FieldDef *field = findField(t->sdef, name);
    Type *type = field ? ttBase(field->type) : NULL;
    return type && type->kind == TY_PARAM;
}

/** @brief Recognize direct generic receivers and simple local aliases. */
static bool opaqueBinding(CallScan *scan, Expr *e) {
    if (e && e->kind == EX_FIELD) return opaqueField(scan, e->u.field.obj, e->u.field.name);
    if (!e || e->kind != EX_IDENT) return false;
    for (size_t i = 0; i < scan->names.len; ++i)
        if (!strcmp(e->u.ident.name, *(const char **)vecAt(&scan->names, i))) return true;
    return false;
}

/** @brief Stop at the first call requiring the concrete signature. */
static bool scanInvocation(void *ctx, Expr *e) {
    CallScan *scan = ctx;
    /* Methods with their own type parameters on a concrete owner have no
     * receiver instantiation to replay a nested generic call against. Bind
     * forwarded parameters and aliases per method instance, just like a
     * directly invoked callback. Do not change the shared free-function path. */
    if (scan->func->owner && scan->func->typeParams.len && funcIsMethod(scan->func)) {
        Vec *args = e->kind == EX_CALL ? &e->u.call.args :
                    e->kind == EX_METHOD ? &e->u.method.args :
                    e->kind == EX_ASSOC ? &e->u.assoc.args :
                    e->kind == EX_GENCALL ? &e->u.gencall.args : NULL;
        for (size_t i = 0; args && i < args->len; ++i)
            if (opaqueBinding(scan, *(Expr **)vecAt(args, i))) return false;
    }
    if (e->kind == EX_CALL && opaqueBinding(scan, e->u.call.callee)) return false;
    if (e->kind == EX_METHOD && opaqueField(scan, e->u.method.recv, e->u.method.name)) return false;
    /* A unary operator or conversion needs the concrete operand type to
     * select the operation and any required checked conversion. */
    Expr *operand = e->kind == EX_UN ? e->u.un.operand : e->kind == EX_CONV ? e->u.conv.operand : NULL;
    if (operand && operand->kind == EX_METHOD && opaqueBinding(scan, operand->u.method.recv))
        return false;
    /* Ordinary nullary methods with no inferred binding can still use
     * deferred resolution on a shared body. In particular, keep captures
     * of unresolved type parameters subject to the dyn layout checks. */
    if (e->kind == EX_METHOD && (e->u.method.args.len || !strcmp(e->u.method.name, "call")) &&
        opaqueBinding(scan, e->u.method.recv)) return false;
    return astWalkExprChildren(e, &scan->visit);
}

/** @brief An alias or a field can hide a dimension from the parser. Follow
 * only open instances. Visiting each declaration once also handles ref cycles. */
static bool dependsOnDimension(Type *t, Vec *seen) {
    if (!t) return false;
    if (t->kind == TY_REF) return dependsOnDimension(t->inner, seen);
    if (t->kind == TY_ARRAY) return t->bound || dependsOnDimension(t->inner, seen);
    if (t->kind == TY_FN) {
        for (size_t i = 0; i < t->params.len; ++i)
            if (dependsOnDimension(*(Type **)vecAt(&t->params, i), seen)) return true;
        return dependsOnDimension(t->ret, seen);
    }
    if ((t->kind != TY_GENERIC && t->kind != TY_ENUM) || !ttArgsHaveParam(&t->targs))
        return false;
    for (size_t i = 0; i < t->targs.len; ++i)
        if (dependsOnDimension(*(Type **)vecAt(&t->targs, i), seen)) return true;
    const void *decl = t->sdef ? (const void *)t->sdef : (const void *)t->edef;
    if (!decl) return false;
    for (size_t i = 0; i < seen->len; ++i)
        if (*(const void **)vecAt(seen, i) == decl) return false;
    *(const void **)vecPush(seen) = decl;
    if (t->sdef) {
        for (size_t i = 0; i < t->sdef->fields.len; ++i) {
            FieldDef *field = *(FieldDef **)vecAt(&t->sdef->fields, i);
            if (dependsOnDimension(field->type, seen)) return true;
        }
    } else {
        for (size_t i = 0; i < t->edef->variants.len; ++i) {
            Variant *v = *(Variant **)vecAt(&t->edef->variants, i);
            for (size_t j = 0; j < v->types.len; ++j)
                if (dependsOnDimension(*(Type **)vecAt(&v->types, j), seen)) return true;
        }
    }
    return false;
}

/** @brief Inspect open annotations without resolving the local declaration
 * early. The actual arguments are checked in the concrete lexical context. */
static bool localDimension(CallScan *scan, Type *t) {
    if (!t) return false;
    if (t->kind == TY_REF || t->kind == TY_ARRAY) return localDimension(scan, t->inner);
    if (t->kind != TY_UNRESOLVED || !t->targs.len) return false;
    for (size_t i = 0; i < t->targs.len; ++i)
        if (localDimension(scan, *(Type **)vecAt(&t->targs, i))) return true;
    TypeDef *alias = ttAliasDefinition(scan->tt, t->name);
    if (alias) return dependsOnDimension(alias->type, &scan->seen);
    Type *base = ttFromNameScoped(scan->tt, t->name);
    if (!base || !base->sdef) return false;
    for (size_t i = 0; i < base->sdef->fields.len; ++i) {
        FieldDef *field = *(FieldDef **)vecAt(&base->sdef->fields, i);
        if (dependsOnDimension(field->type, &scan->seen)) return true;
    }
    return false;
}

/** @brief Follow local aliases within their block and recognize inferred result types. */
static bool scanBinding(void *ctx, Stmt *s) {
    CallScan *scan = ctx;
    size_t before = scan->names.len;
    if (!astWalkStmtChildren(s, &scan->visit)) return false;
    if (s->kind == ST_BLOCK) scan->names.len = before;
    if (s->kind == ST_VAR) {
        if (scan->tt->hasDependentBounds && localDimension(scan, s->u.var.ann)) return false;
        Expr *init = s->u.var.init;
        if (init && !s->u.var.ann && init->kind == EX_METHOD && opaqueBinding(scan, init->u.method.recv))
            return false;
        if (opaqueBinding(scan, init)) *(const char **)vecPush(&scan->names) = s->u.var.name;
    }
    return true;
}

/** @brief Scan only when a callback or dependent array could require a concrete body. */
static bool needsCallInstance(Checker *c, FuncDef *f) {
    CallScan scan = {.visit = {scanInvocation, scanBinding, &scan}, .func = f, .tt = c->tt};
    vecInit(&scan.seen, c->arena, sizeof(const void *));
    bool fields = false;
    vecInit(&scan.names, c->arena, sizeof(const char *));
    for (size_t i = 0; i < f->params.len; i++) {
        Param *param = *(Param **)vecAt(&f->params, i);
        Type *t = ttBase(param->type);
        if (t && t->kind == TY_PARAM) *(const char **)vecPush(&scan.names) = param->name;
        if (t && t->kind == TY_GENERIC && t->sdef && ttArgsHaveParam(&t->targs)) fields = true;
    }
    return (fields || scan.names.len || c->tt->hasDependentBounds) && !scanBinding(&scan, f->body);
}

/**
 * @brief Resolve every type named in a signature, in place.
 *
 * Runs before any function body is checked, so later checking does not have to resolve type names.
 * The type names in a signature belong to the file that declares it, so they are resolved under
 * that file's context (`FuncDef.ctx`).
 *
 * @param c  Checker (type table and the module context used for resolution).
 * @param f  Function whose parameter and return types are resolved in place.
 */
void resolveSignature(Checker *c, FuncDef *f) {
    /* A module-level initializer can call a receiverless function before
     * the later method-body and protocol checks run. */
    if (f->owner && (!f->params.len || strcmp((*(Param **)vecAt(&f->params, 0))->name, "self")))
        anSetIsAssoc(f, true);
    /* A generic method of a generic owner needs both sets of names in
     * its signature, its checked body and the specialization cache. Keep
     * method formals first and bind the suffix from the receiver. */
    if (f->owner && f->owner->typeParams.len &&
        f->typeParams.len && funcIsMethod(f)) {
        Vec names;
        vecInit(&names, c->arena, sizeof(const char *));
        for (size_t i = 0; i < f->typeParams.len; ++i)
            *(const char **)vecPush(&names) = *(const char **)vecAt(&f->typeParams, i);
        for (size_t i = 0; i < f->owner->typeParams.len; ++i) {
            const char *name = *(const char **)vecAt(&f->owner->typeParams, i);
            for (size_t j = 0; j < f->typeParams.len; ++j)
                if (!strcmp(name, *(const char **)vecAt(&f->typeParams, j)))
                    ckError(c, f->line, NULL, "method type parameter `%s` shadows a receiver type parameter", name);
            *(const char **)vecPush(&names) = name;
        }
        funcStageBody(f, &names);
    }
    Vec *params = funcTParams(f);
    /* The type names in a signature belong to the file that declares it, so they are
     * resolved under that file's context (`FuncDef.ctx`), not the entry file's. */
    Ctx *savedCtx = c->ctx;
    if (f->ctx) c->ctx = f->ctx;
    /* The names in a signature are resolved in the scope of the file that wrote it:
     * inside a module a bare name never means a declaration of the entry file. */
    const char *savedModName = c->tt->curModName;
    c->tt->curModName = f->modName;

    for (size_t i = 0; i < f->params.len; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        p->type = ttResolve(c->tt, c->ctx, p->type, p->line, params);
    }
    /* A shared template cannot give 'let result = f(x)' one type when
     * different callbacks return different types. Likewise a const array
     * may be sliced, indexed or forwarded to another template. Check each
     * concrete length rather than the symbolic sentinel. */
    if (!f->stagedBody && params && params->len && f->body &&
        (!f->owner || !f->typeParams.len || (funcIsMethod(f) && !f->owner->typeParams.len)) &&
        (f->constParams.len || needsCallInstance(c, f)))
        funcStageBody(f, NULL);
    /* Keep the bottom type out of value layouts and foreign signatures. */
    if (f->ret && f->ret->kind == TY_UNRESOLVED && f->ret->name && !strcmp(f->ret->name, "never") &&
        !f->ret->mut && !f->ret->targs.len) {
        if (!f->body || f->isExtern || f->isExport || f->isBuiltin || planIsCoro(f))
            ckErrorAt(c, f->line, f->nameSpan, NULL, "`never` requires a native function body");
        f->ret = c->tt->tNever;
    } else if (f->ret) f->ret = ttResolve(c->tt, c->ctx, f->ret, f->line, params);
    if (f->ret && ttIs(f->ret, "void")) f->ret = NULL;
    if (c->tt->hasDependentBounds && !f->stagedBody &&
        params && params->len && f->body) {
        Vec seen;
        vecInit(&seen, c->arena, sizeof(const void *));
        bool dependent = dependsOnDimension(f->ret, &seen);
        for (size_t i = 0; !dependent && i < f->params.len; ++i)
            dependent = dependsOnDimension((*(Param **)vecAt(&f->params, i))->type, &seen);
        if (dependent) funcStageBody(f, NULL);
    }
    /* A direct native MIR parameter may borrow the caller's ticket for the
     * duration of the call. MIR checks all its uses and proves completion
     * separately. Results, embedded handles and foreign signatures retain R6.
     *
     * Skipped for the protocol methods synthesized by `ckThreadsSetup`/`coroSetup`: their
     * parameters *are* the markers, and they exist exactly to give those types their
     * operations -- validating them would refuse the compiler's own protocol. The guard is the
     * plan number, not a name: a synthesized method has one, a declared one cannot. */
    if (planProvider(f) == 0) {
        CheckOrigin saved = c->origin;
        for (size_t i = 0; i < f->params.len; i++) {
            Param *p = *(Param **)vecAt(&f->params, i);
            Type *t = p->type;
            if (f->body && !f->isExtern && !f->isExport && !f->isBuiltin &&
                !planIsCoro(f) && t && t->kind == TY_GENERIC && c->completionType && t->sdef == c->completionType &&
                t->targs.len == 1)
                t = *(Type **)vecAt(&t->targs, 0);
            c->origin = (CheckOrigin){c->ctx, p->line, p->nameSpan};
            ckValidateThreadType(c, t, p->line);
        }
        c->origin = (CheckOrigin){c->ctx, f->line, f->nameSpan};
        ckValidateThreadType(c, f->ret, f->line);
        c->origin = saved;
    }
    c->ctx = savedCtx;
    c->tt->curModName = savedModName;
}

/**
 * @brief Compare the resolved C parameter and result types for one shared linker symbol.
 *
 * Declarations from different modules may use different local parameter
 * names. Their effect contracts are checked separately after this comparison.
 */
static bool sameExternSignature(FuncDef *a, FuncDef *b) {
    if (!a->isExtern || !b->isExtern) return false;
    if (a->params.len != b->params.len) return false;
    if (!a->ret || !b->ret || !ttEquals(a->ret, b->ret)) return false;
    for (size_t i = 0; i < a->params.len; i++) {
        Param *pa = *(Param **)vecAt(&a->params, i);
        Param *pb = *(Param **)vecAt(&b->params, i);
        if (!pa->type || !pb->type || !ttEquals(pa->type, pb->type)) return false;
    }
    return true;
}

/** @brief Compare effective promises after defaults and the shorthand have been expanded. */
static const char *externEffectDifference(const FuncDef *a, const FuncDef *b) {
    if (a->hasEffects != b->hasEffects) return "effects";
    if (a->extAddrMask != b->extAddrMask) return "Addr";
    if (a->extContMask != b->extContMask) return "Cont";
    if (a->extRetFresh != b->extRetFresh) return "Ret";
    if (a->extOwned != b->extOwned) return "Owned";
    if (a->extEnds != b->extEnds) return "Ends";
    if (a->extNoTrap != b->extNoTrap) return "Trap";
    if (a->extThreadMask != b->extThreadMask) return "Thread";
    return NULL;
}

/** @brief Require one type and one effect contract for a C symbol, independently of module order. */
static void checkExternPair(Checker *c, FuncDef *first, FuncDef *second) {
    Ctx *ctx = second->ctx ? second->ctx : c->ctx;
    const char *message;
    if (!sameExternSignature(first, second)) {
        message = arenaPrintf(ctx->arena, "duplicate function `%s` has conflicting C signatures", second->name);
    } else {
        const char *key = externEffectDifference(first, second);
        if (!key) return;
        const char *detail = !strcmp(key, "effects") ? "one declaration omits `effects`" :
                             arenaPrintf(ctx->arena, "`%s` differs", key);
        message = arenaPrintf(ctx->arena, "conflicting effects for C function `%s` (%s)", second->name, detail);
    }
    DiagLabel *previous = arenaAlloc(ctx->arena, sizeof *previous);
    *previous = (DiagLabel){.source = first->ctx ? first->ctx : c->ctx,
        .location = {.line = first->line, .span = first->nameSpan, .msg = "first declaration here"}};
    ctxReport(ctx, (Diag){.line = second->line, .span = second->nameSpan, .related = previous,
        .category = "semantic", .code = "E0200", .msg = message,
        .note = "Import a single declaration or make all declarations of this symbol agree."});
}

/**
 * @brief Enforce module ownership once per block, even for empty and specialized implementations.
 *
 * The type declaration carries the home module. Its synthetic operator or
 * instance holder may have no module at all. Traits keep their orphan rule,
 * and primitives and prelude types have no user module to qualify.
 */
static bool implHomeAllowed(Checker *c, ImplDef *im, Type *t) {
    const char *defining = t->edef ? t->edef->modName : t->sdef ? t->sdef->modName : NULL;
    bool own = sameModule(im->modName, defining);
    TraitDef *tr = planImplTrait(im);
    if (tr) {
        if (own || sameModule(im->modName, tr->modName)) return true;
        ctxErrorAt(im->ctx ? im->ctx : c->ctx, im->line, im->targetSpan,
                   "Implement a trait in the module that declares the trait, or in the one"
                   " that declares the type.",
                   "`impl %s for %s` is an orphan: module `%s` declares neither",
                   DN(tr), typeStr(c, t), im->modName ? im->modName : "this file");
        return false;
    }
    if (t->edef ? t->edef->reserved : !t->sdef || t->sdef->reserved) return true;
    if (im->isExt != own) return true;
    Ctx *saved = c->ctx;
    if (im->ctx) c->ctx = im->ctx;
    if (own) {
        ckErrorAt(c, im->line, im->targetSpan,
                  "Drop `@ext` in the module that declares the type.",
                  "`@ext` on an impl block of the type's own module");
    } else {
        ckErrorAt(c, im->line, im->targetSpan,
                  "Name the imported type as `impl module::Type` or mark the block `@ext`.",
                  "this `impl` extends a type of module `%s`", defining ? defining : "this file");
    }
    c->ctx = saved;
    return false;
}

/** @brief Instantiate a generic right operand before comparing an instance extension. */
static Type *overloadOperand(Checker *c, FuncDef *method, Type *instance) {
    Type *rhs = (*(Param **)vecAt(&method->params, 1))->type;
    if (instance && method->owner == instance->sdef)
        rhs = ttSubstitute(c->tt, rhs, &instance->sdef->typeParams, &instance->targs);
    return ttBase(rhs);
}

/** @brief Reject overlapping method names, retaining distinct right-operand overloads. */
static void checkMethodPair(Checker *c, StructDef *sd, FuncDef *first, FuncDef *next, Type *instance) {
    if (strcmp(first->name, next->name)) return;
    bool op = isOverloadableOp(first->name) && first->params.len == next->params.len && first->params.len >= 2;
    Type *operand = op ? overloadOperand(c, next, instance) : NULL;
    if (op) {
        Type *other = overloadOperand(c, first, instance);
        /* Within one module preserve the existing declaration rule. Across
         * providers, neither may shadow the other through a writable view:
         * call resolution also admits that argument to a read-only method. */
        if (instance || !sameModule(first->modName, next->modName)) {
            other = ttViewReadonly(c->tt, other);
            operand = ttViewReadonly(c->tt, operand);
        }
        if (!ttEquals(other, operand)) return;
    }
    Ctx *saved = c->ctx;
    if (next->ctx) c->ctx = next->ctx;
    const char *note = arenaPrintf(c->arena, "the first declaration is at %s:%d",
                                   first->ctx ? first->ctx->path : "this file", first->line);
    if (op)
        ckErrorAt(c, next->line, next->nameSpan, note, "struct `%s` has two `%s` for `%s`",
                  DN(sd), next->name, typeStr(c, operand));
    else
        ckErrorAt(c, next->line, next->nameSpan, note, "struct `%s` has duplicate method `%s`",
                  DN(sd), next->name);
    c->ctx = saved;
}

/**
 * @brief Reject foreign methods that would hide a member through the more specific instance holder.
 *
 * Compare both directions after all blocks have been attached. Only the
 * defining module can intentionally specialize its own generic method.
 */
static void checkInstanceMethods(Checker *c, StructDef *holder, FuncDef *method) {
    Type *instance = holder->type;
    if (!instance || instance->kind != TY_GENERIC || !instance->sdef) return;
    StructDef *body = instance->sdef;
    if (ttIsViewType(instance) && !strcmp(method->name, "len")) {
        Ctx *saved = c->ctx;
        if (method->ctx) c->ctx = method->ctx;
        ckErrorAt(c, method->line, method->nameSpan, NULL,
                  "cannot override the length of a slice");
        c->ctx = saved;
        return;
    }
    if (body == holder || body->reserved) return;
    bool extension = !sameModule(body->modName, method->modName);
    if (extension && findField(body, method->name)) {
        Ctx *saved = c->ctx;
        if (method->ctx) c->ctx = method->ctx;
        ckErrorAt(c, method->line, method->nameSpan, NULL,
                  "`%s.%s`: a field and a method cannot share a name", DN(body), method->name);
        c->ctx = saved;
    }
    for (size_t i = 0; i < body->methods.len; i++) {
        FuncDef *generic = *(FuncDef **)vecAt(&body->methods, i);
        if (extension)
            checkMethodPair(c, body, generic, method, instance);
        else if (!sameModule(body->modName, generic->modName))
            checkMethodPair(c, body, method, generic, instance);
    }
}

/**
 * @brief Reject duplicate names among module-level declarations.
 *
 * Names are looked up in the scope table by string, so a duplicate silently shadows the other
 * definition instead of being reported; each declaration kind is compared separately so the
 * diagnostic can name the conflicting pair. The error is reported at the line of the later
 * declaration.
 *
 * @param c  Checker.
 */
static void checkDeclarations(Checker *c) {
    Module *m = c->m;

    /* Duplicate struct and function names. */
    for (size_t i = 0; i < m->structs.len; i++) {
        if (i + 8 < m->structs.len) __builtin_prefetch(*(StructDef **)vecAt(&m->structs, i + 8), 0, 0);
        StructDef *a = *(StructDef **)vecAt(&m->structs, i);
        for (size_t j = i + 1; j < m->structs.len; j++) {
            StructDef *b = *(StructDef **)vecAt(&m->structs, j);
            if (strcmp(a->name, b->name) == 0) {
                Ctx *saved = c->ctx;
                if (b->ctx) c->ctx = b->ctx;
                ckErrorAt(c, b->line, b->nameSpan,
                        (a->reserved || b->reserved)
                            ? "It comes from stdlib/prelude.extc and is part of the language contract."
                            : NULL,
                        (a->reserved || b->reserved)
                            ? "`%s` is a reserved definition and cannot be redefined"
                            : "duplicate struct `%s`", b->name);
                c->ctx = saved;
            }
        }
    }
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *a = *(FuncDef **)vecAt(&m->funcs, i);
        for (size_t j = ckNextFunction(c, i); j != SIZE_MAX; j = ckNextFunction(c, j)) {
            FuncDef *b = *(FuncDef **)vecAt(&m->funcs, j);
            if (strcmp(a->name, b->name) == 0) {
                if (a->isExtern && b->isExtern) {
                    checkExternPair(c, a, b);
                    continue;
                }
                Ctx *saved = c->ctx;
                if (b->ctx) c->ctx = b->ctx;
                ckErrorAt(c, b->line, b->nameSpan,
                        (a->reserved || b->reserved)
                            ? "It comes from stdlib/prelude.extc and is part of the language contract."
                            : NULL,
                        (a->reserved || b->reserved)
                            ? "`%s` is a reserved definition and cannot be redefined"
                            : "duplicate function `%s`", b->name);
                c->ctx = saved;
            }
        }
    }

    /* Duplicate field names, duplicate method names, and a method that collides with
     * a field of the same struct (the field would become unreachable). */
    for (size_t i = 0; i < m->structs.len; i++) {
        if (i + 8 < m->structs.len) __builtin_prefetch(*(StructDef **)vecAt(&m->structs, i + 8), 0, 0);
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        for (size_t j = 0; j < sd->fields.len; j++) {
            if (j + 8 < sd->fields.len) __builtin_prefetch(*(FieldDef **)vecAt(&sd->fields, j + 8), 0, 0);
            FieldDef *fa = *(FieldDef **)vecAt(&sd->fields, j);
            for (size_t k = j + 1; k < sd->fields.len; k++) {
                FieldDef *fb = *(FieldDef **)vecAt(&sd->fields, k);
                if (strcmp(fa->name, fb->name) == 0)
                    ckError(c, fb->line, NULL, "struct `%s` has duplicate field `%s`",
                            DN(sd), fb->name);
            }
        }
        for (size_t j = 0; j < sd->methods.len; j++) {
            if (j + 8 < sd->methods.len) __builtin_prefetch(*(FuncDef **)vecAt(&sd->methods, j + 8), 0, 0);
            FuncDef *ma = *(FuncDef **)vecAt(&sd->methods, j);
            /* Only the prelude's slice descriptor exposes its ABI length
             * through a method as well. Its immutable word remains readable. */
            bool extent = !strcmp(ma->name, "len") && !strcmp(sd->name, "slice") &&
                          !planBuiltinHolder(sd);
            if (!extent && findField(sd, ma->name)) {
                Ctx *saved = c->ctx;
                if (ma->ctx) c->ctx = ma->ctx;
                ckErrorAt(c, ma->line, ma->nameSpan, NULL, "`%s.%s`: a field and a method cannot share a name",
                        DN(sd), ma->name);
                c->ctx = saved;
            }
            for (size_t k = j + 1; k < sd->methods.len; k++)
                checkMethodPair(c, sd, ma, *(FuncDef **)vecAt(&sd->methods, k), NULL);
            if (planBuiltinHolder(sd)) checkInstanceMethods(c, sd, ma);
        }
    }

    /* Duplicate type names, duplicate variant names, and a type with no variants
     * (there would be no value of it to construct). */
    for (size_t i = 0; i < m->types.len; i++) {
        if (i + 8 < m->types.len) __builtin_prefetch(*(TypeDef **)vecAt(&m->types, i + 8), 0, 0);
        TypeDef *a = *(TypeDef **)vecAt(&m->types, i);
        for (size_t j = i + 1; j < m->types.len; j++) {
            TypeDef *b = *(TypeDef **)vecAt(&m->types, j);
            if (strcmp(a->name, b->name) == 0)
                ckError(c, b->line, NULL, "duplicate type `%s`", b->name);
        }
        if (!a->scalarName && !a->members && !a->aliasTarget && a->variants.len == 0)
            ckError(c, a->line, NULL, "type `%s` has no variants", a->name);
        for (size_t j = 0; j < a->variants.len; j++) {
            if (j + 8 < a->variants.len) __builtin_prefetch(*(Variant **)vecAt(&a->variants, j + 8), 0, 0);
            Variant *va = *(Variant **)vecAt(&a->variants, j);
            for (size_t k = j + 1; k < a->variants.len; k++) {
                Variant *vb = *(Variant **)vecAt(&a->variants, k);
                if (strcmp(va->name, vb->name) == 0)
                    ckError(c, vb->line, NULL, "type `%s` has duplicate variant `%s`",
                            a->name, vb->name);
            }
        }
    }

    /* A struct and a type share one namespace, so they may not collide either. */
    for (size_t i = 0; i < m->structs.len; i++) {
        if (i + 8 < m->structs.len) __builtin_prefetch(*(StructDef **)vecAt(&m->structs, i + 8), 0, 0);
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        /* Synthetic method holders share their enum or nominal scalar's declaration name. */
        if (planBuiltinHolder(sd) && sd->type && sd->type->edef) continue;
        for (size_t j = 0; j < m->types.len; j++) {
            if (j + 8 < m->types.len) __builtin_prefetch(*(TypeDef **)vecAt(&m->types, j + 8), 0, 0);
            TypeDef *td = *(TypeDef **)vecAt(&m->types, j);
            if (strcmp(sd->name, td->name) == 0)
                ckError(c, td->line, NULL, "`%s` is already a struct", DN(td));
        }
    }
    /* `impl Trait for Type`: do the signatures agree?
     *
     * This runs here rather than at attachment because comparing types requires them to be
     * **resolved** -- `Self` in a trait body is one name away from the implementing type, and
     * `ttSubstitute` is the existing machinery for exactly that substitution. The pair itself
     * (which trait, which type) was recorded at attachment, so nothing is looked up twice. */
    for (size_t i = 0; i < m->impls.len; i++) {
        if (i + 8 < m->impls.len) __builtin_prefetch(*(ImplDef **)vecAt(&m->impls, i + 8), 0, 0);
        ImplDef *im = *(ImplDef **)vecAt(&m->impls, i);
        if (!planImplTrait(im) || !planImplTarget(im)) continue;
        Vec selfParams, selfArgs;
        vecInit(&selfParams, c->arena, sizeof(const char *));
        vecInit(&selfArgs,   c->arena, sizeof(Type *));
        *(const char **)vecPush(&selfParams) = "Self";
        *(Type **)vecPush(&selfArgs) = planImplTarget(im);
        /* `impl Codec<i64> for box`: the trait's **own** parameters substitute through the same
         * pair of parallel lists, so a declared signature that mentions `T` is compared against
         * the implementation as `i64`. Without this the conformance check compared `T` with `i64`
         * and rejected every explicit-parameter trait. */
        for (size_t pi = 0; pi < im->traitArgs.len && pi < planImplTrait(im)->typeParams.len; pi++) {
            *(const char **)vecPush(&selfParams) =
                *(const char **)vecAt(&planImplTrait(im)->typeParams, pi);
            /* Resolved, not as written: the parser hands back an unresolved `i64`, and substituting
             * that in produces a look-alike node that `ttEquals` (interning identity) rejects --
             * the check then reported "is `i64`, but the trait declares `i64`". */
            *(Type **)vecPush(&selfArgs) =
                *(Type **)vecAt(&im->traitArgs, pi);
        }
        for (size_t k = 0; k < planImplTrait(im)->methods.len; k++) {
            if (k + 8 < planImplTrait(im)->methods.len) __builtin_prefetch(*(FuncDef **)vecAt(&planImplTrait(im)->methods, k + 8), 0, 0);
            FuncDef *want = *(FuncDef **)vecAt(&planImplTrait(im)->methods, k);
            FuncDef *have = NULL;
            for (size_t j = 0; j < im->methods.len && !have; j++) {
                FuncDef *cand = *(FuncDef **)vecAt(&im->methods, j);
                if (strcmp(cand->name, want->name) == 0) have = cand;
            }
            if (!have) continue;            /* absence was reported at attachment */
            Ctx *savedCtx = c->ctx;
            if (have->ctx) c->ctx = have->ctx;
            if (funcIsMethod(want) != funcIsMethod(have) ||
                want->params.len != have->params.len) {
                ckErrorAt(c, have->line, have->nameSpan,
                        "The implementation repeats the trait's signature exactly, including"
                        " whether the method takes a receiver.",
                        "`%s`: `%s` does not match the signature the trait declares",
                        planImplTrait(im)->name, want->name);
                c->ctx = savedCtx;
                continue;
            }
            for (size_t j = 0; j < want->params.len; j++) {
                Param *wp = *(Param **)vecAt(&want->params, j);
                Param *hp = *(Param **)vecAt(&have->params, j);
                /* Substitute only when the type actually mentions a parameter: `ttEquals` is
                 * interning identity, and rebuilding `i64` through `ttSubstitute` produces a
                 * look-alike node that would never compare equal (found by a false positive on
                 * the positive case). */
                Type  *wantT = mentionsParam(wp->type)
                             ? ttSubstitute(c->tt, wp->type, &selfParams, &selfArgs)
                             : wp->type;
                if (!ttEquals(wantT, hp->type) || wp->receives != hp->receives)
                    ckErrorAt(c, hp->line, hp->nameSpan,
                            "A trait method's parameter types are part of the contract and must"
                            " match exactly (`Self` stands for the implementing type).",
                            "`%s`: parameter %zu of `%s` is `%s`, but the trait declares `%s`",
                            planImplTrait(im)->name, j + 1, want->name,
                            typeStr(c, hp->type), typeStr(c, wantT));
            }
            Type *wantR = want->ret && mentionsParam(want->ret)
                        ? ttSubstitute(c->tt, want->ret, &selfParams, &selfArgs)
                        : want->ret;
            Type *haveR = have->ret;
            if (!ttEquals(wantR, haveR))
                ckErrorAt(c, have->line, have->nameSpan,
                        "A trait method's return type is part of the contract and must match"
                        " exactly (`Self` stands for the implementing type).",
                        "`%s`: `%s` returns `%s`, but the trait declares `%s`",
                        planImplTrait(im)->name, want->name, typeStr(c, haveR), typeStr(c, wantR));
            c->ctx = savedCtx;
        }
    }

}

/**
 * @brief Is this expression something a call site can copy verbatim into an argument slot?
 *
 * Default values travel to the call site, so they may not read the callee's locals or the
 * caller's state: only literals (and a conversion or a negation of one) qualify. The rule is
 * also what makes copying safe -- a constant has no plan facts that differ between two uses.
 *
 * @param e  Expression written after `=` in a parameter list.
 * @return   `true` when the value is a compile-time constant.
 */
static bool defaultIsConstant(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STR: return true;
    case EX_UN:   return defaultIsConstant(e->u.un.operand);
    case EX_CONV: return defaultIsConstant(e->u.conv.operand);
    default:      return false;
    }
}

/** @brief Require the owner with exactly its own type parameters. */
static bool protocolOwner(Type *t, StructDef *owner) {
    if (!t || t->sdef != owner || (t->kind != TY_STRUCT && t->kind != TY_GENERIC)) return false;
    if (owner->typeParams.len != t->targs.len) return false;
    for (size_t i = 0; i < owner->typeParams.len; i++) {
        Type *param = *(Type **)vecAt(&t->targs, i);
        if (param->kind != TY_PARAM || strcmp(param->name, *(const char **)vecAt(&owner->typeParams, i)))
            return false;
    }
    return true;
}

/**
 * @brief Select a unique accessible count factory supplied by the buffer's defining module.
 *
 * External extensions can add named functions, but cannot change the meaning of an
 * existing `new T[n]`. Check the template return type, so an incidental `buf<u8>`
 * result does not become a factory even when T happens to be u8 at this call.
 */
FuncDef *ckBufferConstructor(Checker *c, Expr *site, StructDef *owner) {
    const char *home = ttExpressionModule(site, c->curFunc ? c->curFunc->modName : c->tt->curModName);
    FuncDef *ctor = NULL;
    bool hidden = false;
    for (size_t i = 0; i < owner->methods.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&owner->methods, i);
        if (!f || !anIsAssoc(f) || f->isComptime || f->typeParams.len ||
            !sameModule(f->modName, owner->modName) || f->params.len != 1 ||
            !protocolOwner(f->ret, owner)) continue;
        Param *arg = *(Param **)vecAt(&f->params, 0);
        if (!ttEquals(arg->type, c->tI64)) continue;
        if (f->isPrivate && !sameModule(home, f->modName)) {
            hidden = true;
            continue;
        }
        if (ctor) {
            ckErrorAt(c, site->line, site->span,
                      "Call the intended factory explicitly instead of using `new T[n]`.",
                      "ambiguous `@buffer` constructor for `%s` (`%s` and `%s`)",
                      DN(owner), ctor->name, f->name);
            return NULL;
        }
        ctor = f;
    }
    if (!ctor) {
        const char *note = arenaPrintf(c->arena,
            "Define a visible associated function such as `fn withCap(n: i64) -> %s<%s>` in the type's module.",
            DN(owner), *(const char **)vecAt(&owner->typeParams, 0));
        ckErrorAt(c, site->line, site->span, note, hidden ?
                  "`@buffer` constructor for `%s` is private" :
                  "`%s` is marked `@buffer` but has no one-argument constructor with the required signature",
                  DN(owner));
    }
    return ctor;
}

/** @brief Describe a protocol's full signature without relying on its surface spelling. */
static const char *protocolSignatureHint(Checker *c, FuncDef *method, unsigned role) {
    const char *shape = role & RP_EMPTY ? "() -> T"
                      : role & RP_SWAP ? "(self: mut ref T, other: mut ref T)"
                      : role & RP_RELEASE ? "(self: mut ref T)"
                      : role & RP_TAKE ? "(self: mut ref T) -> T"
                      : role & RP_FROM ? "(value: Source) -> T"
                      : "(self: ref T) -> T";
    return arenaPrintf(c->arena,
                       "Write `fn %s%s` with T equal to the enclosing type, including its type parameters.",
                       method->name, shape);
}

/**
 * @brief Check the shape of a method: where it is declared and what `self` is.
 *
 * Methods declared in a type or attached through `impl` have an owner. A free function may
 * neither declare a `self` parameter nor define an equality operator.
 *
 * @param c  Checker.
 * @param f  Function to check; `f->owner` is NULL for a free function.
 */
static void checkMethodShapeCore(Checker *c, FuncDef *f);

/** @brief Validate a function's declaration under its own source context and restore the importer. */
static void checkMethodShape(Checker *c, FuncDef *f) {
    Ctx *saved = c->ctx;
    if (f->ctx) c->ctx = f->ctx;
    checkMethodShapeCore(c, f);
    c->ctx = saved;
}

/** @brief Validate default arguments, receiver permissions and protocol signatures before body checks. */
static void checkMethodShapeCore(Checker *c, FuncDef *f) {
    /* Default values (`t: bool = false`): a call may leave out the tail of the parameter list,
     * so the defaults have to form a suffix, and they have to be constants the call site can
     * copy. Both rules are checked here, before any body is looked at, so the diagnostics do not
     * depend on which arguments some call happens to pass. */
    bool sawDefault = false;
    for (size_t i = 0; i < f->params.len; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        if (p->dflt) {
            sawDefault = true;
            if (i == 0 && f->owner && strcmp(p->name, "self") == 0)
                ckErrorAt(c, p->line, p->nameSpan, NULL, "`self` cannot have a default value");
            else if (!defaultIsConstant(p->dflt))
                ckErrorAt(c, p->line, p->nameSpan,
                        "the value is copied into every call that leaves the argument out, so it "
                        "may not read anything: a literal (or a conversion or negation of one) is "
                        "the whole language here",
                        "a default value must be a compile-time constant");
        } else if (sawDefault && !(f->packName && i + 1 == f->params.len)) {
            ckErrorAt(c, p->line, p->nameSpan,
                    "a positional call omits arguments at the end only, so every parameter after the "
                    "first one with a default value needs one too",
                    "parameter `%s` comes after a parameter with a default value, so it needs one "
                    "too", p->name);
        }
    }

    if (!f->owner) {
        /* A free function has no receiver, so it may not take `self`. */
        if (strcmp(f->name, "==") == 0 || strcmp(f->name, "!=") == 0)
            ckErrorAt(c, f->line, f->nameSpan, "an operator is a method, so it must be declared inside a `struct`",
                    "operator `%s` must be defined inside a `struct`", f->name);
        for (size_t i = 0; i < f->params.len; i++) {
            Param *p = *(Param **)vecAt(&f->params, i);
            if (strcmp(p->name, "self") == 0)
                ckErrorAt(c, p->line, p->nameSpan, "methods must be declared inside their `struct`",
                        "`self` is only allowed in a method declared inside a `struct`");
        }
        return;
    }

    Param *p0 = f->params.len ? *(Param **)vecAt(&f->params, 0) : NULL;
    if (p0 && !strcmp(p0->name, "self")) {
        if (f->isComptime)
            ckErrorAt(c, f->line, f->nameSpan, "Use a receiverless associated function such as T::literal(bytes).",
                      "`comptime` goes on a free function, not on a method with self");
        /* Compare the struct definition rather than the type node: the `self` of a
         * method on a generic struct is written `ref Pair<A, B>`, so its type node
         * is not the same pointer as the owner's type. */

        Type *sb = ttBase(p0->type);
        /* A builtin scalar has no `sdef` to compare against, so its holder is matched by the
         * type it stands for (`impl i64` -> `self: ref i64`). Every other owner is a real
         * declaration and is matched by definition, which is also what lets a generic method
         * write `ref Pair<A, B>` and still belong to `Pair`. */
        bool selfOk = planBuiltinHolder(f->owner)
                        ? (p0->type->kind == TY_REF && p0->type->inner == f->owner->type)
                        : (p0->type->kind == TY_REF && sb && sb->sdef == f->owner);
        /* A mutating view method needs write permission on the element
         * storage as well as the descriptor. Keep ordinary ref parameters
         * invariant and leave the read-only specialization untouched. */
        if (selfOk && p0->type->mut &&
            ttIsViewType(p0->type->inner) && !p0->type->inner->mut)
            p0->type->inner = ttViewMut(c->tt, p0->type->inner, true);
        if (!selfOk)
            ckErrorAt(c, p0->line, p0->nameSpan, NULL, "`self` of `%s.%s` must be `ref %s`",
                    DN(f->owner), f->name, DN(f->owner));
    }
    for (size_t i = 1; i < f->params.len; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        if (strcmp(p->name, "self") == 0)
            ckErrorAt(c, p->line, p->nameSpan, NULL, "`self` must be the first parameter");
    }

    if (f->invalidates) {
        Param *self = f->params.len ? *(Param **)vecAt(&f->params, 0) : NULL;
        Type *backing = NULL;
        for (size_t j = 0; f->owner && j < f->owner->fields.len; j++) {
            FieldDef *field = *(FieldDef **)vecAt(&f->owner->fields, j);
            if (!strcmp(field->name, f->invalidates)) backing = field->type;
        }
        if (!self || strcmp(self->name, "self") || self->type->kind != TY_REF ||
            !self->type->mut || self->type->nullable || !f->body ||
            !backing || ((!ttIsViewType(backing) || !backing->mut) &&
                         !(f->checkedInvalidation && backing->kind == TY_ARRAY && !f->owner->frozen)))
            ckErrorAt(c, f->line, f->nameSpan, NULL, "@invalidates requires mut ref self and a mut slice field or checked native array (%s)", f->invalidates);
    }
    if (f->owner->displayMethod == f || f->displaysOwner) {
        Type *recv = p0 ? p0->type : NULL;
        bool scalar = f->owner->type && f->owner->type->scalarBase;
        bool valid = recv && !strcmp(p0->name, "self") && recv->kind == TY_REF &&
            !recv->mut && !recv->nullable && !p0->dflt && f->body && !f->typeParams.len &&
            (scalar ? recv->inner == f->owner->type : protocolOwner(recv->inner, f->owner));
        bool view = f->params.len == 1 && f->ret && !f->ret->mut && ttEquals(f->ret, c->tSliceU8);
        Param *sink = f->params.len == 2 ? *(Param **)vecAt(&f->params, 1) : NULL;
        Type *out = sink ? sink->type : NULL;
        bool writer = out && !sink->dflt && out->kind == TY_REF &&
            out->mut && !out->nullable && out->inner && out->inner->kind == TY_ARRAY &&
            out->inner->asize > 0 && ttEquals(out->inner->inner, ttFromName(c->tt, "u8")) &&
            ttEquals(f->ret, c->tI64);
        if (!valid || (!view && !writer))
            ckErrorAt(c, f->line, f->nameSpan,
                      "A bounded writer may take a second parameter out: mut ref [N]u8 and return i64.",
                      "@display requires fn %s(self: ref %s) -> slice<u8>", f->name, DN(f->owner));
    }
    unsigned role = f->resourceProtocol;
    if (role) {
        size_t count = role & RP_EMPTY ? 0 : role & RP_SWAP ? 2 : 1;
        bool mut = (role & (RP_TAKE | RP_SWAP | RP_RELEASE)) != 0;
        bool valid = f->params.len == count && f->body && !f->typeParams.len;
        if (role & (RP_SWAP | RP_RELEASE)) valid &= !f->ret || f->ret->kind == TY_VOID;
        else valid &= protocolOwner(f->ret, f->owner);
        for (size_t j = 0; valid && j < count; j++) {
            Param *arg = *(Param **)vecAt(&f->params, j);
            Type *t = arg->type;
            if (role & RP_FROM) {
                valid = strcmp(arg->name, "self") && !arg->dflt && t->sdef != f->owner;
                for (size_t k = 0; k < f->owner->conversions.len; k++) {
                    FuncDef *prev = *(FuncDef **)vecAt(&f->owner->conversions, k);
                    if (prev == f) break;
                    if (prev->params.len == 1 && ttEquals(t, (*(Param **)vecAt(&prev->params, 0))->type))
                        ckErrorAt(c, f->line, f->nameSpan, NULL, "duplicate @from source for %s", f->owner->name);
                }
            } else {
                valid = (j || !strcmp(arg->name, "self")) && !arg->dflt && t->kind == TY_REF &&
                        t->mut == mut && !t->nullable && protocolOwner(t->inner, f->owner);
                if (valid && f->ret && f->ret->kind != TY_VOID) valid = ttEquals(t->inner, f->ret);
            }
        }
        if (!valid)
            ckErrorAt(c, f->line, f->nameSpan, protocolSignatureHint(c, f, role),
                      "invalid resource protocol signature for %s.%s", DN(f->owner), f->name);
    }
    checkOperatorSig(c, f);
    checkCtorSig(c, f);
}

/* Does the body allocate (`new`)?
 *
 * The answer decides whether the function needs a home arena of its own. It is a
 * pure syntax walk, so it can run before any type is known, and the arena level of
 * each `new` inside the body is therefore decided on the spot.
 *
 * Returns:
 *   True when the statement contains an allocation or an unknown-length allocation.
 */
/* Does the statement contain an allocation (`new`)?
 *
 * This decides whether a function needs a home arena of its own, and it is a pure syntax
 * walk, so it can answer before any type is known.
 *
 * Params:
 *   s - statement to walk; may be NULL
 *
 * Returns:
 *   True when the statement contains an allocation or an unknown-length allocation.
 */
bool stmtHasNew(Stmt *s);
static void coroFrameLay(Checker *c, FuncDef *f);
static bool hasNewInStmt(void *ctx, Stmt *s);
/**
 * @brief Tell whether an expression contains `new` or `alloc<T>(n)`.
 *
 * The walk goes through `astWalkExprChildren` / `astWalkStmtChildren`, so AST kinds are listed only
 * there.
 *
 * @param ctx  Unused; the walk carries no options.
 * @param e    Expression.
 * @return     Callback convention: false to stop the walk when found, true otherwise.
 */
static bool hasNewInExpr(void *ctx, Expr *e) {
    (void)ctx;
    if (e->kind == EX_NEW) return false;                            /* found */
    /* The buffer primitives are not allocations: `extc_sizeOf` is `sizeof`, `extc_viewOfT` builds
     * a view of storage that already exists, and `elemTake` / `elemDrop` move or drop an element
     * inside a view the container already owns. A container method that only takes elements out
     * (`hashMap::remove`) therefore needs no frame arena of its own -- counting these would give
     * it one plus a destroy chain per call, for nothing. */
    /* A resolved copyInto also writes existing storage. A user function
     * with that spelling may allocate. In either case a child can allocate. */
    if (e->kind == EX_GENCALL && !isBufPrimitiveName(e->u.gencall.name) &&
        planPrimitive(e) != PRIM_COPY) return false;
    AstVisit v = { hasNewInExpr, hasNewInStmt, ctx };
    return astWalkExprChildren(e, &v);
}

/**
 * @brief Statement-side walk callback for `hasNewInExpr`.
 *
 * @param ctx  Walk options, passed through to the expression side.
 * @param s    Statement.
 * @return     Callback convention: false to stop the walk when found, true otherwise.
 */
static bool hasNewInStmt(void *ctx, Stmt *s) {
    AstVisit v = { hasNewInExpr, hasNewInStmt, ctx };
    return astWalkStmtChildren(s, &v);
}
/**
 * @brief Tell whether an expression **allocates fresh storage**.
 *
 * The "buffer written into a binding from an enclosing block" warning
 * asks this narrower question: the storage a call allocates is what piles up, and a call that only
 * borrows (a view over storage the caller already owns) does not.
 *
 * @param e  Expression; NULL returns false.
 * @return   True when some node allocates (`new` or `alloc<T>(n)`).
 */
bool exprContainsNew(Expr *e) {
    if (!e) return false;
    return !hasNewInExpr(NULL, e);
}

/**
 * @brief Tell whether a statement contains `new` or `alloc<T>(n)`.
 *
 * @param s  Statement; NULL returns false.
 * @return   True when it does.
 */
bool stmtHasNew(Stmt *s) {
    if (!s) return false;
    return !hasNewInStmt(NULL, s);
}

/**
 * @brief Whether this node is a call shape that carries a callee.
 *
 * Three call shapes plus two operators: after checking passes, an operator has the same shape as a
 * method call (`planCallee` points at the selected operator method), so every walk that asks for
 * the callee must accept them.
 *
 * @param e  Expression.
 * @return   True when it is a call shape.
 */
bool exprCarriesCallee(const Expr *e) {
    if (!e) return false;
    /* `EX_NEW` carries a callee only when the context asked for a `@buffer` type: then the `new`
     * stands for that type's constructor (`withCap`), so the closures must see the edge -- without
     * it the enclosing function is not marked as pool-making and the generated C passes the wrong
     * zone. An ordinary `new` has no callee and this predicate stays false. */
    return e->kind == EX_CALL || e->kind == EX_METHOD || e->kind == EX_ASSOC ||
           e->kind == EX_BIN || e->kind == EX_UN || e->kind == EX_NEW;
}

/**
 * @brief Whether this node can only be a call (no operators, no `new`).
 *
 * The narrower companion of `exprCarriesCallee`: for questions about a call whose callee is
 * **not resolved**, an operator with no callee is not "unknown" -- it is a builtin arithmetic
 * node with no hidden arguments at all. Treating it as an unresolved call marks the enclosing
 * function's effects incomplete, which turns into false rejections at every call of it.
 *
 * @param e  Expression; NULL allowed.
 * @return   True for `EX_CALL`, `EX_METHOD`, `EX_ASSOC`.
 */
bool exprIsCallKind(const Expr *e) {
    return e && (e->kind == EX_CALL || e->kind == EX_METHOD || e->kind == EX_ASSOC);
}

/* Does this expression, or this statement, mention the binding whose generated-C name is
 * `cname`?
 *
 * Used for one question only: is a parameter ever read?
 *
 * The walk itself lives in `astWalkExprChildren` / `astWalkStmtChildren` (`ast.c`) since
 * 2026-09-26: the AST kinds are listed **once** there, so a new kind cannot be forgotten here.
 * That is not hypothetical -- this question and seven siblings each carried their own copy of
 * the kind list, each ending in `default:`, so `-Wswitch` stayed silent while `EX_SLICE`'s two
 * bounds and `EX_DYN`'s payload went missing from all of them.
 *
 * The comparison is on the *generated* name, so a local that shadows the parameter (which gets
 * `__2` appended) cannot be mistaken for it.
 *
 * A callback returns false to stop the walk; "found" is carried by that early exit. */
typedef struct {
    const char *cname;
    bool source; /* An unexpanded alternative has lexical names and no resolved symbols. */
} CnameCtx;

static bool cnameInStmt(void *ctx, Stmt *s);
static bool cnameInExpr(void *ctx, Expr *e);

/** @brief Visit only arms where a payload binding does not shadow the parameter. */
static bool unboundArms(CnameCtx *c, Expr *subject, Vec *arms) {
    if (subject && !cnameInExpr(c, subject)) return false;
    for (size_t i = 0; i < arms->len; ++i) {
        MatchArm *arm = *(MatchArm **)vecAt(arms, i);
        bool shadowed = false;
        for (size_t j = 0; j < arm->binds.len; ++j) {
            const char *name = *(const char **)vecAt(&arm->binds, j);
            if (name && !strcmp(name, c->cname)) shadowed = true;
        }
        if (!shadowed && arm->body && !cnameInStmt(c, arm->body)) return false;
    }
    return true;
}

/** @brief A local's initializer can still refer to the outer binding. */
static bool unboundBlock(CnameCtx *c, Stmt *block, Expr *tail) {
    if (block->control && block->control->binding && !strcmp(block->control->binding, c->cname))
        return true;
    for (size_t i = 0; i < block->u.block.stmts.len; ++i) {
        Stmt *s = *(Stmt **)vecAt(&block->u.block.stmts, i);
        if (!cnameInStmt(c, s)) return false;
        if (s->kind == ST_VAR && s->u.var.name && !strcmp(s->u.var.name, c->cname)) return true;
    }
    return !tail || cnameInExpr(c, tail);
}

/**
 * @brief Tell whether an expression references the binding whose generated name is `cname`.
 *
 * @param ctx  `CnameCtx *`, carrying the generated name to compare.
 * @param e    Expression.
 * @return     Callback convention: false to stop the walk on a hit, true otherwise.
 */
static bool cnameInExpr(void *ctx, Expr *e) {
    CnameCtx *c = (CnameCtx *)ctx;
    if (e->kind == EX_IDENT) {
        const char *name = c->source ? e->u.ident.name : planCName(e);
        return !name || strcmp(name, c->cname);
    }
    if (c->source) {
        if (e->kind == EX_MATCH) return unboundArms(c, e->u.match_.scrutinee, &e->u.match_.arms);
        if (e->kind == EX_BLOCK && e->u.block_.body && e->u.block_.body->kind == ST_BLOCK)
            return unboundBlock(c, e->u.block_.body, e->u.block_.tail);
        if (e->kind == EX_LAMBDA) {
            for (size_t j = 0; j < e->u.lambda.captures.len; ++j) {
                LamCap *cap = *(LamCap **)vecAt(&e->u.lambda.captures, j);
                if (!strcmp(cap->name, c->cname)) return false;
            }
            for (size_t j = 0; j < e->u.lambda.params.len; ++j) {
                Param *p = *(Param **)vecAt(&e->u.lambda.params, j);
                if (p->name && !strcmp(p->name, c->cname)) return true;
            }
        }
    }
    AstVisit v = { cnameInExpr, cnameInStmt, ctx };
    return astWalkExprChildren(e, &v);
}

/**
 * @brief Statement-side walk callback for `cnameInExpr`.
 *
 * @param ctx  `CnameCtx *`, carrying the generated name to compare.
 * @param s    Statement.
 * @return     Callback convention: false to stop the walk on a hit, true otherwise.
 */
static bool cnameInStmt(void *ctx, Stmt *s) {
    CnameCtx *c = ctx;
    if (c->source && s->kind == ST_BLOCK) return unboundBlock(c, s, NULL);
    if (c->source && s->kind == ST_MATCH) return unboundArms(c, s->u.match.scrutinee, &s->u.match.arms);
    AstVisit v = { cnameInExpr, cnameInStmt, ctx };
    return astWalkStmtChildren(s, &v);
}

/**
 * @brief Tell whether a statement reads the binding whose generated name is `cname`.
 *
 * Used for one question only: whether a parameter is read at all. The comparison is on the
 * **generated** name, so a shadowing local of the same source name (whose generated name carries the
 * `__2` suffix) is not mistaken for the parameter.
 *
 * @param s      Statement; NULL returns false.
 * @param cname  Generated C name.
 * @return       True when it is read.
 */
static bool stmtUsesCname(Stmt *s, const char *cname) {
    if (!s) return false;
    CnameCtx c = { .cname = cname };
    return !cnameInStmt(&c, s);
}

/** @brief Each staged declaration has one signature regardless of the number of instantiations. */
static bool checkParametersOnce(Checker *c, Stmt *source) {
    if (c->ctx->noWarn) return false;
    if (!source) return true;
    Vec *seen = &c->checkedSignatures;
    if (!seen->len) vecInit(seen, c->arena, sizeof(Stmt *));
    for (size_t j = 0; j < seen->len; ++j)
        if (*(Stmt **)vecAt(seen, j) == source) return false;
    *(Stmt **)vecPush(seen) = source;
    return true;
}

/**
 * @brief Tell whether a function reaches itself through the call graph.
 *
 * The question is exactly "is `f` on a cycle": the generated C asks the C compiler for
 * `always_inline`, and a function that re-enters itself cannot honour that. A function that merely
 * calls some *other* recursive function is not on a cycle and is not refused -- that callee is
 * judged on its own annotation.
 *
 * The walk is iterative and enters each reachable function at most once per request: every function
 * popped from the worklist is marked, so a second path to it stops there. That is what makes the
 * cost linear in the reachable subgraph rather than exponential in the number of paths (walking
 * paths visits a shared subgraph once per path). The marks are cleared before returning, so the
 * result table is left as it was found -- the test can run more than once per process (the bundled
 * prelude is checked first, then the program) and no request may see another's traces.
 *
 * A callee recorded as NULL cannot be ruled a non-edge, so it answers true -- the conservative
 * direction, and the only case where the answer is a guess rather than a fact.
 *
 * @param f      Function to test.
 * @param work   Scratch worklist of `FuncDef *`.
 * @param seen   Scratch list of the marked functions, emptied at the end of every walk.
 * @return       True when a call chain leads from `f` back to `f`, or the answer cannot be decided.
 */
static bool funcReachesItself(FuncDef *f, Vec *work, Vec *seen) {
    work->len = 0;
    seen->len = 0;
    bool found = false;
    *(FuncDef **)vecPush(work) = f;
    while (!found && work->len > 0) {
        FuncDef *g = *(FuncDef **)vecAt(work, --work->len);
        for (size_t i = 0; i < g->callees.len; i++) {
            FuncDef *h = *(FuncDef **)vecAt(&g->callees, i);
            if (!h || h == f) { found = true; break; }   /* cannot decide / a chain leads back */
            if (anInlSeen(h)) continue;
            anSetInlSeen(h, true);
            *(FuncDef **)vecPush(seen) = h;
            *(FuncDef **)vecPush(work) = h;
        }
    }
    for (size_t i = 0; i < seen->len; i++)
        anSetInlSeen(*(FuncDef **)vecAt(seen, i), false);
    return found;
}

/**
 * @brief Fetch the name of a place expression's root identifier.
 *
 * Needed to decide whether `*head = cell`, `l.head = cell` or `l.buf[i] = cell` lands on the
 * parameter side. A reference-typed binding (`?ref node`) cannot be lent out, so the out
 * parameter convention wraps it in a struct.
 *
 * @param e  Place expression; NULL allowed.
 * @return   The root identifier's name; NULL when it is not a place (a literal, a call, ...).
 */
const char *placeRootName(Expr *e) {
    /* Question 4: the root's **syntactic name**, for diagnostics and simple callers. The mask is
 * FIELD|INDEX|DEREF and nothing is resolved -- so it also works on unresolved nodes, which is the key
 * difference from `placeRoot`. */
    Expr *leaf = extcRootLeaf(e, EXTC_ROOT_FIELD | EXTC_ROOT_INDEX | EXTC_ROOT_DEREF, 0);
    return leaf ? leaf->u.ident.name : NULL;
}
/**
 * @brief Tell whether the name `n` is a parameter of `f`.
 *
 * @param f  Function to search.
 * @param n  Name to look for.
 * @return   True when a parameter has that name.
 */
static bool isParamName(FuncDef *f, const char *n) {
    for (size_t i = 0; i < f->params.len; i++)
        if (strcmp((*(Param **)vecAt(&f->params, i))->name, n) == 0) return true;
    return false;
}

/**
 * @brief Tell whether a value expression may carry a reference.
 *
 * Do not split this into two mutually recursive functions: both questions (whether a type can carry
 * a reference, and whether an expression's result can carry one) are answered by this one recursive
 * function, and each expression kind recurses only in its own branch.
 *
 * @param v  Value expression; NULL answers false.
 * @return   True when it may carry a live reference. The answer over-approximates: an opaque shape
 *           answers true, which may ask for one more home arena but never misses a reference that
 *           really exists.
 */
static bool valueMayCarryRef(Expr *v) {
    if (!v) return false;
    switch (v->kind) {
    /* It is itself a reference or a view. */
    case EX_REF: case EX_SLICE:
    case EX_DEREF:      /* the storage `*p` points at may hold a reference (conservative) */
    case EX_INDEX: case EX_FIELD:   /* `a[i]` / `o.f` may read out a reference */
        return true;
    /* These shapes are decided by what they hold. */
    case EX_IDENT:      return true;      /* a binding: unknown content => conservative */
    /* `dyn Trait(x)`: the payload is copied into the pool, so the references it carries are
     * carried by this value (family E). */
    case EX_DYN:        return valueMayCarryRef(v->u.dynv.payload);
    case EX_SIGN:       return valueMayCarryRef(v->u.sign.operand);
    case EX_COALESCE:   return valueMayCarryRef(v->u.coalesce.main)
                            || valueMayCarryRef(v->u.coalesce.fallback);
    case EX_MATCH: {
        for (size_t i = 0; i < v->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&v->u.match_.arms, i));
            if (av && valueMayCarryRef(av)) return true;
        }
        return false;
    }
    case EX_STRUCTLIT:
        for (size_t i = 0; i < v->u.lit.inits.len; i++)
            if (valueMayCarryRef((*(FieldInit **)vecAt(&v->u.lit.inits, i))->value)) return true;
        return false;
    case EX_ARRAYLIT:
        for (size_t i = 0; i < v->u.arraylit.elems.len; i++)
            if (valueMayCarryRef(*(Expr **)vecAt(&v->u.arraylit.elems, i))) return true;
        return false;
    case EX_ENUMVAL:
        for (size_t i = 0; i < v->u.enumval.args.len; i++)
            if (valueMayCarryRef(*(Expr **)vecAt(&v->u.enumval.args, i))) return true;
        return false;
    case EX_ASSOC:
        for (size_t i = 0; i < v->u.assoc.args.len; i++)
            if (valueMayCarryRef(*(Expr **)vecAt(&v->u.assoc.args, i))) return true;
        return false;
    case EX_CALL:
        for (size_t i = 0; i < v->u.call.args.len; i++)
            if (valueMayCarryRef(*(Expr **)vecAt(&v->u.call.args, i))) return true;
        return false;
    case EX_METHOD:
        if (valueMayCarryRef(v->u.method.recv)) return true;
        for (size_t i = 0; i < v->u.method.args.len; i++)
            if (valueMayCarryRef(*(Expr **)vecAt(&v->u.method.args, i))) return true;
        return false;
    default: return false;   /* scalar literal / `new` (its depth has its own case) */
    }
}

/**
 * @brief Tell whether a function body writes into a place reachable through its parameters.
 *
 * Together with `valueMayCarryRef` this decides whether the function needs a home arena: a write
 * through an out parameter (`fn push(head: mut ref ?ref node) { *head = cell }`) must allocate in
 * the caller's arena.
 *
 * @param c  Checker.
 * @param s  Statement to walk; may be NULL.
 * @param f  Function whose parameter names delimit the write targets.
 * @return   True when an assignment hits a place rooted at a parameter and the stored value may
 *           carry a reference.
 */
bool stmtStoresThroughDeref(Checker *c, Stmt *s, FuncDef *f) {
    if (!s) return false;
    switch (s->kind) {
    case ST_ASSIGN: {
        const char *rn = placeRootName(s->u.assign.target);
        /* Writing into the place a parameter points at requires the stored value to
         * outlive this frame only when the value may carry a reference. */
        return rn && isParamName(f, rn) && valueMayCarryRef(s->u.assign.value);
    }
    case ST_IF:     return stmtStoresThroughDeref(c, s->u.ifs.thenBody, f) ||
                           stmtStoresThroughDeref(c, s->u.ifs.elseBody, f);
    case ST_WHILE:  return stmtStoresThroughDeref(c, s->u.whiles.body, f);
    case ST_BLOCK:
        for (size_t i = 0; i < s->u.block.stmts.len; i++)
            if (stmtStoresThroughDeref(c, *(Stmt **)vecAt(&s->u.block.stmts, i), f)) return true;
        return false;
    case ST_MATCH:
        for (size_t i = 0; i < s->u.match.arms.len; i++)
            if (stmtStoresThroughDeref(c, (*(MatchArm **)vecAt(&s->u.match.arms, i))->body, f))
                return true;
        return false;
    default: return false;
    }
}

/* The argument-lifetime rule: whatever an argument points at must live at least as long
 * as the home arena of the call (the arena the caller passes in).
 *
 * Why it is needed: the callee may store the argument into its own home arena, and the
 * chained argument behind that ("an allocation that outlives every writable target can
 * be stored anywhere safely") holds only for arguments that live long enough. If the
 * caller passes a deeper local, the home arena outlives it and the stored reference
 * dangles.
 *
 *     fn bind(s: mut ref slot, target: mut ref i32) { s.r = target }
 *     var keeper: slot                              // depth 1
 *     { var n: i32 = 1  bind(ref keeper, ref n) }   // n has depth 2 > h = 1, so the
 *                                                   // call site reports an error
 */

/**
 * @brief Close and cache a function's effect summary.
 *
 * The summary is the union of the raw summaries of every function reachable through the call graph.
 * A cycle is therefore not a reason to give up: masks only ever grow, so iterating that union over
 * the reachable set reaches the exact closure. A recursive helper that stores nothing keeps a
 * complete, empty summary and stays usable as a callee (before this, "on a cycle" meant
 * "incomplete", and every caller of a recursive function had to be checked as if it stored its
 * arguments).
 *
 * One thing still makes a summary untrustworthy: an unresolved call (`effUnknown`), which is
 * stable and so is cached as incomplete.
 *
 * A body whose raw summary has not been collected yet can still be queried -- that is a function
 * being checked asking about a call inside its own body, e.g. a recursive helper -- so it is closed
 * from whatever it already holds and from the summaries of its recorded callees. That answer is
 * **provisional**: it is returned to the query but never cached, and every node's previous state is
 * restored so the next query closes the graph again on the collected summaries. Once
 * `collectEffects` has run, the body reads `EFF_RAW` and the closure it gets is cached.
 *
 * Two consequences follow. Masks are merged only upward, so the closure never overwrites a bit it
 * did not read -- a provisional answer is a lower bound, and the second closure starts from the
 * first one's work. And a completed closure over a graph with a cycle is exact, so a recursive
 * function that stores nothing keeps a complete, empty summary.
 *
 * Only when this function returns true may a caller relax a check based on the summary.
 *
 * @param c  Checker.
 * @param f  Function whose summary is closed and cached; NULL is not allowed.
 * @return   True when the summary is complete; false when the callee must be assumed to be able to
 *           store anything.
 */
bool computeEffectsTransitive(Checker *c, FuncDef *f) {
    if (!f) return false;
    /* An external declaration's summary is the signature that was collected for it
     * (`collectEffects` has already filled it in), so it counts as complete: we choose
     * to trust the declaration. Never let the absence of a body turn into an empty
     * summary.
     */
    if (f->isExtern) return true;
    if (anEffState(f) == EFF_DONE) { if (c->fxOn) c->fxEffCached++; return anEffComplete(f); }
    /* Gather the reachable set. A node is marked EFF_MARK_BASE + index while it is in the set,
     * which answers "already gathered? which index?" in one read and absorbs a cycle instead of
     * ending the walk. */
    Vec nodes; vecInit(&nodes, c->arena, sizeof(FuncDef *));
    Vec stack; vecInit(&stack, c->arena, sizeof(FuncDef *));
    Vec verdicts; vecInit(&verdicts, c->arena, sizeof(unsigned char));  /* bit 0: complete */
    Vec prevStates; vecInit(&prevStates, c->arena, sizeof(int));        /* state to restore */
    bool provisional = false;          /* a gathered body has not been collected yet */
    *(int *)vecPush(&prevStates) = anEffState(f);
    anSetEffState(f, EFF_MARK_BASE);
    if (c->fxOn) c->fxEffCalls++;      /* one body entered (a memo hit returned above) */
    *(FuncDef **)vecPush(&stack) = f;
    while (stack.len) {
        FuncDef *n = *(FuncDef **)vecAt(&stack, stack.len - 1);
        stack.len--;
        *(FuncDef **)vecPush(&nodes) = n;
        /* The base verdict from the edges that leave the set: an unresolved call can never be
         * closed, and a boundary callee already closed as incomplete poisons this one. */
        unsigned char v = anEffUnknown(n) ? 0u : 1u;
        for (size_t i = 0; i < n->callees.len; i++) {
            FuncDef *g = *(FuncDef **)vecAt(&n->callees, i);
            if (c->fxOn) c->fxEffEdges++;
            int st = anEffState(g);
            if (st == EFF_DONE) {
                if (!anEffComplete(g)) v = (unsigned char)(v & ~1u);
            } else if (st < EFF_MARK_BASE) {
                /* An `EFF_NONE` body has not had its raw summary collected: the masks it holds
                 * are at best a partial record and its `callees` list may still be short, so the
                 * closure computed now is provisional and must not be cached. It is still
                 * gathered, because the call site asking right now needs the best answer
                 * available -- this is the self-recursive body querying itself, and every entry
                 * of the set is closed again from complete information once collection runs. */
                if (st == EFF_NONE) provisional = true;
                *(int *)vecPush(&prevStates) = st;
                anSetEffState(g, (int)(EFF_MARK_BASE + nodes.len));   /* nodes.len is its index */
                *(FuncDef **)vecPush(&stack) = g;
            }
            /* EFF_MARK_BASE and up means it is already reachable (a cycle at least once): the
             * fixpoint folds it in. */
        }
        *(unsigned char *)vecPush(&verdicts) = v;
    }

    /* Iterate until neither the masks nor the verdicts move. Both are unions over the reachable
     * set -- masks by OR, "complete" by AND, "waiting" by OR -- so the loop reaches the exact
     * closure and a cycle only costs another round. */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < nodes.len; i++) {
            FuncDef *n = *(FuncDef **)vecAt(&nodes, i);
            for (size_t k = 0; k < n->callees.len; k++) {
                FuncDef *g = *(FuncDef **)vecAt(&n->callees, k);
                int st = anEffState(g);
                if (st < EFF_MARK_BASE) continue;        /* a boundary callee, folded in above */
                uint64_t addr  = anAddrMask(n) | anAddrMask(g);
                uint64_t cont  = anContMask(n) | anContMask(g);
                uint64_t haddr = anHomeAddrMask(n) | anHomeAddrMask(g);
                uint64_t hcont = anHomeContMask(n) | anHomeContMask(g);
                uint64_t other = anOtherMask(n) | anOtherMask(g);
                bool afl = anAddrFromLocal(n) || anAddrFromLocal(g);
                if (addr != anAddrMask(n) || cont != anContMask(n) || haddr != anHomeAddrMask(n)
                    || hcont != anHomeContMask(n) || other != anOtherMask(n)
                    || afl != anAddrFromLocal(n)) {
                    anSetAddrMask(n, addr);   anSetContMask(n, cont);
                    anSetHomeAddrMask(n, haddr); anSetHomeContMask(n, hcont);
                    anSetOtherMask(n, other); anSetAddrFromLocal(n, afl);
                    changed = true;
                }
                unsigned char *vn = (unsigned char *)vecAt(&verdicts, i);
                unsigned char *vg = (unsigned char *)vecAt(&verdicts, (size_t)(st - EFF_MARK_BASE));
                unsigned char merged = (unsigned char)(*vn & *vg & 1u);
                if (merged != *vn) { *vn = merged; changed = true; }
            }
        }
    }

    bool complete = false;
    for (size_t i = 0; i < nodes.len; i++) {
        FuncDef *n = *(FuncDef **)vecAt(&nodes, i);
        unsigned char v = *(unsigned char *)vecAt(&verdicts, i);
        bool done = (v & 1u) != 0;
        if (provisional) {
            /* Nothing is cached: the next query runs this closure again on the collected
             * summaries. The masks that were merged here are kept -- they are a lower bound. */
            anSetEffState(n, *(int *)vecAt(&prevStates, i));
        } else {
            anSetEffComplete(n, done);
            anSetEffState(n, EFF_DONE);
        }
        if (i == 0) complete = done;
        if (dbgOn("EXTC_DUMP_EFFECTS"))
            fprintf(stderr, "[effects-closed] %-20s complete=%d toParam[Addr=0x%llx Cont=0x%llx] toHome[Addr=0x%llx Cont=0x%llx] other=0x%llx\n",
                    FN(n), (int)done, (unsigned long long)anAddrMask(n), (unsigned long long)anContMask(n),
                    (unsigned long long)anHomeAddrMask(n), (unsigned long long)anHomeContMask(n), (unsigned long long)anOtherMask(n));
    }
    return complete;
}

/**
 * @brief Check that a call's reference arguments outlive the call, and set the arena level from it.
 *
 * Returns at once when the argument count does not match the parameter count. An extern callee is a
 * black box on the C side: the effects bits in its signature decide bit by bit which argument may be
 * stored, and a stored reference argument must live until level 0. A callee with a body is first
 * effect-closed, then the address flow and the content flow are judged separately, each criterion
 * deciding on its own whether to run; a promotable value is promoted first and only reported when it
 * cannot be promoted. A `mut ref` argument carries write permission, so its non-null proof is
 * invalidated here.
 *
 * @param c          Checker.
 * @param callee     Callee definition; NULL means the callee is unresolved and the conservative
 *                   treatment applies.
 * @param args       Argument expressions.
 * @param params     Callee parameter list, in the same order as `args`.
 * @param homeDepth  Arena level declared by the callee; less than or equal to 0 means no explicit
 *                   declaration.
 * @param line       Source line for diagnostics.
 * @param fname      Callee name, for diagnostics.
 */
void checkCallRefArgs(Checker *c, FuncDef *callee, Vec *args, Vec *params, int homeDepth,
                       int line, const char *fname) {
    if (params->len != args->len) return;
    /* Mutability is independent of retention. Discharge source-level
     * narrowing obligations before a backend or a no-retention summary
     * can skip the placement analysis. Arguments were already read. */
    if (c->narrow.len) {
        for (size_t i = 0; i < params->len; ++i) {
            Param *p = *(Param **)vecAt(params, i);
            if (p->type && p->type->kind == TY_REF && p->type->mut)
                ckNarrowBorrow(c, *(Expr **)vecAt(args, i));
        }
    }
    /* An argument only has to outlive the home arena when an address really flows.
     *
     *   - every `Addr` bit is clear in the effect summary => the callee never stored
     *     `&argument`, so the constraint does not exist. This is the `push`-like callee
     *     that only puts new things into a container, and it is still handled as the
     *     worst case today.
     *   - the answer is uncertain (an incomplete summary, or a non-empty `otherMask`)
     *     => fall back to the conservative rule.
     */
    /* This rule was narrowed once ("every `Addr` bit clear => skip the rule") and the
     * two-way criterion rejected it on the spot:
     *
     *   - evidence: `ref arg too deep case` went from "must report an error" to
     *     passing;
     *   - root cause: the effect summary had no transitive closure, so a store made one
     *     call deeper was invisible => while the summary is incomplete, "every `Addr`
     *     bit clear" is false => narrowing the rule is the same as allowing a dangling
     *     reference;
     *   - discipline: until the summary is provably complete, the argument-lifetime rule
     *     stays conservative (rejecting a safe program is better than missing undefined
     *     behavior).
     *
     * The narrowing becomes legal only with the lazy transitive closure (memo plus cycle
     * guard), and only for a summary that can be proven complete.
     */
    /* Only a summary that is proven complete may skip the conservative checks below on
     * the grounds that no address flows. */
    /* An external declaration takes a separate path: it is a black box on the C side,
     * and the effects written in its signature are the whole basis for it. "It may
     * store the argument" means that storage may live beyond this frame (C can put it
     * in a global or a static), so an argument at that position must live to depth 0.
     *
     * Without a signature every parameter counts as "stores it", so passing a local is
     * rejected: safe by default. With `effects Addr=0 Cont=0` no parameter is checked
     * at all, which is what makes such a declaration usable.
     */
    if (callee && callee->isExtern) {
        uint64_t stored = anAddrMask(callee) | anContMask(callee) | anOtherMask(callee);
        if (stored == 0) return;                 /* the signature says nothing is stored */
        /* A black box that may keep a pointer forever: the destination level is 0, so the
         * place-level report can compare this decision with the others. */

        for (size_t j = 0; j < params->len && j < args->len && j < EFF_MAX_PARAMS; j++) {
            if (!((stored >> j) & 1u)) continue;
            Expr *a = *(Expr **)vecAt(args, j);
            Param *p = *(Param **)vecAt(params, j);
            if (!p->type || p->type->kind != TY_REF) continue;   /* a scalar has no lifetime, so
                                                                  * the witness records no opinion
                                                                  * for it */


            Expr *place = (a->kind == EX_REF) ? a->u.ref.operand : a;
            int d = placeRoot(c, place) ? slotDepth(c, place) : targetDepth(c, a);
            if (d == 0) continue; /* already outlives */

            ckError(c, line,
                    "A C function is a black box: unless its declaration says it does not keep the"
                    " pointer, it may store it somewhere that outlives this frame. Sign it --"
                    " `effects Addr=0 Cont=0` on the `extern!`, or on the table slot that holds the"
                    " function pointer -- or pass something that lives longer.",
                    "argument %zu of `%s` may be kept by C after the call returns, but it"
                    " points at storage that dies with this function", j + 1, fname);
        }
        return;
    }

    /* Native retention and access effects use the same actual sites in MIR. */
    if (callee && callee->body && !callee->cBody) return;
    bool complete = callee && computeEffectsTransitive(c, callee);
    /* The summary this check is about to use -- the switch that answers "why was this call
     * site rejected / why did it pass". Same shape as `EXTC_DBG_ZONE` / `EXTC_DUMP_EFFECTS`. */
    if (dbgOn("EXTC_DBG_REFARGS"))
        fprintf(stderr, "[refargs] %-16s mod=%-8s line=%-5d complete=%d"
                        " addr=0x%llx cont=0x%llx other=0x%llx homeAddr=0x%llx homeCont=0x%llx homeDepth=%d\n",
                fname, callee && callee->modName ? callee->modName : "-", callee ? callee->line : -1,
                (int)complete, callee ? (unsigned long long)anAddrMask(callee) : 0,
                callee ? (unsigned long long)anContMask(callee) : 0,
                callee ? (unsigned long long)anOtherMask(callee) : 0,
                callee ? (unsigned long long)anHomeAddrMask(callee) : 0,
                callee ? (unsigned long long)anHomeContMask(callee) : 0, homeDepth);
    /* The two checks decide independently whether to run; do not give them one shared
     * early return. One shared return makes an over-strict combination possible: a `Cont`
     * bit on `push` made the address-flow check run as well, and `examples/list-return`
     * was wrongly rejected. On the escape-analysis path, `homeDepth = -1 => h = 0` is too
     * strict for a local `mut ref` argument.
     */
    bool addrMaybe = !complete || !callee
                   || anAddrMask(callee) != 0 || anHomeAddrMask(callee) != 0
                   || anAddrFromLocal(callee) || anOtherMask(callee) != 0;
    bool contMaybe = !complete || !callee
                   || anContMask(callee) != 0 || anHomeContMask(callee) != 0
                   || anAddrMask(callee) != 0 || anHomeAddrMask(callee) != 0
                   || anOtherMask(callee) != 0;
    if (!addrMaybe && !contMaybe) return;
    /* The bound is the DESTINATION's own depth (below), falling back to the
     * caller's body depth. A `needsHome => 0` or `homeDepth < 0 => 0` guess collapses to
     * "must live in the home arena" for any argument living in any block, which rejects
     * safe programs: `homeDepth < 0 => 0` is too strict for a local `mut ref` argument. A
     * destination that is really home-promoted reports depth 0, so h = 0 still happens when
     * it must. */
    int h = (homeDepth > 0) ? homeDepth : (int)c->scopes.len;
    /* PRECISION: the destination is one of the `ref`-typed arguments. The callee may store a
     * value it received into any of them, so that value has to outlive every one of them:
     * take the shallowest (longest-lived) destination, never a deeper one than the caller's
     * own body. This replaces the old "the caller owns a home arena => h = 0" fallback,
     * which rejected every argument that lived in any block at all.
     *
     * min() can only make the requirement STRICTER than the destination really demands, so
     * nothing that was rejected for a real lifetime reason becomes accepted; the guards stay
     * `ref arg too deep case` and `borrowed into param place case`, and a
     * destination that lives forever (depth 0) still forces depth 0 on the source. */
    /* Only when the callee did NOT declare its arena (`homeDepth > 0` is an explicit
     * declaration and stays authoritative -- narrowing it further rejected four examples:
     * examples/borrowing, examples/container-of-view, examples/stream-sum,
     * main question case). */
    if ((addrMaybe || contMaybe) && homeDepth <= 0) {
        bool haveDest = false;
        for (size_t i2 = 0; i2 < params->len && i2 < args->len; i2++) {
            Param *p2 = *(Param **)vecAt(params, i2);
            if (!p2->type || p2->type->kind != TY_REF) continue;
            /* Only a reference to something that can **hold** references can be the destination a
             * callee stores into (a container, a plate, a record with ref fields). A `ref u8` is
             * not one: counting it lets a depth-0 argument (a view of a global) collapse the
             * destination to "lives forever", which rejects the *callee's own table*.
             * The predicate is the framework's own "this type can carry a reference". */
            if (!typeContainsRef(c->tt, tsub(c, p2->type->inner))) continue;
            Expr *a2 = *(Expr **)vecAt(args, i2);
            Expr *place2 = (a2->kind == EX_REF) ? a2->u.ref.operand : a2;
            /* NOTE: a generic parameter (`mut ref table<T>`) is NOT skipped here, unlike in
             * the bit-mask loops: this bound only ever LOWERS h (stricter), and the place's
             * depth does not depend on T. Skipping it left "no measurable destination" and
             * fell back to the strict 0, which is what kept rejecting the safe call. */
            /* EXACTLY the expression the store rules use for the same argument below
             * (`placeRoot ? slotDepth : targetDepth`). Mixing the two queries is what made
             * earlier attempts collapse h to 0: for a container `slotDepth` answers about
             * the 40-byte handle (1) while `targetDepth` answers about its storage, the pool
             * plate, which is born in the home arena and therefore reports 0. */
            int d2 = placeRoot(c, place2) ? slotDepth(c, place2) : targetDepth(c, place2);
            if (d2 == 0) { h = 0; haveDest = true; break; }   /* lives forever: the strictest */
            if (!haveDest || d2 < h) h = d2;
            haveDest = true;
        }
        /* Nothing measurable to store into, or a summary that is not proven complete: stay
         * strict, exactly as before this change. */
        if (!haveDest && (homeDepth < 0 || !complete)) h = 0;
    }

    /* Each argument kept by the callee must live at least as long as h. */

    for (size_t i = 0; addrMaybe && i < params->len; i++) {
        Param *p = *(Param **)vecAt(params, i);
        if (!p->type || p->type->kind != TY_REF) continue;
        Expr *a = *(Expr **)vecAt(args, i);
        Expr *place = (a->kind == EX_REF) ? a->u.ref.operand : a;
        if (mentionsParam(p->type) || mentionsParam(place->type)) continue;  /* generic: defer */

        /* An argument is not always a place (the typical case: `stash(ref l, new node)`
         * passes a `new` directly). `slotDepth` answers 0 for a non-place, and that
         * number is read as "lives forever", so the rule would check nothing. The
         * lifetime of such an argument is taken from the level of the arena block it was
         * allocated in. */
        int d = placeRoot(c, place) ? slotDepth(c, place) : targetDepth(c, place);
        if (d == 0 || d <= h) continue; /* lives long enough */

        ckError(c, line,
                "The callee may keep this reference after it returns, so the argument has to"
                " outlive the call: pass a parameter, a global, or a fresh `new` (its storage"
                " outlives this function and may escape).",
                "argument %zu of `%s` points at a local of this function, but the callee may"
                " keep it after it returns", i + 1, fname);
    }

    /* A view of a container that can move its storage must not be handed to a function that
     * may keep it: the callee only sees a view, and nothing in its body can tell it that the
     * bytes will be freed by a later growth at the caller. Rejecting here is the call-site
     * half of the field-store rule; `view arg stored case` is the shape. */
    {
        uint64_t stores = callee ? (anAddrMask(callee) | anContMask(callee) | anOtherMask(callee))
                                 : 0;
        for (size_t j = 0; stores && j < params->len && j < args->len && j < EFF_MAX_PARAMS; j++) {
            if (!((stores >> j) & 1u)) continue;
            Param *p = *(Param **)vecAt(params, j);
            if (!p->type || !ttIsViewType(ttBase(tsub(c, p->type)))) continue;
            Expr *a = *(Expr **)vecAt(args, j);
            const char *owner = NULL;
            if (!ckViewOfMovableStorage(c, a, &owner)) continue;
            /* A view of storage that outlives the destination is safe, and a fresh
             * allocation can be promoted out to that place. A container local to this
             * frame is neither: its reservation goes back when the frame ends, and a later
             * growth hands the old bytes back as well, so storing the view outlives its
             * storage (`the view promotion test`). */
            {
                Expr *ownerE = (a->kind == EX_METHOD) ? a->u.method.recv : a;
                const char *vname = NULL;
                /* A view lifted off a field or an element has no name to reason about, and a
                 * parameter is the caller storage: both keep the rule as it stands. */
                if (ownerE && ckHoldsMovingViewOf(c, a, &vname) && vname) {
                    bool isParam = false;
                    if (c->curFunc)
                        for (size_t k = 0; k < c->curFunc->params.len; k++) {
                            Param *pp = *(Param **)vecAt(&c->curFunc->params, k);
                            if (pp->name && strcmp(pp->name, vname) == 0) { isParam = true; break; }
                        }
                    if (!isParam) {
                        if (!placeRoot(c, ownerE)) continue; /* not a place this pass tracks */
                        int d = slotDepth(c, ownerE);
                        if (d == 0 || d <= h) continue; /* the container outlives the destination */
                    }
                }
            }
            ckError(c, a->line,
                    "The callee may keep this view, and the container it points into can move its"
                    " storage when it grows. Keep the view local, or take a copy (`snapshot()`).",
                    "argument %zu of `%s` is a view of `%s`, whose storage moves when it grows",
                    j + 1, fname, owner);
        }
    }

    /* Content flow: the callee stores into a container either a pointer read out of
     * argument j or a value that carries references, so that data must live at least to
     * the level h of the destination as well.
     *
     * This is the borrow rule moved to the call site: the callee is compiled once and
     * does not know the caller's pool, so it only publishes the constraint, and the
     * substitution that solves it happens here.
     *
     *   - a complete summary => check only the j the summary names;
     *   - an incomplete summary (a cycle, or a call that cannot be resolved) or a
     *     non-empty `otherMask` => check every argument that carries a reference, as the
     *     worst case.
     *
     * This half is inseparable: without it, relaxing anything on the callee side would
     * be the same as allowing a dangling reference. That is the lesson from the earlier
     * attempt to narrow the argument-lifetime rule.
     */
    if (contMaybe && (!complete || (callee && anOtherMask(callee) != 0))) {
        for (size_t j = 0; j < args->len; j++) {
            Expr *a = *(Expr **)vecAt(args, j);
            if (mentionsParam(a->type)) continue;                  /* generic: defer */
            if (!typeContainsRef(c->tt, tsub(c, a->type))) continue; /* no reference: always true */
            /* Record "it must outlive h" as a fact first, **regardless of the d computed right now**:
 * `d` is computed on the spot, while whether this value is a pool-constructing call
 * (`makesPool`) is only known after all function bodies have been checked -- here it is still 0,
 * so the depth query answers 0 and the promotion path would never be taken. The last-round replay
 * (`c->lvlFacts`) runs after the closure, when `makesPool` is already true, so `promoteInto` can
 * raise the pool-constructing site to level h. The replay ignores the return value, so recording
 * extra facts introduces no new errors (the values that cannot be promoted are still handled by the
 * depth criteria below). */


            int d = targetDepth(c, a);
            /* A value assembled here can still carry another expression's borrowed bytes
             * (`holder { s = k.atDense(0) }`). Ask the whole value, not just its top: whichever
             * expression shape the borrow hides in, the answer to "may this be stored" has to be
             * the same. */
            {
                int bd = 0;
                if (borrowDepthAnywhere(c, a, &bd) && bd > d) d = bd;
            }
            if (d == 0 || d <= h) continue;
            /* No verdict is recorded for the witness on this path. The witness models the
             * attributable store rule -- the one the summary names a parameter for -- and
             * compares the compiler against it. This branch runs exactly when no parameter
             * can be named, and then the answer is the worst case rather than that rule, so
             * a rejection here is not an application of the rule and there is nothing for
             * the witness to disagree with. The accept above stays: "provably lives long
             * enough" is a verdict of the rule, and the witness rejecting it is a real gap. */
            /* A Native body in the experimental path publishes projected
             * historical writes. Its caller checks actual holder lifetimes;
             * an incomplete body blocks emission instead of granting access. */
            ckError(c, line,
                    "Nothing was stored here that could be checked at this call, so the"
                    " compiler has to assume the worst: this value may end up in the place"
                    " the callee stores into. Make it live at least that long (or give the"
                    " callee a decidable body).",
                    "argument %zu of `%s` carries a reference into a local of this function,"
                    " the callee may keep it, and the callee's effects could not be fully analyzed",
                    j + 1, fname);
        }
    } else if (contMaybe && callee) {
        /* All four bit classes must be checked here: the summary may record a by-value
         * view or a by-value argument that carries a reference as either an address-flow
         * bit or a content-flow bit, because the collector classifies by whether the
         * expression itself is a pointer or a view. For a by-value argument the two cases
         * reduce to one statement: the data it carries must live at least h.
         *
         * Checking only the content-flow bits would accept `names.push(buf[..])` with
         * `buf` declared in a deeper block, which is a real dangling pointer. */
        uint64_t cont = anContMask(callee) | anHomeContMask(callee)
                      | anAddrMask(callee) | anHomeAddrMask(callee);
        for (size_t j = 0; j < args->len && j < EFF_MAX_PARAMS; j++) {
            if (!((cont >> j) & 1u)) continue;
            Param *pj = *(Param **)vecAt(params, j);
            if (pj->type && pj->type->kind == TY_REF) continue;   /* `ref` arg: checked above */
            Expr *a = *(Expr **)vecAt(args, j);
            if (mentionsParam(a->type)) continue;
            /* A value whose type cannot carry a reference owns no bytes in any place, so the
             * store rule says nothing about it. Record no opinion here rather than `skip`: the
             * witness compares the two, and the level of an expression that merely computes a
             * scalar (`g.off.get(i) ?? 0`) is not a lifetime anyone can violate. */
            if (!typeContainsRef(c->tt, tsub(c, a->type))) continue;


            int d = targetDepth(c, a);
            /* A value that came out of a pool **by value** borrows that pool's bytes: the pool was
             * born where it was created, and a store cannot move it. `promoteInto` would lower the
             * call's own level and report success while the bytes stay behind (gap G1:
             * `k.atDense(0)` stored into an outer pool, then freed with the loop body). Read the
             * borrow fact of the initializer, keep the requirement, and skip promotion. */
            {
                int bd = 0;
                if (borrowDepthAnywhere(c, a, &bd)) {
                    if (bd > d) d = bd;
                }
            }
            /* A view of storage that can move cannot be repaired by promoting the container
             * when the destination lives past this frame: the growth hands the old slab
             * back, so the view dies before the place that holds it, and no later function
             * can see the link. An implicit conversion is the same shape -- the argument is
             * the container, and the parameter only sees a view of it. Inside the frame the
             * growth stays visible to the block-local rule, so only `h == 0` is refused. */
            if (d != 0 && d > h && h == 0) {
                const char *mowner = NULL;
                if (ckViewOfMovableStorage(c, a, &mowner)) {
                    ckError(c, line,
                            "The callee stores this view into a container it was given, and the"
                            " container the view points into is one whose storage moves when it"
                            " grows. Keep the view local, or take a copy (`snapshot()`).",
                            "argument %zu of `%s` carries a view of `%s`, whose storage moves"
                            " when it grows, so the callee cannot keep it after it returns",
                            j + 1, fname, mowner);

                    continue;
                }
            }
            /* A by-value call result that borrows storage (`k.atDense(i)` handing back a
             * `string`) does not create data: the bytes stay in the pool the receiver names, and
             * a store cannot move that pool. Whatever level the paths above arrived at, the
             * borrow's own depth is the lifetime the destination must respect (gap G1). */
            {
                Expr *srcb = a;
                if (a->kind == EX_IDENT) {
                    Sym *syb = lookup(c, a->u.ident.name);
                    if (syb && syb->origin) srcb = syb->origin;
                }
                int bdb = 0;
                if (d <= h && borrowDepthOf(c, srcb, &bdb) && bdb > h) d = bdb;
            }
            if (d == 0 || d <= h) continue;

            ckError(c, line,
                    "The callee stores what this value points at into a container it was"
                    " given, so that data must live at least as long as that container.",
                    "argument %zu of `%s` carries a reference to a local of this function, but"
                    " the callee may keep it in a container it was given", j + 1, fname);
        }
    }

    /* ---- INV-K: the other half of a store, on the caller's side ---------------------------
 * A store has two halves: the **destination** has to learn that something was written into it, or
 * the caller's binding goes on looking like a record with no live references.
 * `fn stash(out: mut ref box, v: ?ref node) { out.p = v }` called as `stash(ref b, ref n)` and then
 * `return b` would be accepted, and the generated program would read a local of the returning frame
 * after it died (ASan heap-use-after-free).
 *
 * The summary says *which argument* was stored, never into which field, so the write goes to the
 * binding's whole-object slot (`field == NULL`). The destination is normally **addressed** here --
 * `ref b` is what takes its address -- which is not a reason to skip it: the depth update is a weak
 * max, and `promoteFieldsAt` promotes for an addressed root while refusing to lower it. No
 * `recordStore` here: it constrains the level solver, which then rejects valid shapes. */
    if (callee && (addrMaybe || contMaybe)) {
        uint64_t stored = anAddrMask(callee) | anHomeAddrMask(callee)
                        | anContMask(callee) | anHomeContMask(callee);
        for (size_t j = 0; stored && j < args->len && j < EFF_MAX_PARAMS; j++) {
            if (!((stored >> j) & 1u)) continue;
            Expr *src = *(Expr **)vecAt(args, j);
            if (mentionsParam(src->type)) continue;
            Expr *splace = (src->kind == EX_REF) ? src->u.ref.operand : src;
            int dj = targetDepth(c, splace);
            /* Only a value that can carry a reference can put one into the destination; for a
             * number the question does not arise and the answer is 0. `slotDepth` is a stand-in
             * for the level of a reference whose own depth is not filled in yet (see below), and
             * reading it for a value that holds no reference would record a depth for nothing:
             * `self.path[self.depth] = id` (an i32) raised the destination to the slot depth of
             * `id`, and one store of a value read back out of the same container then kept
             * raising that container own depth until the instance check rejected a legal map. */
            if (dj == 0 && placeRoot(c, splace) &&
                (typeContainsRef(c->tt, tsub(c, src->type)) || mentionsParam(src->type)))
                dj = slotDepth(c, splace);
            /* not skipped: for a reference-typed argument the level is not filled in yet */
            for (size_t i = 0; i < params->len && i < args->len; i++) {
                if (i == j) continue;
                Param *pp = *(Param **)vecAt(params, i);
                if (!pp->type || pp->type->kind != TY_REF || !pp->type->mut) continue;
                Expr *a = *(Expr **)vecAt(args, i);
                Expr *place = (a->kind == EX_REF) ? a->u.ref.operand : a;
                Sym *dsym = placeRoot(c, place);
                if (!dsym) continue;
                if (dj != 0) {
                    /* No `otherSrc` for `dsym` here: only *which argument* was stored is known, not which field it
 * went into; the recorded source would have no matching destination requirement (`otherMinReq`
 * would stop at 0 = must outlive this frame), so `promoteInto` would fail when `at > 0` and
 * reject a normal shape. Only `callSrc` is published here (it carries its own depth), and
 * promotion follows it. */
                    Expr *saveCsv = c->curStoreVal;
                    c->curStoreVal = NULL;   /* update the depth only; do not record the source along the way */
                    noteFieldDepthWrite(c, dsym, NULL, dj);
                    c->curStoreVal = saveCsv;
                }
                /* The dedicated slot. No `recordLvlFact` here: constraining the level
                 * for *every* `mut ref` call was the first suspect for the three false rejections the
                 * full version produced (`pool tests` rt_nest/rt_rett, `library tests` custom). */
                /* Publish the dedicated slot when the level is known, **or** when the source is a
                 * promotable fresh allocation -- those are the shapes whose site can really be moved,
                 * which is what `return b` needs (`var n: mut ref node = new node`).
                 * An unknown level whose source cannot be promoted gets no slot: publishing it added
                 * promotion pressure and nothing else, and that is what rejected `pool tests`'s
                 * rt_nest/rt_rett and `library tests`'s custom when the publication was unconditional. */
                Sym *ss = placeRoot(c, splace);
                bool promotable = ss && ss->origin && exprIsFresh(ss->origin);
                /* `callSrc` also stores the **flattened root**: when a container element is taken out in another
 * scope and promoted, the intermediate binding (`p`) is long out of scope and `lookup` cannot find
 * it, so the site cannot be promoted. */
                Expr *csrc = splace;
                if (splace && splace->kind == EX_IDENT) {
                    Expr *r = originOf(c, splace, 0);
                    if (r) csrc = r;
                }
                if (dj != 0 || promotable) {
                    if (!dsym->callSrc) {
                        dsym->callSrc = csrc;
                        /* The threshold starts from the source's current depth, not 0 ("must outlive this frame"): the
 * source already lives at least until `dj`, and `promoteFieldsAt` only tightens from there.
 * Starting from 0 would make `prev = n` after `link(prev, n)` promote a site that never needs to
 * reach the home level, answer false, and reject a normal shape. */
                        dsym->callMinReq = dj;
                    }
                    if (dj > dsym->callSrcDepth) dsym->callSrcDepth = dj;
                }
            }
        }
    }

}

/** @brief Outermost mutable argument used by call-site reference checks. */
int callHomeDepth(Checker *c, Vec *args, Vec *params) {
    int best = 0;                       /* 0 = no `mut ref` argument was found */
    for (size_t i = 0; i < params->len && i < args->len; i++) {
        Param *p = *(Param **)vecAt(params, i);
        if (!p->type || p->type->kind != TY_REF || !p->type->mut) continue;
        Expr *a = *(Expr **)vecAt(args, i);
        Expr *place = (a->kind == EX_REF) ? a->u.ref.operand : a;
        int d = slotDepth(c, place);   /* a parameter reports 0, a local its block depth */
        if (d == 0) d = -1;             /* the place is in a parameter: pass my home arena */
        if (best == 0 || d < best) best = d;
    }
    return best;
}


/**
 * @brief Tell whether a vector of names contains a name.
 *
 * @param v  Vector of `const char *`.
 * @param n  Name to look for.
 * @return   True when any element is equal to it.
 */
static bool vecHasName(Vec *v, const char *n) {
    for (size_t i = 0; i < v->len; i++)
        if (strcmp(*(const char **)vecAt(v, i), n) == 0) return true;
    return false;
}

/**
 * @brief Tell whether an initial value is freshly allocated in this frame.
 *
 * `new` counts, and a struct literal whose every field is itself fresh or scalar counts too.
 *
 * @param e  Initializer expression; may be NULL.
 * @return   True when it is a fresh allocation, or a literal built only from such values.
 */
static bool exprIsFresh(Expr *e) {
    if (!e) return false;
    if (e->kind == EX_NEW) return true;
    if (e->kind == EX_STRUCTLIT) {
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            if (!exprIsFresh((*(FieldInit **)vecAt(&e->u.lit.inits, i))->value)) return false;
        return true;
    }
    return false;
}
/**
 * @brief Drop one name from the fresh set.
 *
 * The set is a plain name vector and is always small (one function's locals), so compaction is
 * cheaper than any index.
 *
 * @param fresh  Name vector.
 * @param name   Name to drop.
 */
static void freshDrop(Vec *fresh, const char *name) {
    if (!fresh || !name) return;
    size_t w = 0;
    for (size_t r = 0; r < fresh->len; r++) {
        const char *n = *(const char **)vecAt(fresh, r);
        if (strcmp(n, name) == 0) continue;
        *(const char **)vecAt(fresh, w++) = n;
    }
    fresh->len = w;
}

/**
 * @brief Collect this frame's local names whose initial value is a fresh allocation.
 *
 * Only the direct form `var x = new ...` counts; alias propagation is deliberately not done, and a
 * missing name only keeps a requirement that could be dropped, which is the conservative direction.
 *
 * @param a      Unused; only forwarded to recursive calls.
 * @param fresh  Output: collected names are appended here.
 * @param s      Statement to walk; blocks, if/else, while and match arms are followed.
 */
static void collectFreshLocals(Arena *a, Vec *fresh, Stmt *s) {
    if (!s) return;
    switch (s->kind) {
    case ST_VAR:
        if (exprIsFresh(s->u.var.init)) *(const char **)vecPush(fresh) = s->u.var.name;
        return;
    case ST_ASSIGN: {
        /* A name stops being fresh the moment an assignment gives it a value that is not itself
         * fresh: after `n = id(target)`, `n` points at whatever `id` returned, not at the `new
         * i32` its declaration made. Keeping
         * the name made `classifyStoredValue` answer "freshly allocated, so trivially safe" for a
         * value that now points into the caller's frame, so `stash`'s summary recorded nothing,
         * `effComplete` stayed true, and the whole call-site lifetime check was skipped -- a real
         * stack-use-after-scope. This is the write-point invalidation of the fresh
         * set; the fresh-value case keeps the name, so `p = new i32` does not lose it. */
        /* Only a binding that is **retargeted** stops being fresh. A field write such as
         * `n.value = v` writes *through* the binding: `n` still points at the object its
         * declaration made. Dropping it there removed the fresh answer for a value that really is
         * fresh, and the call-site check then rejected `stash(dest, ref deep, v)` -- the accepted
         * and ASan-clean program of -- which is how this narrowing was found. */
        if (s->u.assign.target && s->u.assign.target->kind == EX_IDENT) {
            const char *rn = placeRootName(s->u.assign.target);
            if (rn && !exprIsFresh(s->u.assign.value)) freshDrop(fresh, rn);
        }
        return;
    }
    case ST_IF:    collectFreshLocals(a, fresh, s->u.ifs.thenBody);
                   collectFreshLocals(a, fresh, s->u.ifs.elseBody); return;
    case ST_WHILE: collectFreshLocals(a, fresh, s->u.whiles.body); return;
    case ST_BLOCK:
        for (size_t k = 0; k < s->u.block.stmts.len; k++)
            collectFreshLocals(a, fresh, *(Stmt **)vecAt(&s->u.block.stmts, k));
        return;
    case ST_MATCH:
        for (size_t k = 0; k < s->u.match.arms.len; k++)
            collectFreshLocals(a, fresh, (*(MatchArm **)vecAt(&s->u.match.arms, k))->body);
        return;
    default: return;
    }
}


/**
 * @brief Grow the field table on demand (doubling, starting at 4) and return the grown table.
 *
 * The new array is allocated in the checker's arena: pointers inside `Sym` only ever grow, the old
 * array is left to the arena's bulk reclamation, and there is no free path to maintain. **No cap**:
 * a cap would change promotion decisions.
 *
 * @param c     Checker.
 * @param s     Binding to grow.
 * @param need  Minimum number of slots the table must hold.
 * @return      The grown table (callers usually ignore it; `s->fields` is already updated).
 */
static SymField *symFieldsGrow(Checker *c, Sym *s, int need) {
    if (s->fieldsCap >= need) return s->fields;
    int cap = s->fieldsCap ? s->fieldsCap : 4;
    while (cap < need) cap *= 2;
    /* **Must be zeroed**: in the new table, slots past `nfields` have no writer for
 * `.src`/`.srcSym`/`.minReq` (`fieldDepthEntry` only writes `.name`/`.depth`), while
 * `promoteFieldsAt` reads `.src` for every index < `nfields` and dereferences it as an `Expr *`.
 * With `arenaAlloc` that is an uninitialized heap pointer, and `promoteInto2` crashes when it
 * dereferences it. Zeroing turns a slot with no source into `src == NULL` (`promoteFieldsAt` just
 * continues) and `.minReq == 0` ("must outlive this frame", the conservative direction). */
    SymField *nf = (SymField *)arenaAllocZero(c->arena, (size_t)cap * sizeof *nf);
    for (int i = 0; i < s->nfields; i++) nf[i] = s->fields[i];
    s->fields = nf;
    s->fieldsCap = cap;
    return nf;
}


/**
 * @brief Find, or create on demand, the depth slot of one reference field.
 *
 * @param c      Checker.
 * @param s      Binding's reference field table.
 * @param field  Field name (interned in the AST, so it cannot dangle).
 * @param create Whether to create a slot when the field is not in the table yet.
 * @return       Pointer to the field's depth slot; NULL when `create` is false and there is no slot.
 *               The pointer is valid only until the next `symFieldsGrow` on this binding: growing
 *               the table copies it, so callers must use the slot before touching the table again.
 */
int *fieldDepthEntry(Checker *c, Sym *s, const char *field, bool create) {
    if (!s || !field) return NULL;
    for (int i = 0; i < s->nfields; i++)
        if (s->fields[i].name && strcmp(s->fields[i].name, field) == 0) return &s->fields[i].depth;
    if (!create) return NULL;
    symFieldsGrow(c, s, s->nfields + 1);
    s->fields[s->nfields].name  = field;          /* interned in the AST, so it cannot dangle */
    s->fields[s->nfields].depth = 0;
    return &s->fields[s->nfields++].depth;
}

/**
 * @brief Recompute a binding's effective depth after its field table changed.
 *
 * What is read is the deepest reference the binding may still carry, i.e. the maximum of the
 * fallback slot and all field slots; it is an upper bound and may only grow.
 *
 * @param s  Binding whose field table was just updated; NULL is allowed and ignored.
 */
static void refreshRootDepth(Sym *s) {
    if (!s) return;
    int m = s->otherDepth;
    for (int i = 0; i < s->nfields; i++) if (s->fields[i].depth > m) m = s->fields[i].depth;
    /* The recorded depth of the root may only grow: it is an upper bound over the live
     * pointers in the binding, so a value may be reported too deep but never too
     * shallow. Letting it drop is unsound: storing a deep value into one field and then
     * a shallow value into another shrinks the root, while the shallow store does not
     * erase the pointer still live in the first field, so a later whole-value copy or
     * return is accepted. Three counterexamples of that shape reproduced as an ASan
     * heap-use-after-free. */
    if (anRefDepth(s) > m) m = anRefDepth(s);
    anSetRefDepth(s, m);
}

/**
 * @brief Remember the source expression last written into a field slot.
 *
 * Only shapes that can point at a site are recorded: `null` and literals are not, since recording
 * them would evict the real source. The comparison base is this write's depth `srcDepth`, not the
 * weakly updated `depth` (which takes the maximum, so a later `null` would look deeper and clear the
 * source).
 *
 * @param root   Binding whose field table is updated; may be NULL.
 * @param field  Field name; NULL for a whole-object or element write.
 * @param d2     Depth of this write.
 * @param src    Stored expression; may be NULL.
 */
static void noteFieldSrc(Checker *c, Sym *root, const char *field, int d2, Expr *src) {
    if (!root || !src) return;
    if (src->kind != EX_IDENT && src->kind != EX_FIELD && src->kind != EX_INDEX &&
        src->kind != EX_NEW   && src->kind != EX_GENCALL) return;
    /* Only a value that **can carry a reference** is worth recording. `n.val = m` (i64) reaches here
 * too (a root type's field may hold a reference); recording it as a source only makes promotion try
 * to promote an expression it cannot promote and reject a normal shape. */
    if (!src->type || !typeContainsRef(c->tt, tsub(c, src->type))) return;
    /* Store the source flattened to its root expression: an intermediate binding (`p`, `pt`, `q`) may
 * already be out of scope by promotion time, when `lookup` cannot find it and `promoteInto2` stops
 * at "no source" -- the site then stays at the lexical level while the returned chain already points
 * at it. A root expression (such as `new`) has no such problem.
 *
 * Do **not** record when the root is a zero value/literal or a binding without a source
 * (`p.next = saved`, whose root is `null`): such a source cannot be promoted, and recording it only
 * makes `promoteFieldsAt` answer false and reject a normal shape such as `saved = p`. The only use of
 * a source is promotion, so an unpromotable source has no value. */
    /* Store the source flattened to its root expression (the last-round replay has no scopes, so
 * `lookup` cannot find intermediate bindings), and keep that binding in the separate `srcSym` slot:
 * flattening loses its **field table** (`b.next = ca` is recorded on `b`), which cycle/chain
 * promotion must be able to reach. A `Sym` lives in the checker's arena and stays usable after its
 * scope ends. */
    Sym *srcSym = (src->kind == EX_IDENT) ? lookup(c, src->u.ident.name) : NULL;
    {
        Expr *r = originOf(c, src, 0);
        if (!r) return;
        if (r->kind == EX_NULL || r->kind == EX_INT || r->kind == EX_FLOAT ||
            r->kind == EX_BOOL || r->kind == EX_STR) return;
        if (r->kind == EX_IDENT) return;      /* cannot trace back to a site (a parameter, a binding with no source) */
        src = r;
    }
    if (!field) {
        /* A write with no single field -- whole-value copy, element write, a call through `mut ref` -- goes
 * into the `otherSrc` slot. The update rule is the same as for a field slot: compare this write's
 * `d2`, not the weakly updated `depth`, or a later `null` would look deeper and evict the real
 * source. */
        if (d2 >= root->otherSrcDepth) {
            /* On the first recorded source, set `otherMinReq` to this write's depth: 0 means "must outlive this
 * frame", a very strong assertion that, used as the default, makes every promotion try to promote a
 * site that does not need it and fail. Afterwards `promoteFieldsAt` only tightens it. */
            if (!root->otherSrc) root->otherMinReq = d2;
            root->otherSrc = src;
            root->otherSrcSym = srcSym;
            root->otherSrcDepth = d2;
        }
        return;
    }
    int n = -1;
    for (int i = 0; i < root->nfields; i++)
        if (root->fields[i].name && strcmp(root->fields[i].name, field) == 0) { n = i; break; }
    if (n < 0) {
        /* **Create** a slot when it does not exist. Writing only existing slots would leave two-level
 * projections such as `bx.mid.next = p` without a slot forever: declaring `{ mid: { next: null } }`
 * creates only `mid`, so nobody records the source and the return-value check cannot reach that
 * allocation site. */
        symFieldsGrow(c, root, root->nfields + 1);
        n = root->nfields++;
        root->fields[n].name     = field;   /* interned in the checker's arena, so it cannot dangle */
        root->fields[n].depth    = 0;
        root->fields[n].src      = NULL;
        root->fields[n].srcSym   = NULL;
        root->fields[n].srcDepth = 0;
        /* The threshold starts at this write's depth, not 0 (0 means "must outlive this frame", a very
 * strong assertion): a new slot's source now lives at least until `d2`, and afterwards
 * `promoteFieldsAt` only tightens it. Starting at 0 would make a normal promotion such as
 * `head = b` (whose `next` holds the previous head) promote a site that never needs to reach the
 * home level, answer false and reject it. */
        root->fields[n].minReq   = d2;
    } else if (!root->fields[n].src) {
        root->fields[n].minReq = d2;        /* first source recorded for this existing slot */
    }
    if (dbgOn("EXTC_DBG_FS"))
        fprintf(stderr, "[fs] %s.%s d2=%d oldSrcDepth=%d srckind=%d\n", root->name,
                field, d2, root->fields[n].srcDepth, (int)src->kind);
    if (d2 >= root->fields[n].srcDepth) {
        root->fields[n].src = src;
        root->fields[n].srcSym = srcSym;
        root->fields[n].srcDepth = d2;
    }
}

/**
 * @brief Record the depth of a write that reaches a binding.
 *
 * A reference-typed binding's `refDepth` (`n: mut ref node`) may only rise, never fall: lowering it
 * would overwrite "what I point at" with "what the pointee contains", and let a dangling pointer be
 * accepted. An ordinary struct binding may fall, which the strong field-slot update needs.
 *
 * @param c      Checker; `c->curStoreVal` is the stored expression.
 * @param root   Binding whose field table is updated; may be NULL.
 * @param field  Field name; NULL for a whole-object or element write.
 * @param d2     Depth of the stored value.
 */
void noteFieldDepthWrite(Checker *c, Sym *root, const char *field, int d2) {
    if (!root) return;
    noteFieldSrc(c, root, field, d2, c->curStoreVal);   /* the depth record is left untouched */
    /* A field write through a reference-typed binding (`n: mut ref node`) writes a
     * field of the pointee, and `refreshRootDepth` recomputes the root as the max over
     * the field slots, which replaces what I point at (depth 2) with what is stored
     * inside the object I point at (the field depth, 0). A later `keeper = n` was then
     * accepted and dangled (confirmed with ASan). The fix: for a reference-typed
     * binding, `refDepth` may only be moved toward the longer-lived value, never
     * lowered. A struct binding that is not a reference may still drop, and that is
     * exactly what the strong update is for. */
    bool isRefRoot = root->type && tsub(c, root->type)->kind == TY_REF;
    int  before    = anRefDepth(root);
    if (!field) {                                  /* whole-object assignment or element write */
        /* An element write invalidates no other element or field, so it must neither
         * clear the field table nor overwrite `otherDepth`. The old behavior cleared the
         * table and wrote `otherDepth = 0`, so `a[1] = x; a[0] = null` let a whole-value
         * escape through. */
        if (d2 > root->otherDepth) root->otherDepth = d2;
        refreshRootDepth(root);
        if (isRefRoot && anRefDepth(root) < before) anSetRefDepth(root, before);   /* keep the pointee */
        return;
    }
    int *slot = fieldDepthEntry(c, root, field, true);
    if (!slot) {                                   /* full table: the fallback slot takes the max */
        if (d2 > root->otherDepth) root->otherDepth = d2;
    } else if (root->addressed) {                  /* address taken: aliases may write, take max */
        if (d2 > *slot) *slot = d2;
    } else if (root->fieldsComplete) {
        /* First step of the data-flow part: with a complete field table, the new value
         * replaces the old one in this slot, so the old value is not a property of
         * any slot of the container, and the root is recomputed skipping it. That is the
         * strong update. It is sound because the root record is an upper bound over all
         * slots: with a complete table, removing an edge that does not hold leaves an
         * upper bound over the rest. The depth is not shrunk out of thin air. */
        *slot = d2;
        int m = root->otherDepth;
        for (int i = 0; i < root->nfields; i++) {
            if (root->fields[i].name && strcmp(root->fields[i].name, field) == 0) continue;
            if (root->fields[i].depth > m) m = root->fields[i].depth;
        }
        anSetRefDepth(root, m);
        if (isRefRoot && anRefDepth(root) < before) anSetRefDepth(root, before);   /* keep the pointee */
        return;
    } else {
        /* An incomplete field table forbids any drop: the missing slots may hold values.
         * This is how a real `stack-use-after-scope` was built once. `var h3 = h` dropped
         * the `q` slot, so after `h3.p = null` the depth of `q` vanished and `return h3`
         * was accepted; the regression test
         * `a strong-update regression` caught it. */
        *slot = d2;
    }
    refreshRootDepth(root);
    /* Do not forget what a reference-typed binding points at: the field table only
     * describes what is stored inside the pointee, so `refDepth` is restored here. */
    if (isRefRoot && anRefDepth(root) < before) anSetRefDepth(root, before);
}

/**
 * @brief Record a whole-aggregate assignment while keeping per-field sources.
 *
 * Recording only `h.otherDepth = depth(t)` would lose `t`'s per-field allocation sites, and a later
 * safe `return h` would be rejected. Copied exactly when the source table is complete; falls back to
 * the conservative aggregate update when the destination is exposed or the source is incomplete.
 *
 * @param c      Checker.
 * @param dst    Assignment destination binding.
 * @param value  Assigned aggregate value.
 * @param d2     Depth of that value.
 */
void noteWholeValueDepthWrite(Checker *c, Sym *dst, Expr *value, int d2) {
    if (!dst) return;

    Sym *src = value && value->kind == EX_IDENT ? identBindOf(value) : NULL;
    if (!dst->addressed && src && src != dst && src->fieldsComplete) {
        symFieldsGrow(c, dst, src->nfields > 0 ? src->nfields : 1);
        dst->nfields = src->nfields;
        for (int i = 0; i < src->nfields; i++) dst->fields[i] = src->fields[i];
        dst->otherDepth = src->otherDepth;
        dst->fieldsComplete = true;

        int m = dst->otherDepth;
        for (int i = 0; i < dst->nfields; i++)
            if (dst->fields[i].depth > m) m = dst->fields[i].depth;
        anSetRefDepth(dst, m);
        return;
    }

    noteFieldDepthWrite(c, dst, NULL, d2);
}
/**
 * @brief Look up a parameter position by name.
 *
 * Parameter shadowing is a legal language feature, so matching by name can pick the wrong one; when
 * an expression is at hand, use `paramIndexOfExpr` (which compares symbols).
 *
 * @param f     Function to search; may be NULL.
 * @param name  Parameter name; may be NULL.
 * @return      Zero-based parameter index; -1 when it is not a parameter.
 */
int paramIndexByName(FuncDef *f, const char *name) {
    if (!f || !name) return -1;
    for (size_t i = 0; i < f->params.len; i++)
        if (strcmp((*(Param **)vecAt(&f->params, i))->name, name) == 0) return (int)i;
    return -1;
}

/**
 * @brief Fetch the binding an expression root resolves to, without a scope lookup.
 *
 * `placeRoot` answers the same question, but it goes through the checker's scopes, and scopes exist
 * only while a function body is being checked; effect summaries run after that. The resolver already
 * attaches a `Sym` to `EX_IDENT` nodes, so no scope is needed here.
 *
 * @param e  Expression.
 * @return   The root identifier's binding; NULL when it is not an identifier or is unresolved.
 */
static Sym *rootSymNoScope(Expr *e) {
    /* The **scope-free** version of question 3 (the summary pass runs after all function bodies are
 * checked, when no scope can be looked up -- the root cause). The mask includes `SIGN` and keeps the
 * 16-hop limit; that difference is now expressed in the mask. */
    Expr *leaf = extcRootLeaf(e, EXTC_ROOT_FIELD | EXTC_ROOT_INDEX | EXTC_ROOT_DEREF | EXTC_ROOT_SIGN, 16);
    return leaf ? identBindOf(leaf) : NULL;
}

/**
 * @brief Tell whether a value names storage that no frame owns, without a scope lookup.
 *
 * The scope-free twin of `exprOutOfFrame`: the summary pass runs after the bodies have been
 * checked, so the answer comes from the binding the resolver pinned on the node. Storage the
 * substrate handed out (`extc_buf_reserve`/`extc_buf_slotReserve`, a `plate` view) and a
 * `global` outlive every frame; storing such a value into a container publishes nothing of the
 * caller, so the summary records no constraint on any argument.
 *
 * @param e  Value expression; NULL allowed.
 * @return   True when every storage the value names outlives this frame.
 */
/**
 * @brief Compare a callee name against a plain function name, ignoring module qualification.
 *
 * Declarations carry their module path (`std$sys$heap$extc_viewOf`), while the primitives this file
 * reasons about are named by their last segment.
 *
 * @param name  Declaration name; NULL allowed.
 * @param want  Unqualified name to look for.
 * @return      True when the last `$`-separated segment of `name` equals `want`.
 */
static bool plainFnNameIs(const char *name, const char *want) {
    if (!name) return false;
    const char *last = strrchr(name, '$');
    return strcmp(last ? last + 1 : name, want) == 0;
}

/**
 * @brief Scope-free twin of `rootSymNoScope`'s lifetime question, for a stored value.
 *
 * The effects pass runs after the scopes are gone, so it cannot ask `exprOutOfFrame`; this walker
 * unwraps the shapes that pass a value through unchanged and answers whether the value came from
 * storage that outlives the current frame. `extc_viewOf(p, n)` inherits `p`'s lifetime, and a call
 * whose declaration says `Ret=0` hands back exactly what it was given.
 *
 * @param e  The value being stored, or NULL.
 * @return   True when the value provably outlives this frame, so storing it is not "unknown".
 */
static bool valueOutOfFrameNoScope(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_SIGN:  return valueOutOfFrameNoScope(e->u.sign.operand);
    case EX_CONV:  return valueOutOfFrameNoScope(e->u.conv.operand);
    case EX_TRY:   return valueOutOfFrameNoScope(e->u.try_.operand);
    case EX_DEREF: return valueOutOfFrameNoScope(e->u.deref.operand);
    default: break;
    }
    if (exprIsCallKind(e) || e->kind == EX_GENCALL) {
        FuncDef *fd = planCallee(e);
        /* The summary pass runs after the bodies, and a plain call is not always pinned to its
         * declaration at that point: fall back to the name written at the call site, which is all
         * the primitive needs (it is dispatched by name). */
        const char *cn = (fd && fd->name) ? fd->name
                       : (e->kind == EX_GENCALL) ? e->u.gencall.name
                       : (e->kind == EX_CALL && e->u.call.callee
                          && e->u.call.callee->kind == EX_IDENT)
                             ? e->u.call.callee->u.ident.name : NULL;
        if (fd && fd->extRetFresh) return true;      /* the declaration promises it */
        if (plainFnNameIs(cn, "extc_viewOf") || plainFnNameIs(cn, "extc_viewOfT")) {
            Vec *as = (e->kind == EX_CALL) ? &e->u.call.args :
                      (e->kind == EX_METHOD) ? &e->u.method.args :
                      (e->kind == EX_GENCALL) ? &e->u.gencall.args : &e->u.assoc.args;
            return as->len >= 1 && valueOutOfFrameNoScope(*(Expr **)vecAt(as, 0));
        }
    }
    Sym *sy = rootSymNoScope(e);
    return sy && sy->outOfFrame;
}

/**
 * @brief Tell which parameter of `f` a value `e` comes from, by symbol rather than by spelling.
 *
 * The summary records "argument j was stored", and the call site checks only that argument, so the
 * answer has to survive shadowing; callers that have only a name use `paramIndexByName`.
 *
 * @param c  Checker.
 * @param f  Function.
 * @param e  Value expression.
 * @return   Parameter index; -1 when it does not come from a parameter.
 */
static int paramIndexOfExpr(Checker *c, FuncDef *f, Expr *e) {
    (void)c;
    if (!f || !e) return -1;
    Sym *root = rootSymNoScope(e);
    if (!root) return -1;
    EXTC_DBG_ASSERT(anParamSymCount(f) <= 64);         /* must equal the array the struct declares */
    for (int i = 0; i < anParamSymCount(f); i++)
        if ((Sym *)anParamSyms(f)[i] == root) return i;
    return -1;
}

/**
 * @brief Record the summary bits set by storing value `e` into an object `f` owns.
 *
 * An assignment through a `mut ref` parameter, or into an object freshly allocated in this frame,
 * may hand a pointer to the caller. The summary is recorded per parameter: whether the address came
 * from the argument (address flow) or a pointer read out of the argument's contents (content flow);
 * the call site only checks the bits that were set.
 *
 * @param c        Checker; the type judgement is skipped when NULL.
 * @param f        Function whose summary is being filled in.
 * @param e        Value being stored.
 * @param i        Index of the destination container parameter; -1 when the destination is not a
 *                 parameter of `f`.
 * @param intoHome True when the destination is an object freshly allocated in this frame, false
 *                 when it is a `mut ref` parameter.
 * @param fresh    Names allocated in this frame; values from them need no constraint at the call
 *                 site.
 */
static void classifyStoredValue(Checker *c, FuncDef *f, Expr *e, int i, bool intoHome, Vec *fresh) {
    if (!e || !f) return;
    /* A one-payload variant construction (`some(v)`, `success(v)`) holds exactly what `v`
     * holds -- one tag and one copy -- so classify the payload, not the wrapper: the wrapper
     * is not a second source of references. SSO `string` keeps its pool block in an `option`
     * field (`self.big = some(blk)`), and without this the store reads as unattributable. */
    if (e->kind == EX_ENUMVAL && e->u.enumval.args.len == 1)
        e = *(Expr **)vecAt(&e->u.enumval.args, 0);
    /* Address flow: the address of a place is stored, so that place has to live at least
     * as long as the container it is stored into. */
    if (e->kind == EX_REF) {
        int j = paramIndexOfExpr(c, f, e->u.ref.operand);
        if (j >= 0) {
            if (intoHome) anSetHomeAddrMask(f, anHomeAddrMask(f) | (((uint64_t)1 << j)));
            else if (i >= 0) anSetAddrMask(f, anAddrMask(f) | (((uint64_t)1 << j)));
        } else {
            anSetAddrFromLocal(f, true);              /* local address: a different problem */
        }
        return;
    }
    /* A value that comes from a parameter must be classified: is it the pointer itself,
     * or a pointer read out of a container?
     *   - `s.r = target`, where `target` is a pointer parameter, stores the caller's own
     *     pointer. That is address flow: the call site has to guarantee that what it
     *     points at lives at least as long as the destination.
     *   - `n.next = l.head` reads a pointer out of the contents of a parameter. That is
     *     content flow.
     * The first version treated both as content flow, and ref arg too deep case
     * went from being rejected to passing. With this slot wrong, the call-site
     * rule that requires whatever an argument points at to outlive the destination
     * accepts a dangling pointer instead. */
    {
        int j = paramIndexOfExpr(c, f, e);
        if (j >= 0) {
            /* A scalar carries no reference and so imposes no lifetime constraint;
             * saying otherwise would make `vector<i32>::push` a false positive. A type
             * that mentions a type parameter, however, counts as carrying a reference:
             * the summary is computed on the template, where `T` is still opaque. Without
             * that, the `Cont(v)` slot of `vector<T>::push` would record no parameter at
             * all, the call site would check nothing, and a real dangling pointer would be
             * accepted. The cost is zero, because the call site looks at the concrete
             * argument types: in `push(ref v, 5)` the `5` is i32, so that step is
             * skipped. */
            bool carrier = (c && e->type)
                         ? (typeContainsRef(c->tt, tsub(c, e->type)) || mentionsParam(tsub(c, e->type)))
                         : true;
            bool isPtr = (e->kind == EX_IDENT) && e->type &&
                         (e->type->kind == TY_REF || ttIsViewType(e->type));
            if (carrier) {
                if (isPtr) {                      /* address flow: the caller's pointer is stored */
                    if (intoHome) anSetHomeAddrMask(f, anHomeAddrMask(f) | (((uint64_t)1 << j)));
                    else if (i >= 0) anSetAddrMask(f, anAddrMask(f) | (((uint64_t)1 << j)));
                } else {                          /* content flow: pointer read from a container */
                    if (intoHome) anSetHomeContMask(f, anHomeContMask(f) | (((uint64_t)1 << j)));
                    else if (i >= 0) anSetContMask(f, anContMask(f) | (((uint64_t)1 << j)));
                }
            }
            return;
        }
    }
    if (e->kind == EX_NEW) return;                /* freshly allocated, so it is trivially safe */
    /* Storage no frame owns: a substrate reservation (signed `Ret=0`), a `plate` view, a
     * `global`. Storing it cannot dangle on any argument, so it is as safe as a fresh
     * allocation for the purpose of this summary. Without this, the SSO `string`'s
     * `alloc` recorded "parameter 0 may receive anything", every `push`/`append` caller
     * inherited `otherMask`, and the call-site rule collapsed to "an argument may not live in
     * any block" (`statemachine`'s `step` could not be called with a frame local). */
    if (valueOutOfFrameNoScope(e)) return;
    /* A variant construction with **no payload** (`none`, and any payload-free enum variant)
     * holds no reference, whatever the union's type says: the payload is simply not there.
     * Without this, `self.big = none` -- how an SSO string clears its pool view -- marks the
     * whole container as "stores something unknown", every caller of `push` inherits
     * `otherMask`, and the call-site rule turns into the strictest one there is: an argument
     * of a caller may not live in any block at all. `failure(e)` and `some(v)` carry a value
     * and are classified as before. */
    if (e->kind == EX_ENUMVAL && e->u.enumval.args.len == 0) return;
    { const char *vr = placeRootName(e);          /* `l.head = n`: the source is a fresh local */
      if (vr && vecHasName(fresh, vr)) return; }
    if (c && e->type && !typeContainsRef(c->tt, e->type)) return;   /* scalar, trivially safe */
    if (i >= 0) {
        anSetOtherMask(f, anOtherMask(f) | (((uint64_t)1 << i)));       /* not sure, so stay conservative */
    }
}

static void collectEffectsExpr(Checker *c, FuncDef *f, Expr *e);

typedef struct {
    Checker *checker;
    FuncDef *function;
    Vec *fresh;
    AstVisit visit;
} EffectWalk;

/** @brief Collect all effects of this operand using the ordinary expression walk. */
static bool effectOperand(void *ctx, Expr *e) {
    EffectWalk *walk = ctx;
    collectEffectsExpr(walk->checker, walk->function, e);
    return true;
}

/** @brief Attribute stores before visiting the target and value. Keep the
 * per-function summary and the set of freshly allocated names throughout
 * the walk, including nested task and domain blocks. */
static bool effectStatement(void *ctx, Stmt *s) {
    EffectWalk *walk = ctx;
    if (s->kind == ST_ASSIGN) {
        Checker *c = walk->checker;
        FuncDef *f = walk->function;
        Vec *fresh = walk->fresh;
        /* Is the target a container named by a `mut ref` parameter?
        * `l.head = ...`, `*p = ...`, and `l.buf[i] = ...` all are. */
        const char *dstRoot = placeRootName(s->u.assign.target);
        int i = paramIndexByName(f, dstRoot);
        if (i >= 0) {
            /* Destination: the container parameter `i` names. */
            Param *p = *(Param **)vecAt(&f->params, i);
            if (p->type && p->type->kind == TY_REF && p->type->mut)
                classifyStoredValue(c, f, s->u.assign.value, i, false, fresh);
        } else if (dstRoot && vecHasName(fresh, dstRoot)) {
            /* Destination: an object freshly allocated in this frame
            * (`n.next = l.head`, `n.owner = ref l`). This is the store into the home
            * arena, which is where the content flow of `push` comes from. */
            classifyStoredValue(c, f, s->u.assign.value, -1, true, fresh);
        }
    }
    if (s->kind == ST_DOMAIN || s->kind == ST_MATCH) {
        /* A domain selector and static arm generators are syntax, not
         * stores performed by this body. A match does read its subject. */
        if (s->kind == ST_MATCH) effectOperand(ctx, s->u.match.scrutinee);
        AstVisit bodies = {NULL, effectStatement, ctx};
        return astWalkStmtChildren(s, &bodies);
    }
    return astWalkStmtChildren(s, &walk->visit);
}

/** @brief Collect stores from one statement tree in source order. */
static void collectEffectsStmt(Checker *c, FuncDef *f, Stmt *s, Vec *fresh) {
    if (!s) return;
    EffectWalk walk = {c, f, fresh, {effectOperand, effectStatement, &walk}};
    effectStatement(&walk, s);
}

/**
 * @brief Tell whether a function type can neither take nor hand out a reference.
 *
 * Only the signature is inspected: no parameter type contains a reference and the return type does
 * not either. When such a `fn` value is called indirectly, the caller has no reference that can flow
 * in through it and the callee has none that can flow out -- so that indirect call **cannot**
 * publish a caller's reference elsewhere, and the summary need not be marked incomplete for it (see
 * `collectEffectsExpr`).
 *
 * @param tt  Type table (interprets generic arguments).
 * @param t   Type; returns false when it is not `fn(...) -> ...` (conservative: an unknown shape does
 *            not get this exemption).
 * @return    True when the signature contains no reference at all.
 */
static bool fnTypeCarriesNoRef(TypeTable *tt, Type *t) {
    if (!t || t->kind != TY_FN) return false;
    for (size_t i = 0; i < t->params.len; i++)
        if (typeContainsRef(tt, *(Type **)vecAt(&t->params, i))) return false;
    if (t->ret && typeContainsRef(tt, t->ret)) return false;
    return true;
}

/**
 * @brief Is this call deferred because its subject is a type parameter?
 *
 * `k.hash()` inside `hashMap<K,V>` (`k: K`), `T == T`, or an indirect call through a `fn` value whose
 * signature mentions `T` cannot be resolved while the template is being checked: there is no struct
 * behind `T` yet. The instance round resolves the same call site once the type argument is known, so a
 * template summary must not be poisoned by it -- see the caller.
 *
 * @param e  Call expression.
 * @return   True when the subject (receiver, explicit type arguments or callee type) mentions a type
 *           parameter.
 */
static bool callSubjectMentionsParam(Expr *e) {
    if (!e) return false;
    if (e->kind == EX_METHOD && e->u.method.recv) return mentionsParam(e->u.method.recv->type);
    if (e->kind == EX_ASSOC) {
        for (size_t i = 0; i < e->u.assoc.targs.len; i++)
            if (mentionsParam(*(Type **)vecAt(&e->u.assoc.targs, i))) return true;
        for (size_t i = 0; i < e->u.assoc.args.len; i++)
            if (mentionsParam((*(Expr **)vecAt(&e->u.assoc.args, i))->type)) return true;
        return false;
    }
    if (e->kind == EX_CALL && e->u.call.callee) return mentionsParam(e->u.call.callee->type);
    return false;
}

/**
 * @brief Tell whether a call target is a builtin that provably retains nothing.
 *
 * These are dispatched by the checker or by the code generator and have no declaration to take a
 * summary from, so the effect walk has to recognize them by name. Every one of them is safe to
 * treat as storing nothing: the print family writes to the output buffer, trap does not return, and
 * the three view/size doors only re-type a pointer the caller already holds (the same promise
 * extc_viewOf makes in its "effects Addr=0 Cont=0" clause).
 *
 * The comparison is on the LAST component of a dollar-separated name, because a call reached
 * through a module is written mod$name. Matching the whole string missed every qualified call:
 * io$print inside io$println, heap$extc_viewOf inside buf::withCap. Marking those unresolved made
 * the enclosing summary incomplete, and an incomplete callee forces EVERY caller to prove that all
 * of its reference arguments outlive the callee place, so vector::from(a[..]) was rejected for a
 * local array that the base tier accepted.
 *
 * @param name  Callee name as written; may be module-qualified.
 * @return      True when the builtin provably retains nothing.
 */
static bool isRetainsNothingBuiltin(const char *name) {
    static const char *const BASE[] = {"print", "println", "flush", "trap",
                                       "extc_sizeOf", "extc_viewOf", "extc_viewOfT",
                                       /* The substrate's C doors: they carve or hand back address
                                        * space the caller already asked for, and none of them keeps a
                                        * reference the caller passed in. Without them here the
                                        * bodies of the string and container methods become
                                        * "unanalysable", and an unanalysable body forces every
                                        * caller to prove that all of its reference arguments outlive
                                        * the callee place -- the coroutine state machine was rejected
                                        * for a frame reference it had every right to pass. */
                                       "extc_buf_reserve", "extc_buf_slotReserve",
                                       "extc_buf_release", "extc_buf_discard",
                                       "extc_buf_span", "extc_buf_live",
                                       "extc_buf_releaseRefs",
                                       /* The weak-reference door: it reads the address and the
                                        * slot tag of an object the caller already holds and keeps
                                        * neither, so a call to it must not be read as "this callee
                                        * may store the reference" -- that turned weak::of into a
                                        * pin of its argument and kept every probed object alive. */
                                       "weakAddr", "weakTag", "weakGen", "weakUpgrade",
                                       /* The slot write: it stores the value the caller passed into
                                        * storage the caller also passed, which makes that value a
                                        * stored reference, not an unanalysable call. */
                                       "elemPut"};
    if (!name) return false;
    const char *last = strrchr(name, '$');
    last = last ? last + 1 : name;
    for (size_t i = 0; i < sizeof BASE / sizeof BASE[0]; i++)
        if (strcmp(last, BASE[i]) == 0) return true;
    return false;
}

/**
 * @brief Record the calls in an expression and the callees they reach.
 *
 * A call that cannot be resolved sets `anEffUnknown(f)`, and the summary stays incomplete forever;
 * no check may then be relaxed on its strength. The edges recorded are the function's call graph,
 * closed afterwards by `computeEffectsTransitive`.
 *
 * @param c  Checker.
 * @param f  Function whose callee table and summary are being filled in.
 * @param e  Expression to walk; NULL allowed.
 */
static void collectEffectsExpr(Checker *c, FuncDef *f, Expr *e) {
    if (!e) return;
    /* A checked scalar tryFrom is built from comparisons and a tag.
     * Its operand is still visited below, including any real calls. */
    if (exprIsCallKind(e) && !planCallee(e) && !planConstruction(e)) {
        /* A call through a `fn` **value** (no `FuncDef` on the node).
         *
         * When the value came from a **table slot that carries an `effects` clause**, that clause
         * is exactly as authoritative as an `extern!` declaration -- it is the same parser, the
         * same three keys, and the checker already builds the call-site signature out of it. So
         * merge it into this function's summary and keep the summary **complete**; marking it
         * unknown instead made every caller of a wrapper pay the worst case, even when the slot
         * said "I store nothing":
         *
         *     fn rgb(api: ref cairoApi, cr: ref void, …) { api.setSourceRgb(cr, …) }
         *     // `setSourceRgb` is signed `Addr=0 Cont=0`, yet `rgb`'s summary would come out
         *     // incomplete ⇒ its callers could not pass a frame-local pointer
         *     // ("points into a deeper scope (depth 1) than the arena this call may store it
         *     // it in").
         *
         * A `fn` value that did **not** come from a signed slot (a local copy, a parameter, an
         * unsigned slot) still has nothing to go on: the summary stays incomplete, conservatively.
         * Note this is the same trade the extern path makes: the clause is believed, and the whole
         * basis for believing it is that the author wrote it. */
        FieldDef *sfd = NULL;
        if (e->kind == EX_CALL && e->u.call.callee && e->u.call.callee->kind == EX_FIELD)
            sfd = planField(e->u.call.callee);
        else if (e->kind == EX_METHOD && e->u.method.recv && e->u.method.recv->kind == EX_FIELD)
            sfd = planField(e->u.method.recv);
        if (sfd && sfd->hasEffects) {
            Vec *args = (e->kind == EX_CALL)  ? &e->u.call.args :
                        (e->kind == EX_METHOD) ? &e->u.method.args : &e->u.assoc.args;
            uint64_t addr = sfd->effAddrMask, cont = sfd->effContMask;
            for (size_t j = 0; j < args->len && j < EFF_MAX_PARAMS; j++) {
                if (!(((addr | cont) >> j) & 1u)) continue;      /* this argument is not kept */
                Expr *a = *(Expr **)vecAt(args, j);
                if (a && a->kind == EX_REF) a = a->u.ref.operand; /* `f(ref x)` stores `&x` */
                int pi = paramIndexByName(f, placeRootName(a));
                if (pi >= 0) {
                    if ((addr >> j) & 1u) anSetAddrMask(f, anAddrMask(f) | (((uint64_t)1 << pi)));
                    if ((cont >> j) & 1u) anSetContMask(f, anContMask(f) | (((uint64_t)1 << pi)));
                } else {
                    /* It keeps something that does not trace back to a parameter of mine: say so
                     * in the one way the summary has (`otherMask` = "not attributable"), which the
                     * call site reads as the strictest case. */
                    anSetOtherMask(f, anOtherMask(f) | (1u));
                }
            }
        } else if (c->substParams && c->substArgs && c->substParams->len > 0
                   && e->kind == EX_METHOD && e->u.method.recv) {
            /* **Instance context**: the receiver's type is concrete now, so a method call that could
             * not be resolved on the template (`k.hash()` inside `hashMap<K,V>`, where `k: K`) resolves
             * here. Recording the edge is what lets this instance's summary come out complete; without
             * it the unknown set on the template survives and every caller of `remove`/`contains` --
             * which reach `find` -- pays the worst case, so it cannot pass a view argument at all.
             * Only the summary of the *current* collection is affected: the conservative template
             * answer (`generic borrowed store case` relies on it) stays as it is. */
            Type *rt = tsub(c, e->u.method.recv->type);
            FuncDef *md = rt ? findMethod(ttBase(rt), e->u.method.name) : NULL;
            if (md) {
                bool seen = false;
                for (size_t k = 0; k < f->callees.len; k++)
                    if (*(FuncDef **)vecAt(&f->callees, k) == md) { seen = true; break; }
                if (!seen) *(FuncDef **)vecPush(&f->callees) = md;
            } else {
                anSetEffUnknown(f, true);
            }
        } else if (e->kind == EX_CALL && e->u.call.callee && e->u.call.callee->kind == EX_IDENT &&
                   e->u.call.callee->u.ident.name &&
                   isRetainsNothingBuiltin(e->u.call.callee->u.ident.name)) {
            /* These are builtins dispatched by name, so there is no declaration to take a summary
             * from; none of them retains a reference. Treating them as unknown made every function
             * that prints, or that builds a buf<T>, incomplete, and an incomplete summary forces the
             * caller to prove that *every* reference argument outlives the callee place: show(v: val)
             * (which matches and prints) could not be called with a value read out of a container
             * (hetero values case), and vector::from(a[..]) was rejected for a local
             * array (from case) only because buf::withCap calls extc_viewOfT. */
        } else if (e->kind == EX_CALL && e->u.call.callee
                   && fnTypeCarriesNoRef(c->tt, tsub(c, e->u.call.callee->type))) {
            /* An indirect call through a `fn` value whose signature has neither reference parameters nor a
 * reference return: the caller cannot pass a reference in and the callee cannot hand one out, so it
 * cannot publish the caller's reference. The summary stays complete (otherwise every library
 * function taking a callback would drag its caller into the worst case: `apply(buf, inc)` would
 * report "effects could not be fully analyzed"). */
        } else if (e->kind == EX_GENCALL && e->u.gencall.name &&
                   isRetainsNothingBuiltin(e->u.gencall.name)) {
            /* A primitive generic call (`weakAddr<T>(p)`, `weakTag<T>(p)`, `elemPut<T>(...)`) carries
             * no declaration either, so it takes the same treatment as the named builtins above:
             * the arguments are read for the call and nothing is kept. Falling through to the
             * unknown branch made the summary of `weak::of` incomplete, and an incomplete summary
             * makes the caller pin every reference argument -- the object the handle named stayed
             * alive forever, which the stale weak handle probe saw as an upgrade that never fails. */

        } else {
            /* A call on a **type parameter** is deferred, not unknown: `k.hash()` inside
             * `hashMap<K,V>` cannot be resolved while the template is checked, but the instance round
             * below resolves the same call site with the type argument in place and records the real
             * edge. Poisoning the template summary here is permanent, and it is load-bearing in the
             * wrong direction: `hashMap::remove` reaches `find`, so every caller of `remove` (or
             * `contains`, or anything built on them) is told "effects could not be fully analyzed"
             * and cannot pass a view argument -- even though the instantiated call is perfectly
             * decidable. The template's own conservatism lives in the `mentionsParam` rules
             * (a `T` may carry a reference), which is where `generic borrowed store case`
             * gets its rejection from; it does not depend on this bit. */
            if (!callSubjectMentionsParam(e)) {
                anSetEffUnknown(f, true);   /* nothing to go on -> incomplete, conservatively */
            }
        }
    }
    if (exprCarriesCallee(e) && planCallee(e)) {
        bool seen = false;
        for (size_t k = 0; k < f->callees.len; k++)
            if (*(FuncDef **)vecAt(&f->callees, k) == planCallee(e)) { seen = true; break; }
        if (!seen) *(FuncDef **)vecPush(&f->callees) = planCallee(e);
    }
    switch (e->kind) {
    case EX_BIN:   collectEffectsExpr(c, f, e->u.bin.left);
                   collectEffectsExpr(c, f, e->u.bin.right); return;
    case EX_UN:    collectEffectsExpr(c, f, e->u.un.operand); return;
    case EX_REF:   collectEffectsExpr(c, f, e->u.ref.operand); return;
    case EX_EXT: collectEffectsExpr(c, f, e->u.ext_.call); return;   /* `ext f(x)`: spawned call (cloned from EX_REF) */
    case EX_DEREF: collectEffectsExpr(c, f, e->u.deref.operand); return;
    case EX_SPLICE: collectEffectsExpr(c, f, e->u.splice.value); return;
    case EX_SIGN:  collectEffectsExpr(c, f, e->u.sign.operand); return;
    case EX_CONV:  collectEffectsExpr(c, f, e->u.conv.operand); return;
    case EX_TRY:   collectEffectsExpr(c, f, e->u.try_.operand); return;
    case EX_SLICE: collectEffectsExpr(c, f, e->u.slice.obj);
                   collectEffectsExpr(c, f, e->u.slice.lo);
                   collectEffectsExpr(c, f, e->u.slice.hi); return;
    case EX_FIELD: collectEffectsExpr(c, f, e->u.field.obj); return;
    case EX_INDEX: collectEffectsExpr(c, f, e->u.index.obj);
                   collectEffectsExpr(c, f, e->u.index.index); return;
    case EX_COALESCE:
        collectEffectsExpr(c, f, e->u.coalesce.main);
        collectEffectsExpr(c, f, e->u.coalesce.fallback); return;
    case EX_BLOCK: {
        Vec local;
        vecInit(&local, c->arena, sizeof(const char *));
        collectFreshLocals(c->arena, &local, e->u.block_.body);
        collectEffectsStmt(c, f, e->u.block_.body, &local);
        collectEffectsExpr(c, f, e->u.block_.tail);
        return;
    }
    case EX_IF:
        collectEffectsExpr(c, f, e->u.if_.cond);
        collectEffectsExpr(c, f, e->u.if_.thenValue);
        collectEffectsExpr(c, f, e->u.if_.elseValue);
        return;
    case EX_MATCH:
        collectEffectsExpr(c, f, e->u.match_.scrutinee);
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av) collectEffectsExpr(c, f, av);
        }
        return;
    case EX_NEW:   collectEffectsExpr(c, f, e->u.new_.count); return;
    case EX_CALL:
        for (size_t k = 0; k < e->u.call.args.len; k++)
            collectEffectsExpr(c, f, *(Expr **)vecAt(&e->u.call.args, k));
        return;
    case EX_METHOD:
        collectEffectsExpr(c, f, e->u.method.recv);
        for (size_t k = 0; k < e->u.method.args.len; k++)
            collectEffectsExpr(c, f, *(Expr **)vecAt(&e->u.method.args, k));
        return;
    case EX_ASSOC:
        for (size_t k = 0; k < e->u.assoc.args.len; k++)
            collectEffectsExpr(c, f, *(Expr **)vecAt(&e->u.assoc.args, k));
        return;
    /* The aggregate shapes hold expressions too, and a call inside one belongs in the
     * summary exactly like a call anywhere else: `[f(), g()]`, `some(f())`,
     * `point { x: f() }`. Letting them fall to `default` drops the call and makes the
     * summary of the enclosing function incomplete - the one direction the doc above
     * says must not happen (`effUnknown` exists so incompleteness is conservative). */
    case EX_ARRAYLIT:
        for (size_t k = 0; k < e->u.arraylit.elems.len; k++)
            collectEffectsExpr(c, f, *(Expr **)vecAt(&e->u.arraylit.elems, k));
        return;
    case EX_ENUMVAL:
        for (size_t k = 0; k < e->u.enumval.args.len; k++)
            collectEffectsExpr(c, f, *(Expr **)vecAt(&e->u.enumval.args, k));
        return;
    case EX_STRUCTLIT:
        for (size_t k = 0; k < e->u.lit.inits.len; k++)
            collectEffectsExpr(c, f, (*(FieldInit **)vecAt(&e->u.lit.inits, k))->value);
        return;
    /* A lambda's value is its environment: the field values are the reads that happen here;
     * the body belongs to the generated `call` method and is analysed there. */
    case EX_LAMBDA:
        for (size_t k = 0; k < e->u.lambda.inits.len; k++)
            collectEffectsExpr(c, f, (*(FieldInit **)vecAt(&e->u.lambda.inits, k))->value);
        return;
    case EX_GENCALL:
        /* `elemPut<T>(view, i, v)` stores `v` into a slot of a container without going through
         * an assignment statement, so the store walker has to see it. Skipping it made
         * `vector<T>::push` read as "stores nothing": the call site then never required the
         * pushed value to outlive the container, and `xs.push(dyn Tag(b))` with `b` in the loop
         * body was accepted. Only a destination that is a `mut ref` parameter needs a bit; a
         * container local to this frame dies with it, so a store there cannot dangle on a
         * caller (`dyn payload inline stale case` is the negative shape). */
        if (e->u.gencall.name && strcmp(e->u.gencall.name, "elemPut") == 0 &&
            e->u.gencall.args.len == 3) {
            Expr *dst = *(Expr **)vecAt(&e->u.gencall.args, 0);
            Expr *val = *(Expr **)vecAt(&e->u.gencall.args, 2);
            int di = paramIndexByName(f, placeRootName(dst));
            if (di >= 0) {
                Param *dp = *(Param **)vecAt(&f->params, di);
                if (dp->type && dp->type->kind == TY_REF && dp->type->mut)
                    classifyStoredValue(c, f, val, di, false, NULL);
            }
        }
        for (size_t k = 0; k < e->u.gencall.args.len; k++)
            collectEffectsExpr(c, f, *(Expr **)vecAt(&e->u.gencall.args, k));
        return;
    case EX_DYN:
        collectEffectsExpr(c, f, e->u.dynv.payload);   /* a call in the payload is a call */
        return;
    default: return;
    }
}

/**
 * @brief Compute a function's effect summary: what it stores into the containers handed to it.
 *
 * Only the address flow `Addr(j)` and the content flow `Cont(j)` constrain arguments; `new`,
 * literals and scalars do not. An `extern!` declaration is summarized from its `effects` clause: with
 * no clause, every parameter capable of carrying a reference is considered retained.
 *
 * @param c  Checker.
 * @param f  Function to summarize.
 */
static void collectEffects(Checker *c, FuncDef *f) {
    /* A declaration without an extC body -- `extern!`, or a function whose body is C -- has only
     * its signature to summarize from: the signed clause, or the worst case. Skipping this would
     * leave the summary empty, which reads as "stores nothing" and would accept a dangling
     * pointer. */
    if (f->isExtern || f->cBody) {
        if (f->hasEffects) {
            anSetAddrMask(f, f->extAddrMask);
            anSetContMask(f, f->extContMask);
        } else {
            /* No clause means every parameter may be stored. That is nearly unusable, and it
            * is what a safe default should look like: sign the declaration to make it
            * usable. */
            uint64_t all = 0;
            for (size_t i = 0; i < f->params.len && i < EFF_MAX_PARAMS; i++) {
                Param *p = *(Param **)vecAt(&f->params, i);
                if (!p->type) continue;
                /* Only a parameter that can carry a reference can be kept by C. A scalar
                 * (`extc_pool_new(parent: i64)`) has nothing to hand over, and marking it
                 * made every user of a container inherit "stores from parameter 0" through
                 * the closure -- the parameter numbers do not travel with the bits, so the
                 * bit landed on some other function's `self`. */
                if (p->type->kind == TY_REF || ttIsViewType(p->type)
                    || typeContainsRef(c->tt, p->type))
                    all |= ((uint64_t)1 << i);
            }
            anSetAddrMask(f, all);
            anSetContMask(f, all);
        }
        anSetEffComplete(f, true);      /* the declaration is authoritative, as a body would be */
        anSetOtherMask(f, 0);
        return;
    }
    /* `FuncDef` comes from `arenaAllocZero`, so `callees` has no arena yet; without an
     * explicit `vecInit`, `vecPush` would allocate through a NULL arena and crash. */
    if (!f->callees.arena) vecInit(&f->callees, c->arena, sizeof(FuncDef *));
    if (dbgOn("EXTC_DUMP_EFFECTS")) fprintf(stderr, "[escapes-for] %s\n", FN(f));
    Vec fresh; vecInit(&fresh, c->arena, sizeof(const char *));
    collectFreshLocals(c->arena, &fresh, f->body);
    anSetFreshCount(f, (unsigned)fresh.len);
    collectEffectsStmt(c, f, f->body, &fresh);
    if (dbgOn("EXTC_DUMP_EFFECTS"))
        fprintf(stderr, "[effects] %-22s toParam[Addr=0x%llx Cont=0x%llx Other=0x%llx] toHome[Addr=0x%llx Cont=0x%llx] localAddr=%d fresh=%u callees=%zu\n",
                FN(f), (unsigned long long)anAddrMask(f), (unsigned long long)anContMask(f),
                (unsigned long long)anOtherMask(f),
                (unsigned long long)anHomeAddrMask(f), (unsigned long long)anHomeContMask(f),
                (int)anAddrFromLocal(f), (unsigned)anFreshCount(f), f->callees.len);
    /* The raw summary is now collected; the closure over the call graph is computed on demand by
     * `computeEffectsTransitive`, which treats `EFF_RAW` as "collect done, close pending". Marks
     * the closure leaves behind mean "a callee was still uncollected", so a later query closes
     * again, now from complete information. Masks are only ever merged upward, so nothing is lost. */
    anSetEffState(f, EFF_RAW);
    anSetEffComplete(f, false);
}

/**
 * @brief Tell whether a value's depth is decided by an allocation site.
 *
 * Only such shapes may have their depth recomputed: the template-time record is a snapshot, and the
 * level solver may afterwards move the site from the home arena back to a block level. Recomputing
 * may only lower `rc->depth` (relax a check), so bindings, call results and values coming from
 * parameters are all treated by their recorded value (leaning to rejection). `targetDepth` cannot
 * replace this: it calls `lookup` for a binding, and `runRefCheck` runs in another module's scope and
 * would find a different binding.
 *
 * @param c     Checker.
 * @param e     Expression to classify; may be NULL.
 * @param hops  Indirect levels already followed; the walk stops past 32.
 * @return      True when the value traces back to `new` or a builtin generic allocation.
 */
static bool depthComesFromAlloc2(Checker *c, Expr *e, int hops) {
    if (!e || hops > 32) return false;
    switch (e->kind) {
    /* `EX_GENCALL` is over-approximated: a generic instance may hand back memory it allocated
     * (`stl::make`, `vec::withCapacity`, ...) and its body is not visible here. The cost of the
     * guess being wrong is a **relaxed** (lower) depth bound, never a crash: the walk only ever
     * lowers `rc->depth`, and call results whose origin is a parameter keep their recorded value. */
    case EX_NEW: case EX_GENCALL: return true;
    /* A `dyn` value's depth comes from its payload, which is copied into the pool. */
    case EX_DYN: return depthComesFromAlloc2(c, e->u.dynv.payload, hops + 1);
    /* Follow the origin: `var v = { buf: new T[cap], ... }  return v` reports `v`, a
    * binding, at the moment the error is raised, and its depth is decided by the `new`
    * it came from. Measured: the diagnostic said `kind=4 dca=0 svd=0` while the depth
    * was 1, which was a false rejection. */
    case EX_IDENT: {
        /* `lookup` cannot be used here: by the closing pass the scope has been popped, so
        * it finds nothing (the first fix still reported `dca=0`). Use the binding that
        * resolution pinned onto the node instead. */
        Sym *sy = identBindOf(e);
        Expr *org = sy ? sy->origin : NULL;
        if (!org) return false;
        return depthComesFromAlloc2(c, org, hops + 1);
    }
    case EX_DEREF:
        return depthComesFromAlloc2(c, e->u.deref.operand, hops + 1);
    case EX_FIELD:
        return depthComesFromAlloc2(c, e->u.field.obj, hops + 1);
    case EX_SIGN:     return depthComesFromAlloc2(c, e->u.sign.operand, hops+1);
    case EX_SLICE:    return depthComesFromAlloc2(c, e->u.slice.obj, hops+1);
    case EX_COALESCE: return depthComesFromAlloc2(c, e->u.coalesce.main, hops+1)
                          || depthComesFromAlloc2(c, e->u.coalesce.fallback, hops+1);
    case EX_MATCH: {
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av && depthComesFromAlloc2(c, av, hops+1)) return true;
        }
        return false;
    }
    case EX_STRUCTLIT:
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            if (depthComesFromAlloc2(c, (*(FieldInit **)vecAt(&e->u.lit.inits, i))->value, hops+1)) return true;
        return false;
    case EX_ARRAYLIT:
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            if (depthComesFromAlloc2(c, *(Expr **)vecAt(&e->u.arraylit.elems, i), hops+1)) return true;
        return false;
    case EX_ENUMVAL:
        for (size_t i = 0; i < e->u.enumval.args.len; i++)
            if (depthComesFromAlloc2(c, *(Expr **)vecAt(&e->u.enumval.args, i), hops+1)) return true;
        return false;
    default: return false;   /* a binding, a field, a call, or a dereference decides nothing */
    }
}


/**
 * @brief Read the depth a value finally settled on.
 *
 * An allocation site reads `planArenaLevel` (do not fall back to `refDepth`, that number can be
 * stale and would then contradict the arena level); a binding, field or index reads `refDepth`; a
 * `dyn` payload and a container shape take the maximum depth of the values they hold.
 *
 * @param e  Expression; NULL returns 0.
 * @return   Depth of the value; 0 when there is no requirement.
 */
static int solvedDepth(Expr *e) {
    if (!e) return 0;
    switch (e->kind) {
    case EX_NEW: case EX_GENCALL:
        /* Do not fall back to `refDepth`: that number can be stale and would then
        * contradict the arena level. */
        return arenaDepthOf(planArenaLevel(e));
    case EX_IDENT: case EX_FIELD: case EX_INDEX:
        return anRefDepth(e) > 0 ? anRefDepth(e) : 0;
    /* The payload is copied into the pool: its depth is this value's depth (family E). */
    case EX_DYN:      return solvedDepth(e->u.dynv.payload);
    case EX_SIGN:     return solvedDepth(e->u.sign.operand);
    case EX_DEREF:    return solvedDepth(e->u.deref.operand);
    case EX_SLICE:    return solvedDepth(e->u.slice.obj);
    case EX_COALESCE: {
        int a = solvedDepth(e->u.coalesce.main);
        int b = solvedDepth(e->u.coalesce.fallback);
        return a > b ? a : b;
    }
    case EX_MATCH: {
        int d = 0;
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (!av) continue;
            int x = solvedDepth(av);
            if (x > d) d = x;
        }
        return d;
    }
    case EX_STRUCTLIT: {
        int d = 0;
        for (size_t i = 0; i < e->u.lit.inits.len; i++) {
            int x = solvedDepth((*(FieldInit **)vecAt(&e->u.lit.inits, i))->value);
            if (x > d) d = x;
        }
        return d;
    }
    case EX_ARRAYLIT: {
        int d = 0;
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++) {
            int x = solvedDepth(*(Expr **)vecAt(&e->u.arraylit.elems, i));
            if (x > d) d = x;
        }
        return d;
    }
    case EX_ENUMVAL: {
        int d = 0;
        for (size_t i = 0; i < e->u.enumval.args.len; i++) {
            int x = solvedDepth(*(Expr **)vecAt(&e->u.enumval.args, i));
            if (x > d) d = x;
        }
        return d;
    }
    case EX_CALL: {
        int d = 0;
        for (size_t i = 0; i < e->u.call.args.len; i++) {
            int x = solvedDepth(*(Expr **)vecAt(&e->u.call.args, i));
            if (x > d) d = x;
        }
        return d;
    }
    default:
        /* Only two shapes reach here: `EX_INT` and `EX_CONV`. Neither can **carry a reference**: a literal
 * has none; `EX_CONV`'s source type is deliberately narrowed (only `ref void` is a pointer source,
 * no general pointer conversion) ⇒ **answering 0 is semantics, not a fallback**.
 *
 * The NOTE stays as a **counting sentinel**: a new `ExprKind` reaching here would change the count,
 * and that change is the signal to investigate (related to the walker budget: the repository limits
 * the number of hand-written traversals, and listing every kind here would buy no correctness). */
        EXTC_DBG_NOTEF("solvedDepth: kind=%d answered 0 (INT/CONV only, both carry no reference)", (int)e->kind);
        return 0;
    }
}

/* ------------------------------------------------ opened and never closed (warn)
 *
 * A file descriptor is an operating-system resource, not memory: nothing closes it on
 * the program's behalf, and the process holds it until it ends. The compiler cannot see
 * the kernel's table, but there is one shape of leak it *can* prove -- a handle that
 * never leaves the function and is never closed -- and that shape is a **warning** here
 * (decision 79). Everything else stays quiet on purpose: a handle handed to another
 * function, returned, or stored may well be closed there, and guessing would reject
 * correct programs.
 *
 * Why a warning and not an error: keeping a handle open until the process ends is a
 * legal choice (a log file, a pipe the program writes to and lets the OS reap), and the
 * compiler has no way to tell that intention from a mistake -- what it has is proof that
 * *nobody* closes it. So the proof is reported, loudly and with a position, and the
 * decision stays with the program. `-w` turns it off like any other warning.
 *
 * What makes a type a resource is the library's own protocol: **a struct that declares a
 * `close` method**. No library name appears in the compiler, the same way `slice` is a
 * protocol (`data` + `len`) and not a name codegen recognizes. `std::io`'s `writer` has
 * only `flush` and its `reader` has no `close`, so neither is a resource -- opting in is
 * a one-word decision the library makes.
 */
typedef struct {
    const char *cname;     /* the generated-C name: unique inside one function */
    const char *name;      /* the name the user wrote, for the diagnostic */
    int         line;
    bool        closed;    /* some `close` call can reach it */
    bool        escaped;   /* handed on, returned or stored: not our business */
    bool        releases;  /* the type has an `@drop` hook: leaving the scope closes it */
    Vec         aliases;   /* const char*: `let g = f` shares one obligation */
    SourceSpan span;
    bool acquired, leftScope, inactive;
    int exitLine;
    SourceSpan exitSpan;
} FdOblig;

/**
 * @brief Tell whether a type declares a `close` method (resource protocol).
 *
 * @param t  Type.
 * @return   True when its struct declares `close`.
 */
static bool typeIsResource(Type *t) {
    Type *b = t ? ttBase(t) : NULL;
    if (!b || (b->kind != TY_STRUCT && b->kind != TY_GENERIC) || !b->sdef) return false;
    for (size_t i = 0; i < b->sdef->methods.len; i++) {
        FuncDef *m = *(FuncDef **)vecAt(&b->sdef->methods, i);
        if (m && m->name && strcmp(m->name, "close") == 0) return true;
    }
    return false;
}

/**
 * @brief Find an obligation in the resource-obligation table by generated name (aliases included).
 *
 * @param obs    Obligation table (`FdOblig *`).
 * @param cname  Generated C name; NULL returns NULL.
 * @return       The obligation found; NULL when there is none.
 */
static FdOblig *obligFind(Vec *obs, const char *cname) {
    if (!cname) return NULL;
    for (size_t i = 0; i < obs->len; i++) {
        FdOblig *o = *(FdOblig **)vecAt(obs, i);
        if (o->cname && strcmp(o->cname, cname) == 0) return o;
        for (size_t j = 0; j < o->aliases.len; j++)
            if (strcmp(*(const char **)vecAt(&o->aliases, j), cname) == 0) return o;
    }
    return NULL;
}

/**
 * @brief Mark every obligation "handed out".
 *
 * Used for shapes this walk does not recognize: a missed report is only one diagnostic fewer, while
 * a false report would reject a correct program, so an unknown direction stays silent.
 *
 * @param obs  Obligation table.
 */
static void obligEscapeAll(Vec *obs) {
    for (size_t i = 0; i < obs->len; i++) {
        FdOblig *o = *(FdOblig **)vecAt(obs, i);
        o->inactive = o->escaped = true;
    }
}

/**
 * @brief Track resource obligations in an expression: closed or handed out.
 *
 * `f.close()` fulfils the obligation; the receiver itself is not a hand-out (`f.put(x)` only writes
 * through the handle).
 *
 * @param c       Checker.
 * @param e       Expression; NULL is ignored.
 * @param obs     Obligation table.
 * @param escape  True when the value at this position leaves the function.
 */
static void obligStmt(Checker *c, Stmt *s, Vec *obs);

/** @brief Remember the first recoverable exit before any close or handoff.
 * A successful unwrap dominates this edge. Unknown call and alias effects
 * keep the existing conservative policy. Nothing is emitted at runtime. */
static void obligExitAt(FdOblig *o, int line, SourceSpan span) {
    if (!o->acquired || o->leftScope || o->inactive || o->releases || o->exitLine) return;
    o->exitLine = line;
    o->exitSpan = span;
}

/** @brief Record a function exit for every still-visible handle. */
static void obligExit(Vec *obs, int line, SourceSpan span) {
    for (size_t i = 0; i < obs->len; ++i)
        obligExitAt(*(FdOblig **)vecAt(obs, i), line, span);
}

/* Preserve the ordinary never-closed summary (closed/escaped), but
 * analyze each arm from the same definitely-open state. Sibling arms
 * cannot discharge each other's obligations. A continuing arm can still
 * witness an early exit unless every incoming edge released the handle. */
typedef struct {
    size_t tracked;
    struct ObligationState { bool entry, open, continues; } *state;
} ObligationFork;

/** @brief Only handles that are still open need a branch snapshot. */
static ObligationFork obligFork(Checker *c, Vec *obs) {
    size_t n = obs->len;
    while (n) {
        FdOblig *o = *(FdOblig **)vecAt(obs, n-1);
        if (o->acquired && !o->leftScope && !o->inactive && !o->releases && !o->exitLine) break;
        --n;
    }
    ObligationFork fork = {0};
    if (n) {
        fork.tracked = n;
        fork.state = arenaAllocZero(c->arena, n * sizeof *fork.state);
        for (size_t i = 0; i < n; ++i)
            fork.state[i].entry = (*(FdOblig **)vecAt(obs, i))->inactive;
    }
    return fork;
}

/** @brief A direct exit cannot contribute a closed state to the continuation. */
static bool obligStops(Stmt *s) {
    while (s && s->kind == ST_BLOCK && s->u.block.stmts.len)
        s = *(Stmt **)vecAt(&s->u.block.stmts, s->u.block.stmts.len - 1);
    return s && (s->kind == ST_RETURN || s->kind == ST_BREAK || s->kind == ST_CONTINUE || s->kind == ST_TRAP);
}

/** @brief Merge continuing arms, then restore the entry state for the next one. */
static void obligJoin(Vec *obs, ObligationFork fork, Stmt *arm, bool last) {
    bool stop = obligStops(arm);
    for (size_t i = 0; i < fork.tracked; ++i) {
        FdOblig *o = *(FdOblig **)vecAt(obs, i);
        if (!stop) {
            fork.state[i].continues = true;
            if (!o->inactive) fork.state[i].open = true;
        }
        o->inactive = fork.state[i].entry || (last && (!fork.state[i].continues || !fork.state[i].open));
    }
}

/* A checked wrapper can discharge the same obligation as a direct close.
 * Only summarize an unconditional close on the original receiver. Reject
 * prefixes that might return, suspend, or replace it. No call graph walk. */
static bool closePrefixStmt(void *ctx, Stmt *s);
/** @brief Skip a wrapper if propagation can precede its receiver close. */
static bool closePrefixExpr(void *ctx, Expr *e) {
    if (e->kind == EX_TRY || e->kind == EX_COALESCE) return false;
    AstVisit v = { closePrefixExpr, closePrefixStmt, ctx };
    return astWalkExprChildren(e, &v);
}

/** @brief Check nested statements before the receiver close for bypasses. */
static bool closePrefixStmt(void *ctx, Stmt *s) {
    if (s->kind == ST_RETURN || s->kind == ST_YIELD) return false;
    if (s->kind == ST_ASSIGN) {
        Expr *dst = s->u.assign.target;
        /* A whole-object store through a reference can replace *self,
         * including through a local alias. Field updates are fine. */
        if (dst && dst->kind == EX_DEREF) return false;
        if (dst && dst->kind == EX_IDENT && planCName(dst) &&
            !strcmp(planCName(dst), (const char *)ctx)) return false;
    }
    AstVisit v = { closePrefixExpr, closePrefixStmt, ctx };
    return astWalkStmtChildren(s, &v);
}

/** @brief Recognize direct close wrappers on the checked receiver binding. */
static bool closesReceiver(FuncDef *f) {
    if (!f || !f->body || !f->params.len || !funcIsMethod(f) ||
        f->body->kind != ST_BLOCK) return false;
    Param *self = *(Param **)vecAt(&f->params, 0);
    if (!self->cname || !self->type || self->type->kind != TY_REF) return false;
    Vec *stmts = &f->body->u.block.stmts;
    for (size_t i = 0; i < stmts->len; ++i) {
        Stmt *s = *(Stmt **)vecAt(stmts, i);
        Expr *call = s->kind == ST_EXPR ? s->u.expr.expr :
                     s->kind == ST_RETURN ? s->u.ret.value : NULL;
        if (!call || call->kind != EX_METHOD || call->u.method.args.len ||
            strcmp(call->u.method.name, "close")) continue;
        Expr *recv = call->u.method.recv;
        if (!recv || recv->kind != EX_IDENT || !planCName(recv) ||
            strcmp(planCName(recv), self->cname)) continue;
        for (size_t j = 0; j < i; ++j)
            if (!closePrefixStmt((void *)self->cname, *(Stmt **)vecAt(stmts, j))) return false;
        return true;
    }
    return false;
}

static void obligExpr(Checker *c, Expr *e, Vec *obs, bool escape);

/** @brief Analyze the alternatives from the same entry, including an empty arm. */
static void obligBranches(Checker *c, Vec *obs, Stmt *yes, Stmt *no) {
    ObligationFork fork = obligFork(c, obs);
    obligStmt(c, yes, obs);
    obligJoin(obs, fork, yes, false);
    obligStmt(c, no, obs);
    obligJoin(obs, fork, no, true);
}

/** @brief Adjacent ifs on b and !b cover both paths. Skipping the first
 * arm leaves the binding unchanged. If the first arm runs, require it
 * to discharge the obligation on its own, even if it changes b. */
static bool obligComplement(Stmt *first, Stmt *second) {
    if (!second || second->kind != ST_IF || second->u.ifs.elseBody) return false;
    Expr *a = first->u.ifs.cond, *b = second->u.ifs.cond;
    if (!a || !b) return false;
    if (a->kind == EX_UN) { Expr *t = a; a = b; b = t; }
    if (a->kind != EX_IDENT || !a->type || !ttIs(a->type, "bool") ||
        b->kind != EX_UN || b->prefix != PREFIX_NONE || strcmp(b->u.un.op, "!")) return false;
    b = b->u.un.operand;
    return b && b->kind == EX_IDENT && planCName(a) && planCName(b) &&
           !strcmp(planCName(a), planCName(b));
}

/** @brief A short-circuited operand can witness an exit, but its close
 * cannot discharge a handle on the path that skips the operand. */
static void obligOptionalExpr(Checker *c, Expr *e, Vec *obs, bool escape) {
    ObligationFork fork = obligFork(c, obs);
    obligExpr(c, e, obs, escape);
    obligJoin(obs, fork, NULL, false);
    obligJoin(obs, fork, NULL, true);
}

/** @brief A block's tail can hand out a handle before its local scope ends. */
static void obligBlock(Checker *c, Stmt *s, Expr *tail, Vec *obs, bool escape) {
    if (!s || s->kind != ST_BLOCK) {
        obligStmt(c, s, obs);
        obligExpr(c, tail, obs, escape);
        return;
    }
    size_t start = obs->len;
    Vec *stmts = &s->u.block.stmts;
    for (size_t i = 0; i < stmts->len; i++) {
        Stmt *stmt = *(Stmt **)vecAt(stmts, i);
        if (obs->len && stmt && stmt->kind == ST_IF && !stmt->u.ifs.elseBody && i + 1 < stmts->len) {
            Stmt *next = *(Stmt **)vecAt(stmts, i + 1);
            if (obligComplement(stmt, next)) {
                obligBranches(c, obs, stmt->u.ifs.thenBody, next->u.ifs.thenBody);
                ++i;
                continue;
            }
        }
        obligStmt(c, stmt, obs);
    }
    obligExpr(c, tail, obs, escape);
    for (size_t i = start; i < obs->len; ++i) {
        FdOblig *o = *(FdOblig **)vecAt(obs, i);
        obligExitAt(o, s->line, s->span);
        o->leftScope = true;
    }
}

/** @brief Propagate obligations through expressions returning a value. */
static void obligExpr(Checker *c, Expr *e, Vec *obs, bool escape) {
    if (!e) return;
    switch (e->kind) {
    case EX_IDENT: {
        FdOblig *o = obligFind(obs, planCName(e));
        if (o && escape) o->inactive = o->escaped = true;
        return;
    }
    case EX_METHOD: {
        /* `f.close()` is the discharge. The receiver is not an escape: `f.put(x)` writes
         * through the handle and leaves the file exactly as open as it was. */
        Expr *recv = e->u.method.recv;
        obligExpr(c, recv, obs, false);
        for (size_t i = 0; i < e->u.method.args.len; i++)
            obligExpr(c, *(Expr **)vecAt(&e->u.method.args, i), obs, true);
        if (recv && recv->kind == EX_IDENT && e->u.method.name) {
            FdOblig *o = obligFind(obs, planCName(recv));
            if (o && (!strcmp(e->u.method.name, "close") || closesReceiver(planCallee(e))))
                o->inactive = o->closed = true;
        }
        return;
    }
    case EX_FIELD:
        /* `f.fd`: reading a field of the handle does not hand the handle on. */
        obligExpr(c, e->u.field.obj, obs, false);
        return;
    case EX_CALL:
        for (size_t i = 0; i < e->u.call.args.len; i++)
            obligExpr(c, *(Expr **)vecAt(&e->u.call.args, i), obs, true);
        if (e->u.call.callee) obligExpr(c, e->u.call.callee, obs, false);
        return;
    case EX_ASSOC:
        for (size_t i = 0; i < e->u.assoc.args.len; i++)
            obligExpr(c, *(Expr **)vecAt(&e->u.assoc.args, i), obs, true);
        return;
    case EX_GENCALL:
        for (size_t i = 0; i < e->u.gencall.args.len; i++)
            obligExpr(c, *(Expr **)vecAt(&e->u.gencall.args, i), obs, true);
        return;
    case EX_DYN:
        obligExpr(c, e->u.dynv.payload, obs, true);
        return;
    case EX_ENUMVAL:
        for (size_t i = 0; i < e->u.enumval.args.len; i++)
            obligExpr(c, *(Expr **)vecAt(&e->u.enumval.args, i), obs, true);
        return;
    case EX_STRUCTLIT:
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            obligExpr(c, (*(FieldInit **)vecAt(&e->u.lit.inits, i))->value, obs, true);
        return;
    /* A lambda's value is its environment: the field values are the reads that happen here;
     * the body belongs to the generated `call` method and is analysed there. */
    case EX_LAMBDA:
        for (size_t i = 0; i < e->u.lambda.inits.len; i++)
            obligExpr(c, (*(FieldInit **)vecAt(&e->u.lambda.inits, i))->value, obs, true);
        return;
    case EX_ARRAYLIT:
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            obligExpr(c, *(Expr **)vecAt(&e->u.arraylit.elems, i), obs, true);
        return;
    case EX_INDEX:
        obligExpr(c, e->u.index.obj, obs, true);
        obligExpr(c, e->u.index.index, obs, true);
        return;
    case EX_SLICE:
        obligExpr(c, e->u.slice.obj, obs, true);
        obligExpr(c, e->u.slice.lo, obs, true);
        obligExpr(c, e->u.slice.hi, obs, true);
        return;
    case EX_BIN: {
        Expr *left = e->u.bin.left;
        obligExpr(c, left, obs, escape);
        bool andOp = !strcmp(e->u.bin.op, "&&");
        if (andOp || !strcmp(e->u.bin.op, "||")) {
            if (!left || left->kind != EX_BOOL) {
                obligOptionalExpr(c, e->u.bin.right, obs, escape);
                return;
            }
            if (left->u.bval != andOp) return;
        }
        obligExpr(c, e->u.bin.right, obs, escape);
        return;
    }
    /* The value passes straight through these, keeping whatever the position means. */
    case EX_UN:       obligExpr(c, e->u.un.operand, obs, escape); return;
    case EX_REF:      obligExpr(c, e->u.ref.operand, obs, escape); return;
    case EX_EXT: obligExpr(c, e->u.ext_.call, obs, escape); return;   /* `ext f(x)`: spawned call (cloned from EX_REF) */
    case EX_DEREF:    obligExpr(c, e->u.deref.operand, obs, escape); return;
    case EX_SPLICE: obligExpr(c, e->u.splice.value, obs, escape); return;
    case EX_SIGN:     obligExpr(c, e->u.sign.operand, obs, escape); return;
    case EX_TRY:
        obligExpr(c, e->u.try_.operand, obs, escape);
        /* The entry point reports a failed step and terminates. Only a
         * propagation edge can return a live handle to the caller's process. */
        if (!c->curFunc || c->curFunc->owner || strcmp(c->curFunc->name, "main"))
            obligExit(obs, e->line, e->focus.end ? e->focus : e->span);
        return;
    case EX_CONV:     obligExpr(c, e->u.conv.operand, obs, escape); return;
    case EX_COALESCE: obligExpr(c, e->u.coalesce.main, obs, escape);
                      obligOptionalExpr(c, e->u.coalesce.fallback, obs, escape); return;
    case EX_BLOCK:
        obligBlock(c, e->u.block_.body, e->u.block_.tail, obs, escape);
        return;
    case EX_IF: {
        Expr *cond = e->u.if_.cond;
        obligExpr(c, cond, obs, false);
        if (cond && cond->kind == EX_BOOL) {
            obligExpr(c, cond->u.bval ? e->u.if_.thenValue : e->u.if_.elseValue, obs, escape);
            return;
        }
        ObligationFork fork = obligFork(c, obs);
        obligExpr(c, e->u.if_.thenValue, obs, escape);
        obligJoin(obs, fork, NULL, false);
        obligExpr(c, e->u.if_.elseValue, obs, escape);
        obligJoin(obs, fork, NULL, true);
        return;
    }
    case EX_MATCH: {
        obligExpr(c, e->u.match_.scrutinee, obs, escape);
        ObligationFork fork = obligFork(c, obs);
        for (size_t i = 0; i < e->u.match_.arms.len; i++) {
            Expr *av = matchArmValue(*(MatchArm **)vecAt(&e->u.match_.arms, i));
            if (av) obligExpr(c, av, obs, escape);
            obligJoin(obs, fork, NULL, i + 1 == e->u.match_.arms.len);
        }
        return;
    }
    case EX_NEW:      obligExpr(c, e->u.new_.count, obs, true); return;
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STR: case EX_NULL: return;
    default:          obligEscapeAll(obs); return;   /* an unknown shape: stay quiet */
    }
}

/**
 * @brief Track resource obligations in a statement by walking its expressions.
 *
 * @param c    Checker.
 * @param s    Statement; NULL is ignored.
 * @param obs  Obligation table.
 */
static void obligStmt(Checker *c, Stmt *s, Vec *obs) {
    if (!s) return;
    switch (s->kind) {
    case ST_DROP:
        obligExpr(c, s->u.drop_.target, obs, false);
        return;
    case ST_TRAP:
        obligExpr(c, s->u.trap_.explanation, obs, false);
        return;
    case ST_YIELD:
        obligExpr(c, s->u.yield_.value, obs, true);
        return;
    case ST_VAR: {
        /* A local of a resource type is where the obligation is born. An initializer that
         * is another handle makes this one an alias: one `close` serves both, because
         * both name the same descriptor. */
        /* The initializer may propagate failure before the handle exists. */
        Expr *init = s->u.var.init;
        obligExpr(c, init, obs, false);
        if (typeIsResource(s->type)) {
            const char *cn = planCName(s) ? planCName(s) : s->u.var.name;
            /* A `@drop` hook is a release point the compiler emits by itself, so the value is
             * closed where its life ends and there is nothing to warn about. */
            Type *bt = ttBase(s->type);
            StructDef *bsd = bt ? structOf(bt) : NULL;
            bool releases = bsd && bsd->releaseMethod != NULL;
            Expr *source = init && init->kind == EX_UN && init->prefix == PREFIX_MOVE ?
                           init->u.un.operand : init;
            if (source && source->kind == EX_REF) source = source->u.ref.operand;
            FdOblig *same = source && source->kind == EX_IDENT ? obligFind(obs, planCName(source)) : NULL;
            if (!same && s->type->kind == TY_REF) return;
            if (same) {
                *(const char **)vecPush(&same->aliases) = cn;
            } else {
                FdOblig *o = (FdOblig *)arenaAllocZero(c->arena, sizeof *o);
                o->cname = cn;
                o->name  = s->u.var.name;
                o->line  = s->line;
                o->span = init ? init->span : s->span;
                o->releases = releases;
                Expr *producer = !init ? NULL : init->kind == EX_TRY ? init->u.try_.operand :
                                 init->kind == EX_SIGN ? init->u.sign.operand : NULL;
                o->acquired = exprIsCallKind(producer) || (producer && producer->kind == EX_GENCALL);
                vecInit(&o->aliases, c->arena, sizeof(const char *));
                *(FdOblig **)vecPush(obs) = o;
            }
        }
        return;
    }
    case ST_ASSIGN: {
        /* Overwriting a handle loses the old descriptor, which is a leak as well -- but
         * the old value may have been closed by whoever handed the new one over, so the
         * safe direction here is silence. The value being stored is out of our hands. */
        if (s->u.assign.target && s->u.assign.target->kind == EX_IDENT) {
            FdOblig *o = obligFind(obs, planCName(s->u.assign.target));
            if (o) o->inactive = o->escaped = true;
        }
        obligExpr(c, s->u.assign.value, obs, true);
        return;
    }
    case ST_DOMAIN: obligExpr(c, s->u.domain_.callee, obs, false);
                    obligStmt(c, s->u.domain_.body, obs); return;
    case ST_NURSERY: obligStmt(c, s->u.nursery_.body, obs); return;
    case ST_IF: {
        Expr *cond = s->u.ifs.cond;
        obligExpr(c, cond, obs, false);
        if (cond && cond->kind == EX_BOOL) {
            obligStmt(c, cond->u.bval ? s->u.ifs.thenBody : s->u.ifs.elseBody, obs);
            return;
        }
        obligBranches(c, obs, s->u.ifs.thenBody, s->u.ifs.elseBody);
        return;
    }
    case ST_WHILE: {
        Expr *cond = s->u.whiles.cond;
        obligExpr(c, cond, obs, false);
        if (cond && cond->kind == EX_BOOL) {
            if (cond->u.bval) obligStmt(c, s->u.whiles.body, obs);
            return;
        }
        /* Before the first iteration the condition may already be false. */
        obligBranches(c, obs, s->u.whiles.body, NULL);
        return;
    }
    case ST_RETURN:
        obligExpr(c, s->u.ret.value, obs, true);
        obligExit(obs, s->line, s->span);
        return;
    case ST_EXPR:  obligExpr(c, s->u.expr.expr, obs, false); return;
    case ST_BLOCK: obligBlock(c, s, NULL, obs, false); return;
    case ST_MATCH: {
        obligExpr(c, s->u.match.scrutinee, obs, true);
        ObligationFork fork = obligFork(c, obs);
        for (size_t i = 0; i < s->u.match.arms.len; i++) {
            Stmt *arm = (*(MatchArm **)vecAt(&s->u.match.arms, i))->body;
            obligStmt(c, arm, obs);
            obligJoin(obs, fork, arm, i + 1 == s->u.match.arms.len);
        }
        return;
    }
    case ST_BREAK: case ST_CONTINUE:
    default: return;
    }
}

/**
 * @brief Warn about every descriptor opened in a function that is never closed.
 *
 * For a handle acquired by a checked call we also have a local witness
 * when an earlier exit can bypass a later close. This does not attempt
 * to prove closure on arbitrary paths or through unknown aliases.
 *
 * @param c  Checker.
 * @param f  Function to check.
 */
static void checkOpenHandles(Checker *c, FuncDef *f) {
    if (c->ctx->noWarn || !f || !f->body || f->isExtern) return;
    Vec obs; vecInit(&obs, c->arena, sizeof(FdOblig *));
    obligBlock(c, f->body, NULL, &obs, false);
    for (size_t i = 0; i < obs.len; i++) {
        FdOblig *o = *(FdOblig **)vecAt(&obs, i);
        if ((o->closed || o->escaped) && o->exitLine) {
            DiagLabel *opened = arenaAlloc(c->arena, sizeof *opened);
            *opened = (DiagLabel){.source=c->ctx,
                .location={.line=o->line, .span=o->span, .msg="handle acquired here"}};
            ctxReport(c->ctx, (Diag){.line=o->exitLine, .span=o->exitSpan, .related=opened,
                .warning=true, .category="semantic", .code="W0201",
                .msg=arenaPrintf(c->arena, "this exit can bypass the close of `%s`", o->name),
                .note="Save the operation result, attempt close(), then propagate the operation error. "
                      "For files, use std::fs::files and files::withFile."});
        }
        if (o->closed || o->escaped || o->releases) continue;
        ckWarnAt(c, o->line, o->span,
               "This is a resource the operating system hands out, not memory: nothing gives it"
               " back for you, and the process holds it until it ends -- a descriptor, a"
               " terminal left in raw mode. Close it where its life ends (`close()` on the"
               " value), or hand it to a function that takes over. (`-w` turns this warning"
               " off; keeping it until the process ends is a legal choice, it just has to be a"
               " visible one.)",
               "`%s` is opened here and nothing in this function closes it", o->name);
    }
}

/** @brief Add one owned signature slot to a generated coroutine method. */
static void addCoroParam(Checker *c, FuncDef *method, const char *name, Type *type) {
    Param *p = arenaAllocZero(c->arena, sizeof *p);
    p->name = p->cname = name;
    p->line = method->line;
    p->type = type;
    *(Param **)vecPush(&method->params) = p;
}

/** @brief Both handle discovery paths and the concrete frame share one signature
 * builder. Only value() borrows immutably. send accepts the input type even
 * when it differs from the output. Protocol numbers are consumed by MIR. */
static void addCoroMethods(Checker *c, Type *receiver, Type *input, Type *output,
                           bool handle, int line, const char *module) {
    static const struct { const char *name; int frame, handle; } methods[] = {
        {"next", 1, 3}, {"value", 2, 4}, {"send", 5, 6}
    };
    for (size_t i = 0; i < sizeof methods / sizeof *methods; ++i) {
        FuncDef *m = arenaAllocZero(c->arena, sizeof *m);
        m->name = methods[i].name;
        m->owner = receiver->sdef;
        m->modName = module;
        m->line = line;
        planSetCoroProto(m, handle ? methods[i].handle : methods[i].frame);
        m->ret = i == 1 ? output : ttFromName(c->tt, "bool");
        vecInit(&m->params, c->arena, sizeof(Param *));
        Type *self = ttRef(c->tt, receiver);
        self->mut = i != 1;
        addCoroParam(c, m, "self", self);
        if (i == 2) addCoroParam(c, m, "v", input);
        *(FuncDef **)vecPush(&m->owner->methods) = m;
    }
}

/** @brief Append a field in the order consumed by coroutine lowering. */
static void addFrameField(Checker *c, StructDef *frame, const char *name, Type *type, int line) {
    FieldDef *field = arenaAllocZero(c->arena, sizeof *field);
    field->name = name;
    field->type = type;
    field->line = line;
    *(FieldDef **)vecPush(&frame->fields) = field;
}

/**
 * @brief Set up coroutine support for a function: the handle protocol (once per program) plus the
 *        frame type its calls produce and that type's protocol methods.
 *
 * Must also run for **late-created instances**: calls inside a generic body are deferred, and an
 * instance is set up only after the body has been checked. Running it for that instance is what
 * defines `<name>$frame` and makes `value()` land on the substituted `T`.
 *
 * @param c  Checker.
 * @param f  Function definition.
 */
static void coroSetup(Checker *c, FuncDef *f) {
    /* Record and check the concrete signature before replacing the
     * surface return type with the producer's private frame type. */
    planSetCoroRetProto(f, f->ret);
    /* What a coroutine yields is a **value**. Its frame is released when the task ends, so a
     * reference handed out from it can outlive the storage it points into -- the consumer has no
     * way to know the referent is gone. A pointer type is also not a spelling the per-type
     * helper names can be built from. Refusing the type here, at the declaration, reports the
     * mistake against the protocol instead of inside the generated C. */
    if (planYieldType(f) && typeContainsRef(c->tt, planYieldType(f)))
        ckErrorAt(c, f->line, f->nameSpan,
                "A coroutine hands out values. Its frame dies with the task, so a reference"
                " yielded from it can point at storage the consumer cannot tell is gone. Yield the"
                " value itself, or an index the consumer resolves against something that outlives"
                " the task.",
                "`%s` yields `%s`, which carries a reference",
                f->name, typeStr(c, planYieldType(f)));
    {
        Type *request = *(Type **)vecAt(&f->ret->targs, 0);
        if (typeContainsRef(c->tt, request))
            ckErrorAt(c, f->line, f->nameSpan, "the sender might be gone by the next suspension",
                    "`%s` receives `%s`, which carries a reference", f->name, typeStr(c, request));
        if (typeHoldsNoCopy(c->tt, request) || typeHasDrop(c, request, 0) ||
            typeHoldsNoCopy(c->tt, planYieldType(f)) || typeHasDrop(c, planYieldType(f), 0))
            ckErrorAt(c, f->line, f->nameSpan, "keep the resource inside the coroutine and send a copyable value",
                    "`%s` requires copyable requests and replies", f->name);
    }


        /* ---- The **handle** protocol, once per program ----
         * `coroutine<T>` is a storage type too (one surface type; the representation is chosen by
         * escape). Driving a handle is an ordinary method call on the marker type, with `T`
         * substituted by the existing instantiation machinery -- so `value()` returns each instance's
         * own `T`. Same shape as the frame's methods below; the difference is only that `self` is the
         * handle, which is why the two get different `coroProto` values and codegen dispatches on
         * `kind`. */
        StructDef *hsd = structOf(f->ret);
        if (hsd && hsd->methods.len == 0) {
            /* The protocol methods name the marker's **own** type parameters: substitution matches on
             * the parameter *name* (`ttSubstitute` compares `param`), so a synthetic `T` would stop
             * matching the moment the declaration is spelled `coroutine<A, B>`. `A` is what `send`
             * takes in, `B` is what `value` hands back; a one-argument `coroutine<T>` leaves `B`
             * unbound, and substitution falls back to `A` (types.c). */
            const char *an = hsd->typeParams.len > 0
                ? *(const char **)vecAt(&hsd->typeParams, 0) : "A";
            const char *bn = hsd->typeParams.len > 1
                ? *(const char **)vecAt(&hsd->typeParams, 1) : an;
            Type *tpA = arenaAllocZero(c->arena, sizeof *tpA);
            tpA->kind = TY_PARAM; tpA->name = an; tpA->param = an;
            vecInit(&tpA->targs, c->arena, sizeof(Type *));
            Type *tpB = arenaAllocZero(c->arena, sizeof *tpB);
            tpB->kind = TY_PARAM; tpB->name = bn; tpB->param = bn;
            vecInit(&tpB->targs, c->arena, sizeof(Type *));
            Type *hinst = arenaAllocZero(c->arena, sizeof *hinst);
            hinst->kind = TY_GENERIC;      /* an *instance* with targs: that is what `coroutine<A,B>` is */
            hinst->name = hsd->name;
            hinst->sdef = hsd;
            vecInit(&hinst->targs, c->arena, sizeof(Type *));
            *(Type **)vecPush(&hinst->targs) = tpA;
            *(Type **)vecPush(&hinst->targs) = tpB;
            addCoroMethods(c, hinst, tpA, tpB, true, f->line, f->modName);
        }
        /* A call to a coroutine produces **that coroutine's own frame**, a concrete value type the
         * compiler synthesizes here -- before the body is checked, so call sites and the callee
         * agree. `coroutine<T>` stays what it always was: how a body declares "I am a coroutine and
         * I yield T". */
        StructDef *cfd = arenaAllocZero(c->arena, sizeof *cfd);
        /* A C name of its own: the frame is emitted through the type channel now, so it must not
         * collide with the function's own name. */
        const char *frameOwner = (planInstName(f) && planInstName(f)[0]) ? planInstName(f)
                                : (f->name ? f->name : "coro");
        cfd->name = arenaPrintf(c->arena, "%s$frame", frameOwner);
        planSetCoroOf(cfd, f);
        vecInit(&cfd->typeParams, c->arena, sizeof(const char *));
        vecInit(&cfd->fields, c->arena, sizeof(FieldDef *));
        vecInit(&cfd->methods, c->arena, sizeof(FuncDef *));
        Type *cft = arenaAllocZero(c->arena, sizeof *cft);
        cft->kind = TY_STRUCT;
        cft->name = cfd->name;
        cft->sdef = cfd;
        vecInit(&cft->targs, c->arena, sizeof(Type *));
        /* The protocol, as **real methods** on that type: `next(self: mut ref F) -> bool` and
         * `value(self: ref F) -> T`. Driving a coroutine is then ordinary method resolution -- no
         * special case in the checker -- and `fn drive<C>(c: mut ref C)` works at instantiation
         * through the existing deferred-method machinery. Codegen emits the two inline. */
        Type *input = f->ret->targs.len ? *(Type **)vecAt(&f->ret->targs, 0) : planYieldType(f);
        addCoroMethods(c, cft, input, planYieldType(f), false, f->line, f->modName);
        planSetCoroFrameType(f, cft);
        f->ret = cft;

}

/** @brief Show the precise foreign slot that needs a named representation. */
static bool tupleAbiError(TypeTable *tt, Ctx *ctx, Type *t, int line, SourceSpan span,
                          const char *name) {
    const char *path = ttTupleCPath(tt, ctx, t);
    if (!path) return false;
    ctxErrorAt(ctx, line, span, "Use a named `@frozen` record with explicit fields at the C boundary.",
               "tuple at `%s%s` has no stable C layout", name, path);
    return true;
}

/**
 * @brief Check a function: signature, home-arena need, and body.
 *
 * A function that both allocates and hands back something useful (a reference, a view, a write
 * through an out parameter) needs a home arena; one returning only `i32` does not. The escape set
 * must be computed before the body is walked, because the walk uses it to pick the arena of each
 * call. `extern!` is shape-checked only: C functions take scalars and single pointers, `slice<T>`
 * becomes two C arguments, and structs have no frozen layout.
 *
 * @param c  Checker.
 * @param f  Function to check.
 * @param unexpanded  Original body before compile-time branch selection, when available.
 */
static void checkFunc(Checker *c, FuncDef *f, Stmt *unexpanded) {
    /* A `@builtin` declaration has a signature but no body (same shape as `extern!`), and this path
 * walks `f->body` shortly below ⇒ a bodyless declaration would segfault on entry. Builtins are
 * implemented by the compiler **at the call site**, so there is nothing to check here; calls to them
 * are rejected by the "not yet implemented" guard in check_expr. Only builtins are skipped, and
 * `extern` behavior is left unchanged. */
    if (f->isBuiltin && !f->body) return;
    /* The decoder accepts only closed, fully typed scalar MIR. No source
     * statements exist. Signature resolution and MIR verification still run. */
    if (f->moduleProgram) return;
    /* A lambda's `call` method: its body was checked where the lambda was written, because that is
     * where the capture set comes from (check_expr.c, checkLambda). */
    if (c->tt->apply && f->body && !f->typeProcedure) ckCollectTypes(c, f);
    if (anLamChecked(f)) return;

    /* The coroutine protocols (`next`/`value`/`send`) have no body: they are checked inline at
     * their call sites. Checking one here walked a null body. */
    if (planCoroProto(f)) return;
    if (c->tt->hasRestrictedValues && (f->isExtern || f->cBody || f->isExport)) {
        ckConcreteUse(c, f->ret, f->modName, f->line, DERIVE_FOREIGN);
        for (size_t j = 0; j < f->params.len; ++j) {
            Param *p = *(Param **)vecAt(&f->params, j);
            ckConcreteUse(c, p->type, f->modName, p->line, DERIVE_FOREIGN);
        }
    }
    /* Same for the task/channel protocols synthesized by `ckThreadsSetup`: `t.join()`,
     * `c.send(v)`, ... are ordinary method calls as far as resolution is concerned, and what
     * there is to check about them is the substituted signature at the call site. */
    if (planProvider(f)) return;
    /* More parameters than the effect summary has bits would silently lose the high ones. That is
     * exactly the failure mode seen before: the same store shape with 4 parameters was rejected while its
     * 40-parameter twin was accepted, because parameter 40's `addrMask` bit fell off the end of a
     * 32-bit mask. The mask is 64 bits now, and this is the contract on top of it: refusing loudly
     * beats ignoring a parameter. A function that needs more has to be split (an array-backed
     * summary is the deliberate later step if a real program ever asks for it). */
    if (f->params.len > EFF_MAX_PARAMS) {
        ckErrorAt(c, f->line, f->nameSpan,
                "The effect summary indexes parameters by position in a 64-bit mask, so the"
                " compiler refuses more than 64 of them instead of silently ignoring the rest."
                " Split the function.",
                "`%s` has %zu parameters; the compiler's limit is %d",
                f->name ? f->name : "this function", f->params.len, (int)EFF_MAX_PARAMS);
        return;
    }
    for (size_t j = 0; j < f->params.len; j++) {
        Param *p = *(Param **)vecAt(&f->params, j);
        if (p->receives && (!f->body || f->isExtern || f->cBody || f->isExport ||
                            f->resourceProtocol || f->isBuiltin || f->isComptime)) {
            ckErrorAt(c, p->line, p->nameSpan, NULL, "a take parameter requires an ordinary Native body");
            return;
        }
    }
    if (f->extEnds && (!(f->isExtern || f->cBody) || !f->params.len ||
        (*(Param **)f->params.data)->type->kind != TY_REF || (f->extAddrMask & 1u) ||
        (f->extContMask & 1u))) {
        ckErrorAt(c, f->line, f->nameSpan, NULL, "Ends=1 requires a non-retained first C reference parameter");
        return;
    }
    if (f->extOwned && (!(f->isExtern || f->cBody) || !f->extRetFresh ||
        !f->ret || f->ret->kind != TY_REF)) {
        ckErrorAt(c, f->line, f->nameSpan, NULL, "Owned=1 requires a C reference result with Ret=0");
        return;
    }
    /* An extern declaration has no body, so only its signature is checked: the parameter
     * types were already resolved elsewhere, and no arena is involved, since the function
     * takes no arena parameter and needs no home arena (the arena the caller passes). Its
     * summary comes from the signed clause, or is the worst case (see `collectEffects`
     * below). */
    if (f->isExtern || f->cBody) {

        anSetNeedsHome(f, false);
        if (f->cBody) {
            /* A C body has no extC body for the passes below to read, so the declaration is all
             * there is. `checkCBodyDecl` asks a narrower question than `ttCrossesC`: a view is
             * allowed (it becomes two parameters) and an aggregate by value is not, because there
             * is no generated typedef where the body sits. */
            checkCBodyDecl(c, f);
        } else {
        /* This is a foreign edge. Validate any nested callback along
         * with its containing parameter before importing the declaration. */
        for (size_t i = 0; i < f->params.len; i++) {
            Param *p = *(Param **)vecAt(&f->params, i);
            if (!ttCrossesC(c->tt, c->ctx, p->type, false) &&
                !tupleAbiError(c->tt, c->ctx, p->type, p->line, p->nameSpan, p->name))
                ckErrorAt(c, p->line, p->nameSpan,
                        "A C argument is one machine word: a scalar, a pointer, or a function"
                        " pointer; a `slice<T>` becomes two C arguments (data + len), and a struct"
                        " crosses **by value** only when its layout is promised (`@frozen` on its"
                        " declaration). Otherwise wrap it in an extC function that passes `s.data` /"
                        " `s.len` explicitly.",
                        "`extern!` argument %zu has type `%s`, which cannot cross the C boundary",
                        i + 1, typeStr(c, p->type));
        }
        {
            /* `void` is a C return type like any other -- `exit`, `free`, `srand` and
             * `cfmakeraw` all have it, and refusing it left the privileged layer unable to
             * declare them. What has no C-level representation is a struct, a slice (two
             * arguments), or a view. */
            /* A missing return type is a different mistake from a type that cannot cross, so the
             * two have separate messages: a NULL return type is reported as missing rather than
             * printed as `void`. */
            if (!f->ret)
                ckErrorAt(c, f->line, f->nameSpan,
                        "A declaration has to say what it returns; `-> void` if it returns nothing.",
                        "`extern!` declaration `%s` has no return type", f->name);
            else if (!ttCrossesC(c->tt, c->ctx, f->ret, true) &&
                     !tupleAbiError(c->tt, c->ctx, f->ret, f->line, f->nameSpan, "return"))
                ckErrorAt(c, f->line, f->nameSpan,
                        "A C return value is one machine word -- a scalar, a pointer, or a function"
                        " pointer -- or a `@frozen` struct, whose layout the declaration promises.",
                        "`extern!` return type `%s` cannot cross the C boundary",
                        typeStr(c, f->ret));
        }
        }
        double tE = ctNow();
        collectEffects(c, f);
        ctPhase("cf-effects", tE);            /* summary = the signed clause, or the worst case */
        return;
    }
    /* `main(args)`: the entry point may take the command line, and the shape is fixed
     *: one parameter, `slice<slice<u8>>`. C hands the entry
     * point `argc` and `argv`, and codegen wraps those two into the view; any other
     * parameter has no C-level meaning, because C's `main` takes integers and pointers and
     * nothing else. Saying so here keeps the diagnostic in extC instead of letting the C
     * compiler complain about the wrapper.
     *
     * The return type is C's `int`, so it may be absent or `i32`; `-> i64` would be
     * truncated silently by the C compiler, which is exactly the kind of thing that must not
     * be silent. */
    bool isEntryFn = !f->owner &&
                     (f->isModuleEntry || strcmp(f->name, "main") == 0);
    if (isEntryFn) {
        /* An `@module` entry goes through the same gate as `main`: the dispatcher hands it the command line
 * verbatim, so the requirements on its return value and parameter shapes are identical. The message
 * names it the way the user wrote it, not `main`. */
        const char *what = f->isModuleEntry ? "an `@module` entry" : "`main`";
        Type *r = f->ret ? ttBase(f->ret) : NULL;
        bool retOk = !r || r->kind == TY_VOID || r->kind == TY_NEVER ||
                     (r->kind == TY_BUILTIN && r->name && strcmp(r->name, "i32") == 0);
        if (!retOk)
            ckErrorAt(c, f->line, f->nameSpan,
                    "C's entry point returns an `int`, so an entry point may return `i32`"
                    " (or nothing at all). Any other type would be converted by the C compiler"
                    " without a word.",
                    "%s cannot return `%s`", what, typeStr(c, f->ret));
        if (f->params.len > 1)
            ckErrorAt(c, f->line, f->nameSpan,
                    "The command line is one view of the arguments. Wrap several pieces of"
                    " information in a struct if the entry point needs more.",
                    "%s takes at most one parameter, `slice<slice<u8>>`; %zu were declared",
                    what, f->params.len);
        else if (f->params.len == 1) {
            Param *p = *(Param **)vecAt(&f->params, 0);
            /* The shape is judged by shape and not through `ttBase`: resolving a view
             * lands on the struct behind it, which does not say `slice`. */
            Type *eo = ttIsViewType(p->type) ? *(Type **)vecAt(&p->type->targs, 0) : NULL;
            Type *ei = eo && ttIsViewType(eo) ? ttBase(*(Type **)vecAt(&eo->targs, 0)) : NULL;
            bool ok = ei && ei->kind == TY_BUILTIN && ei->name && strcmp(ei->name, "u8") == 0;
            if (!ok)
                ckErrorAt(c, p->line, p->nameSpan,
                        "The arguments arrive as bytes, the way the operating system hands them"
                        " over, so the entry point takes `slice<slice<u8>>`: the outer view is"
                        " `args`, and `args[0]` is the program name, again as C defines it.",
                        "%s's parameter must be `slice<slice<u8>>`, found `%s`",
                        what, typeStr(c, p->type));
        }
    }
    /* Every diagnostic inside this body has to name the file the body came from. The
     * loader records that context on each declaration (`FuncDef.ctx`), and this pass runs
     * every unit's functions in one go, so the context is switched here: without it, a
     * mistake inside a module came back pointing at a line of the **entry** file -- the
     * line was the module's, the file was not. */
    Ctx *savedCtx = c->ctx;
    if (f->ctx) c->ctx = f->ctx;

    FuncDef *savedFunc = c->curFunc;
    /* A function that allocates and hands back something useful (a reference or a view,
    * or a store through an out-parameter) needs a home arena. One that returns `i32`
    * does not: its allocations stay in its own block. */
    if (!f->isExtern && stmtHasNew(f->body) &&
        ((f->ret && typeContainsRef(c->tt, f->ret)) || stmtStoresThroughDeref(c, f->body, f)))
        anSetNeedsHome(f, true);

    Vec     *savedParams = c->curParams;

    /* A coroutine: the declared return type is `coroutine<T>` (a prototype in the prelude). The
     * declaration is the marker -- `yield` is legal only here, and the frame the checker lays out
     * for this function is a value. */
    /* Both `coroutine<T>` (shorthand: request and reply share a type) and `coroutine<A, B>` count as
 * coroutines: one type parameter and two respectively. Which parameter each protocol method takes is
 * set in the synthesis below. */
    planSetIsCoro(f, f->ret && (isProtoType(f->ret, "coroutine", 1)
                           || isProtoType(f->ret, "coroutine", 2)));
    if (!planIsCoro(f)) planSetCoroRetProto(f, NULL);
    /* `coroutine<A, B>`: `B` (the last parameter) is the yielded type. The shorthand `coroutine<T>` has a
 * single parameter, and that one is it. */
    planSetYieldType(f, planIsCoro(f)
        ? *(Type **)vecAt(&f->ret->targs, f->ret->targs.len - 1) : NULL);
    if (planIsCoro(f)) coroSetup(c, f);
    /* A parameter typed `coroutine<T>` is legal: the unified handle, not a
     * marker, is what the type stands for, so no check rejects such a parameter here. */

    c->curFunc = f;
    c->integerFacts = NULL;
    bool savedCt = c->inComptime;
    c->inComptime = f->isComptime;
    if (f->isComptime) ckCtFuncDecl(c, f);
    /* Expanded syntax has its own plan slots. Only a truly shared body
     * belongs to the template. Nested checks restore the actual owner. */
    const FuncDef *savedOwner = resultsCurrentOwner();
    FuncDef *tmpl = planTemplate(f);
    resultsEnterOwner(tmpl && tmpl->body == f->body ? tmpl : f);
    c->curParams = funcTParams(f);
    pushScope(c);
    /* Each function gets its own set of C names, so an `a` in one function cannot affect
     * an `a` in another; they end up in different C function bodies anyway. Checking a
     * generic instance walks the same body a second time, but in the same order, so the
     * generated names are identical and do not drift. */
    c->nameUses.len = 0;

    anSetParamSymCount(f, 0);                    /* a generic body may be walked more than once */
    for (size_t i = 0; i < f->params.len; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        /* A parameter is mutable: it is a local copy handed over by the caller, as in C,
         * so `ref real` is allowed inside `fn f(real: Board)`. */
        Sym *sym = declare(c, p->name, p->type, true, false, p->line, 0);
        if (c->ctx->editor) editorBinding(c->ctx,sym,p->nameSpan,EC_PARAM,NULL,f->body);
        sym->ownedInput = p->receives;
        p->cname = sym->cname;
        /* The storage a reference parameter points at is **the caller's** (a borrow): the destination of
 * `(*p).f = v` is computed from the shallowest depth of the possible referents, and for a parameter
 * that is 0 (it lives past this frame). */
        if (p->type && tsub(c, p->type)->kind == TY_REF) sym->minPointee = 0;
        /* Record the binding now, while the scope exists: the effect summary runs later, with no
         * scope at all, and needs the identity to attribute a store to the right parameter. */
        if (anParamSymCount(f) < EFF_MAX_PARAMS) {
            int at = anParamSymCount(f);
            anParamSyms(f)[at] = sym;
            anSetParamSymCount(f, at + 1);
        }
    }
    /* The body does not open a scope of its own: parameters and body locals share one.
     * Shadowing a parameter with `let a = ...` is therefore only a new name, which is
     * legal and becomes `a__2` in the generated C, while `var a = ...` declares a second
     * piece of storage and is rejected (see `declare`). */
    if (!c->tt->procedures || !ckReplayProcedure(c, f)) {
        checkFuseFuncBody(c, f->body);
        for (size_t i = 0; i < f->body->u.block.stmts.len; i++) {
            Stmt **slot = (Stmt **)vecAt(&f->body->u.block.stmts, i);
            Stmt *lowered = arrayAssignLower(c, *slot);
            if (lowered) *slot = lowered;
            checkStmt(c, *slot);
        }
        if (c->tt->procedures) ckRecordProcedure(c, f);
    }

    /* The types of the declarations are final by now, so this is where a coroutine's frame can be
     * laid out -- and where rule 2 is enforced on it. */
    coroFrameLay(c, f);

    /* The types of the declarations are final by now, so this is the place to ask
     * whether every handle the function opened also gets closed. */
    checkOpenHandles(c, f);

    /* A `par` worker body is checked like an ordinary function, but a worker signature has a run-time
 * convention (its `id` is for the trampoline), so it is re-audited against the resolved shape once
 * the body has been checked. */
    if (planIsParWorker(f)) parWorkerAudit(c, f);

    /* A parameter the body never reads. extC lets the program keep it and the generated C marks it
     * `unused` so the C compiler stays quiet, but the reader deserves to hear about dead weight in
     * a signature they wrote. `self` is exempt: a method that ignores its receiver is ordinary. */
    size_t toCheck = checkParametersOnce(c, unexpanded) ? f->params.len : 0;
    for (size_t i = 0; i < toCheck; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        if (planIsParWorker(f) && p->name && (!strcmp(p->name, "id") ||
            (planParOwner(f) && !strcmp(p->name, "__extc_after")))) continue;
        if (!p->name || !p->cname || strcmp(p->name, "self") == 0) continue;
        if (stmtUsesCname(f->body, p->cname)) continue;
        if (unexpanded) {
            /* The signature is shared by every specialization. Only warn
             * when the declaration is unused in the entire source, even
             * when the program requests just one of the possible branches. */
            CnameCtx source = {.cname = p->name, .source = true};
            if (!cnameInStmt(&source, unexpanded)) continue;
        }
        ckWarnAt(c, p->line, p->nameSpan,
               "a parameter belongs to the signature, so it is kept and marked `unused` in the"
               " generated C",
               "parameter `%s` is never used", p->name);
    }

    collectEffects(c, f);      /* compute the effect summary; it is only recorded here */
    popScope(c);
    c->curFunc = savedFunc;
    c->inComptime = savedCt;
    resultsEnterOwner(savedOwner);
    c->curParams = savedParams;
    c->ctx = savedCtx;
}

/** @brief Capture one requesting site per concrete staged instance, without
 * adding fields to every expression, template or analysis result. */
typedef struct GenerationSite {
    FuncDef *instance;
    FuncDef *caller;
    CheckOrigin site;
    struct GenerationSite *next;
} GenerationSite;

/** @brief Report the first request chain. Type arguments are formatted only
 * on failure and are displayed in source notation, including nominal types. */
static void generationNotes(Checker *c, FuncDef *f, Ctx *ctx, int start) {
    if (ctx->diagCount <= start) return;
    Buf out;
    bufInit(&out, c->arena);
    for (unsigned depth = 0; depth < 8 && f; depth++) {
        GenerationSite *g = c->generations;
        while (g && g->instance != f) g = g->next;
        if (!g) break;
        if (depth) bufPuts(&out, "\n");
        bufPrintf(&out, "while generating %s(", FN(f));
        for (size_t i = 0; i < f->targs.len; i++) {
            if (i) bufPuts(&out, ", ");
            bufPuts(&out, typeStr(c, *(Type **)vecAt(&f->targs, i)));
        }
        bufPrintf(&out, "), requested at %s:%d", g->site.context->path, g->site.line);
        if (g->site.span.end > g->site.span.begin) {
            size_t begin = ctxOffset(g->site.context, g->site.line, 1);
            if (g->site.span.begin >= begin) bufPrintf(&out, ":%zu", g->site.span.begin - begin + 1);
        }
        f = g->caller;
    }
    if (!out.len) return;
    const char *trace = bufCstr(&out);
    for (int i = start; i < ctx->diagCount; i++) {
        Diag *d = &ctx->diags[i];
        d->note = d->note ? arenaPrintf(c->arena, "%s\n%s", d->note, trace) : trace;
    }
}

/** @brief Selection and checking share a diagnostic context. */
static void checkStagedFunction(Checker *c, FuncDef *f) {
    Ctx *ctx = f->ctx ? f->ctx : c->ctx;
    int start = ctx->diagCount;
    Stmt *source = planTemplate(f) ? planTemplate(f)->body : f->body;
    if (ckExpandBody(c, f)) checkFunc(c, f, source);
    generationNotes(c, f, ctx, start);
}

/** @brief A forwarded operator is arithmetic only if every representation
 * step forwards it as well. A user body may compute a different value. */
static bool staticBinary(Checker *c, Expr *e) {
    FuncDef *method = planCallee(e);
    if (!method) return !planNeedOp(e);
    Type *t = ttBase(e->u.bin.left->type);
    while (method && method->fromRepresentation && t && t->scalarParent) {
        t = t->scalarParent;
        if (!t->scalarBase) return true;
        const char *op = method->name;
        method = findOp(c->tt, t, op, t, !strcmp(op, "!=") ? "==" : NULL);
    }
    return false;
}

typedef struct {
    bool namedInteger;
    bool checkedConversion;
} StaticUse;

/** @brief Validate the syntax of a single scalar tree. Aggregate children
 * start separate trees so each field is checked at its own declared width. */
static bool staticParts(Checker *c, Expr *e, StaticUse *use) {
    if (!e) return false;
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STR: return true;
    case EX_ENUMVAL:
        for (size_t j = 0; j < e->u.enumval.args.len; j++)
            if (!isConstInit(c, *(Expr **)vecAt(&e->u.enumval.args, j))) return false;
        return true;
    case EX_BIN:
        return staticBinary(c, e) && staticParts(c, e->u.bin.left, use) &&
               staticParts(c, e->u.bin.right, use);
    case EX_UN:                                          /* `-1` */
        return e->prefix == PREFIX_NONE && !planCallee(e) && staticParts(c, e->u.un.operand, use);
    /* A struct literal whose every field is a constant is one too: nothing in it has
     * to run, and C has always spelled exactly this as a static initializer
     * (`static pt ORIGIN = { .x = 0, .y = 0 };`). An omitted field is the zero value,
     * which is a constant as well.
     *
     * Leaving it out made the one thing a library cannot do otherwise impossible:
     * `let cout: out = out { fd: 1 }` -- the stream object at the top of `std::io`.
     * The rule it was caught by exists for a real reason (a global is a C static
     * object, so its initializer has to be one C can fold), and a literal of
     * constants satisfies that reason; a call does not, and is still rejected. */
    case EX_STRUCTLIT: {
        for (size_t i = 0; i < e->u.lit.inits.len; i++) {
            FieldInit *fi = *(FieldInit **)vecAt(&e->u.lit.inits, i);
            /* An update may run a field copy protocol. Only an explicit
             * comptime initializer can execute that operation at build time. */
            if (fi && (fi->update || (fi->value && !isConstInit(c, fi->value)))) return false;
        }
        return true;
    }
    /* A function's **address** is a constant: the linker knows it before the program runs, and C
     * spells it `&f` in a static initializer without any code running. It has to be here for the
     * C-ABI line's table: a table of `fn` fields cannot be zero-initialized
     * (a `fn` has no zero value, which is the whole point), so it must be initialized where it is
     * declared -- and a table belongs at the top level, because the host hands it to a module that
     * may keep it. Without this the only way to build a table was to assign the slots in a function,
     * which put the storage in a frame: exactly the lifetime a table must not have. */
    case EX_IDENT: {
        if (planCallee(e)) return true;
        CxFoldValue v;
        if (!planStaticInteger(planStaticBinding(e).moduleSlot, &v)) return false;
        use->namedInteger = true;
        return true;
    }
    /* `null` is C's `(void *)0`: nothing runs to produce it. It matters for the same reason the
     * line above does -- a table has a `ctx: ?ref void` field, and the slot beside it holds a
     * function address. */
    case EX_NULL:  return true;
    case EX_CONV:
        if (planCallee(e)) return false;
        use->checkedConversion |= planConvCheck(e);
        return staticParts(c, e->u.conv.operand, use);
    /* An array literal of constants is a constant: C spells it as a brace initializer list
     * (`{ .data = { 1, 2, 3 } }`), which is exactly what a static object's initializer may
     * hold. This is the one way to write a table as data instead of as a function that
     * assigns it slot by slot -- and a 6000-entry assignment function is a 1.7MB function
     * for gcc to optimize, while the same table as data costs it almost nothing. A trailing
     * `...` (the rest are zero) needs no element of its own: C zero-fills the tail. */
    case EX_ARRAYLIT: {
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++) {
            if (!isConstInit(c, *(Expr **)vecAt(&e->u.arraylit.elems, i))) return false;
        }
        return true;
    }
    default: return false;
    }
}

/** @brief Prove checked integer expressions at the declaration site.
 * The optional result is reused by later references to a module constant. */
static bool staticInitializer(Checker *c, Expr *e, CxFoldValue *word) {
    StaticUse use = {0};
    if (!staticParts(c, e, &use)) return false;
    if (!word && !use.namedInteger && !use.checkedConversion) return true;
    Type *t = e->type && e->type->scalarBase ? e->type->scalarBase : e->type;
    if (!t || !ttIsInteger(t)) {
        if (!use.namedInteger) return !use.checkedConversion;
        CxFoldEnv env = planStaticEnv(c->arena);
        long double value;
        return t && (ttIsFloat(t) || ttIs(t, "bool")) && !cxStaticNumber(&env, e, &value);
    }
    CxFold f = planFoldInteger(c->arena, e);
    if (f.status == CXF_OK) {
        if (word) *word = f.value;
        return true;
    }
    if (f.status == CXF_TRAP)
        ckErrorAt(c, e->line, e->span,
                  "A static initializer must produce a value before any function runs.",
                  "initializer would trap: %s", f.why);
    return false;
}

/** @brief Check a block-scope static or a single element of an aggregate. */
bool isConstInit(Checker *c, Expr *e) {
    return staticInitializer(c, e, NULL);
}

/** @brief A build expression already owns its body. Ignore pipelines in
 * nested procedures, which belong to the procedure's own execution. */
static bool pipelineFree(void *ctx, Expr *e) {
    if (e->stageValue || e->kind == EX_LAMBDA) return true;
    return !e->pipeStage && astWalkExprChildren(e, ctx);
}

/** @brief Scan nested statements in an expression initializer. */
static bool pipelineFreeStmt(void *ctx, Stmt *s) {
    return astWalkStmtChildren(s, ctx);
}

/**
 * @brief Check top-level `let` and `var` declarations.
 *
 * A global lives at depth 0 and outlives every frame; two consequences then follow with no special
 * rule: the escape rule already rejects storing a local into a global, and a fixed-size global is a C
 * static object that needs no arena. The initializer must be constant, because a C static initializer
 * may contain constant expressions only.
 *
 * @param c  Checker.
 */
static void checkGlobals(Checker *c) {
    Ctx *entry = c->ctx;
    Module *m = c->m;
    for (size_t i = 0; i < m->globals.len; i++) {
        GlobalDef *g = *(GlobalDef **)vecAt(&m->globals, i);
        c->ctx = g->ctx ? g->ctx : entry;
        c->tt->curModName = g->modName;
        int buildBegin = planCtCount();
        /* Inference belongs to the current check. Leave the written
         * modifier intact and publish a materialized initializer in the plan. */
        bool buildBinding = g->isComptime;
        bool needsRunner = false;

        /* A global may not share a name with another global or with a function. */
        for (size_t j = 0; j < c->globals.len; j++)
            if (strcmp((*(Sym **)vecAt(&c->globals, j))->name, g->name) == 0)
                ckErrorAt(c, g->line, g->nameSpan, NULL, "`%s` is already a global", g->name);
        for (size_t j = ckFirstFunction(c, g->name); j != SIZE_MAX; j = ckNextFunction(c, j))
            ckErrorAt(c, g->line, g->nameSpan, NULL, "`%s` is already a function", g->name);

        if (g->ann) g->ann = ttResolve(c->tt, c->ctx, g->ann, g->line, NULL);
        if (ttIsError(g->ann)) g->ann = NULL;
        /* A module-level variable is shared with every task in the program: the thread rules
         * read a written type here like anywhere else. */
        ckValidateThreadType(c, g->ann, g->line);
        if (!g->init) {
            ckConcreteUse(c, g->ann, g->modName, g->line, DERIVE_STORAGE);
            /* Zero initialization: C clears static storage duration on its own, which is
             * what an uninitialized global means. A type containing a reference has no zero
             * value, though, and a global is depth 0, so there is nothing to borrow. */
            if (g->ann && typeContainsRef(c->tt, g->ann))
                ckErrorAt(c, g->line, g->nameSpan,
                        "a global is depth 0, so a reference inside it has nothing to "
                        "borrow from without an initializer.",
                        "cannot zero-initialize the global `%s`: it contains a reference",
                        g->name);
            if (g->isComptime)
                ckErrorAt(c, g->line, g->nameSpan,
                        "A `@comptime` binding is computed while the program is built, so with no "
                        "initializer there is nothing to compute.",
                        "a `@comptime` binding needs an initializer");
            if (!g->ann) g->ann = ttError(c->tt);
        } else {
            /* `noHoist` is deliberately not set for a global: its initializer is already
             * governed by the more fundamental rule that it must be a constant (C static
             * initialization; a global is a C static object). Reporting that rule is much
             * clearer than letting `??` report that there is nowhere to put a temporary.
             * The `get()` in `get() ?? -1` is not a constant anyway, so `??` is
             * irrelevant. */
            /* An array literal cannot state its own element type or, with a trailing
             * `...`, its length: the declared type is the only source for both. The local
             * `var` path does the same before checking the initializer. */
            if (g->ann) adoptContextType(g->init, g->ann);
            bool wasBuilding = c->inComptime;
            AstVisit visit = {.expr = pipelineFree, .stmt = pipelineFreeStmt, .ctx = &visit};
            if (g->isComptime && !pipelineFree(&visit, g->init)) c->inComptime = true;
            Type *it = checkValue(c, g->init);
            c->inComptime = wasBuilding;
            Type *declT = g->ann ? g->ann : it;
            if (g->ann) checkAssignable(c, g->ann, it, g->init, "initializer");

            /* Must run after the type check: `color.empty` is only rewritten into an enum
             * constant node (EX_ENUMVAL) by then, and before that it is still an
             * EX_FIELD. */
            bool integer = g->isConst && !g->mut && declT && declT->kind == TY_BUILTIN &&
                           !declT->scalarBase && ttIsInteger(declT);
            CxFoldValue word = {0};
            int before = c->ctx->diagCount;
            bool constant = staticInitializer(c, g->init, integer ? &word : NULL);
            bool diagnosed = before != c->ctx->diagCount;
            /* A materialised call already requested the build phase. Do
             * not require a second modifier on a containing initializer.
             * All other leaves must still be static. */
            if (!constant && !diagnosed && !g->isComptime &&
                buildBegin < planCtCount() && ckCtConstInit(c, g->init))
                buildBinding = true;
            needsRunner = buildBinding && !constant && !diagnosed;
            if (needsRunner && !ckCtConstInit(c, g->init)) {
                ckErrorAt(c, g->line, g->init->span,
                        "The initializer of a `@comptime` binding becomes a static object in the "
                        "generated C, so it has to be a constant in C's sense -- except that a call "
                        "to a `@comptime` function counts, because that call is replaced by the "
                        "constant it produced.",
                        "a `@comptime` binding must be a constant expression, or a call to a "
                        "`@comptime` function with constant arguments");
                continue;
            }
            if (diagnosed) {
                g->ann = ckReportedError(c);
            } else if (!buildBinding && !constant) {
                ckErrorAt(c, g->line, g->init->span,
                        "A global exists before any function runs, so its initializer has to be "
                        "a constant (a literal, an enum constant, a struct or array literal of "
                        "constants, or built-in arithmetic on those). For an operator with a user "
                        "body, use an @comptime binding or compute it inside a function.",
                        "the global `%s` must be initialized with a constant", g->name);
                /* Keep the name visible to avoid secondary lookup errors. */
                g->ann = ckReportedError(c);
            } else {
                checkEscape(c, g->init, 0, g->line, "this global");
                g->ann = declT;
                /* Publish only checked primitive constants. Each initializer
                 * reads the checked values directly from the plan. */
                if (integer && constant && word.bits)
                    planSetStaticInteger(g, cxNormalizeValue(word.v, ttIntBits(declT), ttIntSigned(declT)));
            }
        }

        /* A global of a type with an `@drop` hook gets that hook run at process exit
         * (`atexit`, emitted by codegen). Mark it reachable here: the only other place that does
         * so is a `var` declaration, and a global is not checked through `ST_VAR` in a body. */
        if (buildBinding) {
            ckCtGlobal(c, g);
            if (needsRunner && planCtAddBinding(g, c->ctx->path) < 0)
                ckErrorAt(c, g->line, g->nameSpan, NULL, "cannot record a build-time binding");
            if (buildBegin < planCtCount()) {
                const char *key = arenaPrintf(c->arena, "0:%020zu", i);
                for (int id = buildBegin; id < planCtCount(); id++) planCtSetOrder(id, key);
            }
        }
        if (!ttIsError(g->ann) && g->ann) {
            StructDef *sd = structOf(ttBase(ttIsError(g->ann) ? NULL : tsub(c, g->ann)));
            if (sd && sd->releaseMethod) planSetUsed(sd->releaseMethod, true);
        }

        Sym *s = (Sym *)arenaAllocZero(c->arena, sizeof(Sym));
        s->moduleSlot = g;
        s->name  = g->name;
        s->type  = g->ann;
        s->mut   = g->mut;
        s->declConst = g->isConst;
        s->comptimeBind = buildBinding;
        s->depth = 0;                     /* a global is depth 0 */
        s->line  = g->line;
        s->modName = g->modName;          /* the module that declared it, for qualified names */
        *(Sym **)vecPush(&c->globals) = s;
        globalsInsert(c, s);
    }
    c->ctx = entry;
    c->tt->curModName = NULL;
}

/* Create, or find, the concrete instance of a generic function.
 *
 * Why:
 *   An instance has to be born at the call site: a type instance such as
 *   `vector<i32>` is decided by the type, while the type arguments of a free function
 *   are known only where it is called.
 *
 * Params:
 *   c     - checker, used for the arena and for substitution
 *   tmpl  - the template function
 *   targs - one type argument per template parameter
 *   line  - source line of the instantiation; currently unused
 *
 * Returns:
 *   One instance per template and set of type arguments: a match is reused, otherwise a
 *   new instance is allocated. NULL when `tmpl` is NULL.
 *
 * Notes:
 *   - The instance is a FuncDef of its own: `tmpl` points back at the template, `targs`
 *     and `instName` are filled in, and the parameter and return types are substituted,
 *     so codegen emits it like any other function. Entering it still has to open the
 *     substitution of the template's type parameters.
 *   - The instance is appended to `funcInsts` for reuse, and to the module's function
 *     list for codegen.
 */
#define FUNC_INST_PREFIX "__extc_fi_"

/* How many concrete instances of free generic functions one compilation may build.
 *
 * A template can be instantiated inside its own body with a bigger type -- `grow<T>(x)` calling
 * `grow(box<T>)` -- and nothing stopped it: the compiler kept creating instances without
 * bound. This is a limit of the compiler, not of the language, so the message says so. */
#define FUNC_INST_LIMIT 4096

/* How deeply a **created** type may nest. The runaway in E3 does not just add instances: each
 * step instantiates with a type one level deeper (`box<T>` again), so by step N the type is N
 * levels deep and every copy of it costs O(N) -- the total is O(N^2) and the compiler was
 * OOM-killed after 54 seconds. Depth is the quantity that has to be bounded; the instance count
 * above is only a backstop. 64 is far above anything a source file can write by hand
 * (the attack suite's A4 uses 10) and far below anything that can exhaust memory. */
#define TYPE_DEPTH_LIMIT 64

/**
 * @brief Count the nesting depth of type-instantiation arguments (0 for an ordinary type).
 *
 * Recursion is truncated defensively: it runs on types the compiler itself built.
 *
 * @param t  Type.
 * @return   Nesting depth.
 */
static int typeDepth(Type *t) {
    if (!t) return 0;
    int best = 0;
    for (size_t i = 0; i < t->targs.len; i++) {
        int d = typeDepth(*(Type **)vecAt(&t->targs, i));
        if (d > best) best = d;
    }
    return best + (t->targs.len ? 1 : 0);
}

/** @brief An integer build argument may be 0 or negative in ordinary arithmetic.
 * Check it as a length only where the signature actually uses [n]. Do not
 * follow a named record's definition, whose formals have their own scope. */
static bool lengthUsedBy(Type *type, const char *name) {
    if (!type) return false;
    if (type->kind == TY_ARRAY && type->param && type->asize < 0 && !strcmp(type->param, name))
        return true;
    if (type->kind == TY_ARRAY || type->kind == TY_REF) return lengthUsedBy(type->inner, name);
    if (type->kind == TY_FN) {
        if (lengthUsedBy(type->ret, name)) return true;
        for (size_t i = 0; i < type->params.len; ++i)
            if (lengthUsedBy(*(Type **)vecAt(&type->params, i), name)) return true;
    }
    for (size_t i = 0; i < type->targs.len; ++i)
        if (lengthUsedBy(*(Type **)vecAt(&type->targs, i), name)) return true;
    return false;
}

/** @brief Test whether a build argument determines an array length in a parameter or result. */
static bool lengthInSignature(FuncDef *f, const char *name) {
    if (lengthUsedBy(f->ret, name) || lengthUsedBy(planCoroRetProto(f), name)) return true;
    for (size_t i = 0; i < f->params.len; ++i)
        if (lengthUsedBy((*(Param **)vecAt(&f->params, i))->type, name)) return true;
    return false;
}

/** @brief Turn inferred dimensions into the same value arguments as explicit lengths. */
void ckNormalizeLengths(Checker *c, FuncDef *tmpl, Vec *targs) {
    /* A length is a value. The witness array's element type need not become
     * part of the key when the only formal inferred from it was its length. */
    if (tmpl->constParams.len && targs) {
        for (size_t j = 0; j < targs->len && j < tmpl->typeParams.len; j++) {
            const char *param = *(const char **)vecAt(&tmpl->typeParams, j);
            Type **arg = vecAt(targs, j);
            for (size_t k = 0; k < tmpl->constParams.len; k++) {
                if (strcmp(param, *(const char **)vecAt(&tmpl->constParams, k))) continue;
                if (*arg && (*arg)->kind == TY_ARRAY && (*arg)->asize >= 0)
                    *arg = ttValueArg(c->tt, c->tI64, (*arg)->asize);
                break;
            }
        }
    }
}

/** @brief A specialization owns every writable signature slot. Default argument
 * syntax is read-only and cloned at the call. Body expansion is separate,
 * so ordinary generic calls do not pay for a recursive syntax copy. */
static FuncDef *specializeSignature(Checker *c, FuncDef *source, Vec *formals, Vec *args) {
    FuncDef *in = arenaAlloc(c->arena, sizeof *in);
    *in = *source;
    planSetTemplate(in, source);
    vecInit(&in->params, c->arena, sizeof(Param *));
    for (size_t i = 0; i < source->params.len; ++i) {
        const Param *p = *(Param **)vecAt(&source->params, i);
        bool expand = source->packName && i + 1 == source->params.len;
        Type *shape = expand ? *(Type **)vecAt(args, source->packIndex) : NULL;
        size_t count = expand ? shape->targs.len : 1;
        for (size_t j = 0; j < count; ++j) {
            Param *copy = arenaAlloc(c->arena, sizeof *copy);
            *copy = *p;
            Type *part = expand ? *(Type **)vecAt(&shape->targs, j) :
                                 ttSubstitute(c->tt, p->type, formals, args);
            copy->type = expand && source->packBorrow ? ttRef(c->tt, part) : part;
            if (expand) copy->name = arenaPrintf(c->arena, "$pack%zu", j);
            *(Param **)vecPush(&in->params) = copy;
        }
    }
    if (source->ret) in->ret = ttSubstitute(c->tt, source->ret, formals, args);
    return in;
}

/** @brief A bound on a pack quantifies over its elements. Other formal
 * parameters still refer to the original shape, including for empty packs. */
static bool instanceBounds(Checker *c, FuncDef *f, Vec *args, int line) {
    if (!f->packName)
        return ckCheckBounds(c->tt, c->ctx, f->bounds, &f->typeParams, args, FN(f), line);
    if (ttArgsHaveParam(args)) return true;
    Type *shape = *(Type **)vecAt(args, f->packIndex);
    Vec inputs;
    vecInit(&inputs, c->arena, sizeof(Type *));
    for (size_t j = 0; j < args->len; ++j)
        *(Type **)vecPush(&inputs) = *(Type **)vecAt(args, j);
    for (TypeBound *b = f->bounds; b; b = b->next) {
        TypeBound one = *b;
        one.next = NULL;
        if (b->position != f->packIndex) {
            if (!ckCheckBounds(c->tt, c->ctx, &one, &f->typeParams, args, FN(f), line)) return false;
            continue;
        }
        for (size_t j = 0; j < shape->targs.len; ++j) {
            *(Type **)vecAt(&inputs, f->packIndex) = *(Type **)vecAt(&shape->targs, j);
            const char *site = arenaPrintf(c->arena, "%s pack element %zu", FN(f), j + 1);
            if (!ckCheckBounds(c->tt, c->ctx, &one, &f->typeParams, &inputs, site, line)) return false;
        }
    }
    return true;
}

/**
 * @brief Create or find a concrete instance of a free generic function.
 *
 * A type instance (`vector<i32>`) is decided by the type, while a free function's type arguments are
 * read off the call site, so an instance can only be created there. The same `targs` list always maps
 * to the same instance.
 *
 * @param c      Checker; the instance is appended to `c->funcInsts` and to the module.
 * @param tmpl   Generic template; NULL yields NULL.
 * @param targs  Concrete type arguments.
 * @param line   Source line of the call requesting the instance.
 * @return       Stand-alone `FuncDef`: `tmpl` points back at the template, `targs` and `instName` are
 *               filled in, and parameter and return types are substituted; codegen emits it like an
 *               ordinary function.
 */
FuncDef *funcInstance(Checker *c, FuncDef *tmpl, Vec *targs, int line) {
    if (!tmpl) return NULL;
    if (tmpl->packName) {
        Type *shape = targs && tmpl->packIndex < targs->len ? *(Type **)vecAt(targs, tmpl->packIndex) : NULL;
        if (!shape || (shape != c->tUnit && !ttIsTuple(shape))) {
            ckError(c, line, NULL, "a pack requires a concrete argument shape");
            return NULL;
        }
    }
    ckNormalizeLengths(c, tmpl, targs);
    for (size_t j = 0; targs && j < targs->len; j++) {
        Type *arg = *(Type **)vecAt(targs, j);
        if (arg && arg->kind == TY_VALUE && arg->number <= 0 && j < tmpl->typeParams.len) {
            const char *name = *(const char **)vecAt(&tmpl->typeParams, j);
            if (lengthInSignature(tmpl, name)) {
                ckError(c, line, NULL, "array length %s must be a positive i64, got %lld",
                        name, (long long)arg->number);
                return NULL;
            }
        }
        int d = typeDepth(arg);
        if (d > TYPE_DEPTH_LIMIT) {
            ctxError(c->ctx, line, 1,
                     "This is a limit of the compiler, not something wrong with the program;"
                     " please report it together with the program that triggered it.",
                     "internal: a generic instance was requested with a type nested %d levels"
                     " deep (a template instantiated inside its own body with a growing type?)", d);
            return NULL;
        }
    }
    if (c->funcInsts.len >= FUNC_INST_LIMIT) {
        ctxError(c->ctx, line, 1,
                 "This is a limit of the compiler, not something wrong with the program;"
                 " please report it together with the program that triggered it.",
                 "internal: more than %d generic function instances were created"
                 " (a template instantiated inside its own body with a growing type?)",
                 FUNC_INST_LIMIT);
        return NULL;
    }
    /* Already built? One template plus one set of type arguments is one instance, so a
     * match is returned instead of allocating a second one. */
    for (size_t i = 0; i < c->funcInsts.len; i++) {
        FuncDef *in = *(FuncDef **)vecAt(&c->funcInsts, i);
        if (planTemplate(in) != tmpl || in->targs.len != targs->len) continue;
        bool same = true;
        for (size_t j = 0; j < targs->len; j++)
            if (!ttEquals(*(Type **)vecAt(&in->targs, j), *(Type **)vecAt(targs, j))) { same = false; break; }
        if (same) return in;
    }
    if (tmpl->bounds && !instanceBounds(c, tmpl, targs, line))
        return NULL;
    FuncDef *in = specializeSignature(c, tmpl, &tmpl->typeParams, targs);
    planSetUsed(in, false);
    vecInit(&in->targs, c->arena, sizeof(void *));
    for (size_t j = 0; j < targs->len; j++)
        *(Type **)vecPush(&in->targs) = *(Type **)vecAt(targs, j);
    if (planCoroRetProto(tmpl)) {
        in->ret = ttSubstitute(c->tt, planCoroRetProto(tmpl), &tmpl->typeParams, targs);
        planSetCoroFrameType(in, NULL);
        planSetIsCoro(in, false);
    }
    /* C name: `max_i32`, built by mangling the type arguments onto the name. */
    Buf b;
    bufInit(&b, c->arena);
    bufPuts(&b, tmpl->name);
    for (size_t j = 0; j < targs->len; j++) {
        bufPutc(&b, '_');
        bufPuts(&b, ttMangle(c->tt, *(Type **)vecAt(targs, j)));
    }
    planSetInstName(in, bufCstr(&b));
    in->typeParams.len = 0;             /* an instance has no type parameters left */
    *(FuncDef **)vecPush(&c->funcInsts) = in;
    *(FuncDef **)vecPush(&c->m->funcs) = in;   /* codegen emits the definition from this list */
    if (in->stagedBody && !ttArgsHaveParam(&in->targs)) {
        GenerationSite *g = arenaAlloc(c->arena, sizeof *g);
        CheckOrigin site = c->origin;
        if (!site.context || site.line != line)
            site = (CheckOrigin){.context = c->ctx, .line = line};
        *g = (GenerationSite){.instance = in, .caller = c->curFunc, .site = site, .next = c->generations};
        c->generations = g;
    }
    return in;
}

/**
 * @brief Infer and fill type parameters from argument types.
 *
 * For a call like `f<T>(x)`, inferring `T` from the argument type means matching `slice<T>` against
 * `slice<u8>`.
 *
 * @param tt     Type table.
 * @param tp     Type-parameter names, in the same order as `targs`.
 * @param targs  One cell per type parameter, filled in during inference; an already filled cell must
 *               agree with the new type.
 * @param want   Parameter type, may mention type parameters.
 * @param got    Type of the argument.
 * @return       False when it cannot be inferred (e.g. `T` appears only in the return type), in which
 *               case the call must spell it out: `f<i32>`.
 */
bool unifyTParams(TypeTable *tt, Vec *tp, Vec *targs, Type *want, Type *got) {
    if (!want || !got) return true;
    if (want->kind == TY_PARAM) {
        for (size_t i = 0; i < tp->len; i++) {
            if (strcmp(*(const char **)vecAt(tp, i), want->param) != 0) continue;
            Type *cur = *(Type **)vecAt(targs, i);
            if (cur) return ttEquals(cur, got);
            *(Type **)vecAt(targs, i) = got;
            return true;
        }
        return true;
    }
    if (want->kind == TY_REF && got->kind == TY_REF)
        return unifyTParams(tt, tp, targs, want->inner, got->inner);
    /* A callback supplies witnesses in both halves of its signature.
     * Reuse the same bindings so repeated parameters and explicit arguments
     * must agree. The instantiated call still checks the exact fn type. */
    if (want->kind == TY_FN && got->kind == TY_FN && ttHasParam(want)) {
        if (want->params.len != got->params.len) return false;
        for (size_t i = 0; i < want->params.len; i++)
            if (!unifyTParams(tt, tp, targs, *(Type **)vecAt(&want->params, i),
                              *(Type **)vecAt(&got->params, i))) return false;
        return unifyTParams(tt, tp, targs, want->ret, got->ret);
    }
    if (want->kind == TY_GENERIC && got->kind == TY_GENERIC) {
        if (want->sdef != got->sdef || want->targs.len != got->targs.len) return false;
        for (size_t i = 0; i < want->targs.len; i++)
            if (!unifyTParams(tt, tp, targs, *(Type **)vecAt(&want->targs, i),
                              *(Type **)vecAt(&got->targs, i))) return false;
        return true;
    }
    /* Generic **enum** instances (`option<T>`, `result<T,E>`) unify per argument exactly like generic
 * structs: without this arm, a signature such as `fn f<T>(o: option<T>)` could never infer `T` (the
 * library's `preludeIsNone` has precisely this shape). */
    if (want->kind == TY_ENUM && got->kind == TY_ENUM) {
        if (want->edef != got->edef || want->targs.len != got->targs.len) return false;
        for (size_t i = 0; i < want->targs.len; i++)
            if (!unifyTParams(tt, tp, targs, *(Type **)vecAt(&want->targs, i),
                              *(Type **)vecAt(&got->targs, i))) return false;
        return true;
    }
    /* An enum domain supplies a real type witness even if another enum
     * or an ordinary integer array happens to have the same length. */
    if (want->kind == TY_ARRAY && got->kind == TY_ARRAY && (ttArrayDomain(want) || ttArrayDomain(got)))
        return ttArrayDomain(want) && ttArrayDomain(got) &&
               unifyTParams(tt, tp, targs, ttArrayDomain(want), ttArrayDomain(got)) &&
               unifyTParams(tt, tp, targs, want->inner, got->inner);
    /* A member count cannot identify its owner. Infer only from the
     * element here, then check the exact shape after substitution. */
    if (want->kind == TY_ARRAY && want->bound && got->kind == TY_ARRAY)
        return unifyTParams(tt, tp, targs, want->inner, got->inner);
    /* A fixed length still permits a parameter in the element type,
     * including inside a callback such as fn([2]T) -> T. */
    if (want->kind == TY_ARRAY && got->kind == TY_ARRAY &&
        want->asize >= 0 && ttHasParam(want->inner))
        return want->asize == got->asize && unifyTParams(tt, tp, targs, want->inner, got->inner);
    /* `[N]T` against a concrete array: the `const` parameter's argument is the array type the
     * caller passed (that is where the length comes from), then the element types unify. */
    if (want->kind == TY_ARRAY && want->asize < 0 && want->param && got->kind == TY_ARRAY) {
        for (size_t i = 0; i < tp->len; i++) {
            if (strcmp(*(const char **)vecAt(tp, i), want->param) != 0) continue;
            Type *cur = *(Type **)vecAt(targs, i);
            /* Two different lengths: keep the first witness, so the instance is built and the
             * second argument is then checked against that length -- the diagnostic the author
             * needs ("expects `[3]f64`, found `[2]f64`") comes out of the ordinary argument check
             * instead of an "cannot infer" message here. */
            if (!cur) *(Type **)vecAt(targs, i) = got;
            break;
        }
        return unifyTParams(tt, tp, targs, want->inner, got->inner);
    }
    if (ttHasParam(want)) return false;   /* mentions T but the shapes disagree => cannot infer */
    return true;
}

/**
 * @brief Callback context for the instance-use closure: methods of the same owner reached from a
 *        method body are recorded as used by the same instance.
 */
typedef struct {
    Checker *c;     /* Checker: its type table is needed to substitute the receiver type */
    Vec *params;    /* Current instance's type-parameter names (struct or free-function template) */
    Vec *targs;     /* Corresponding type arguments */
} InstUseCtx;

/**
 * @brief `instUseClosure`'s expression callback: record a hit and keep walking the whole tree.
 *
 * @param raw  `InstUseCtx *`.
 * @param e    Current expression.
 * @return     Always true (the closure only grows, so there is no reason to stop early).
 */
static bool instUseOnExpr(void *raw, Expr *e) {
    InstUseCtx *ctx = raw;
    if (e) {
        FuncDef *callee = planCallee(e);
        if (callee && callee->owner && callee->owner->typeParams.len > 0 &&
            ctx->params && ctx->targs) {
            /* The receiver type may be an instance of another generic struct (`ndarray<T>::viewMut` calls
 * `ndview<T>::rowMajor`): substitute with the current instance's type arguments first, then take the
 * instance name. */
            Type *recvType = NULL;
            switch (e->kind) {
            case EX_METHOD: recvType = e->u.method.recv->type; break;
            case EX_ASSOC:  recvType = planAssocOwner(e); break;
            case EX_BIN:    recvType = e->u.bin.left->type; break;
            case EX_UN:     recvType = e->u.un.operand->type; break;
            default: break;
            }
            Type *t = recvType ? ttSubstitute(ctx->c->tt, recvType, ctx->params, ctx->targs) : NULL;
            Type *b = t ? ttBase(t) : NULL;
            if (b && b->kind == TY_GENERIC && b->sdef == callee->owner && b->name &&
                !ttHasParam(b))
                planSetInstUsed(callee, b->name);
        }
    }
    AstVisit v = { instUseOnExpr, NULL, ctx };
    return astWalkExprChildren(e, &v);
}

/**
 * @brief `instUseClosure`'s expression callback: record a hit and keep walking.
 *
 * @param raw  `InstUseCtx *`.
 * @param e    Current expression.
 * @return     Always true (walk the whole tree; the closure only grows).
 */
static bool instUseOnExpr(void *raw, Expr *e);

/**
 * @brief Whether a method body is emitted for one type instance.
 *
 * The checker and code generation must answer this the same way, or a body is emitted whose
 * generic call sites were never resolved (the C then names a function that is never defined).
 * Code generation emits a generic method's body for an instance when that instance used it, and
 * also when a dyn table names the method -- a virtual call has no static receiver, so every
 * instance's body has to exist.
 *
 * @param md        Method template (owner is the generic struct).
 * @param instName  Instance name, e.g. vector$slice_u8.
 * @return true when the body is emitted for that instance.
 */
static bool instBodyEmitted(FuncDef *md, const char *instName);

/** @brief Expand reachable methods once their owner is known, including hooks
 * reached by an implicit transfer. Calls in a selected arm can discover more
 * receivers, just like calls in an ordinary specialized free function. */
static void checkMethodInstances(Checker *c) {
    TypeTable *tt = c->tt;
    c->phase = PHASE_BODIES;
    size_t count = tt->instances.len;
    for (size_t j = 0; j < count; j++) {
        Type *t = *(Type **)vecAt(&tt->instances, j);
        if (!t || !t->sdef || ttArgsHaveParam(&t->targs)) continue;
        StructDef *sd = t->sdef;
        for (size_t k = 0; k < sd->methods.len; k++) {
            FuncDef *md = *(FuncDef **)vecAt(&sd->methods, k);
            if (!md->stagedBody || md->typeParams.len ||
                (!md->resourceProtocol && !instBodyEmitted(md, t->name)) ||
                ttStagedMethod(tt, md, t)) continue;
            tt->curModName = md->modName;
            FuncDef *body = specializeSignature(c, md, &sd->typeParams, &t->targs);
            body->targs = t->targs;
            *(MethodInstance *)vecPush(&tt->stagedMethods) = (MethodInstance){md, t, body};
            if (ckExpandBody(c, body)) checkFunc(c, body, md->body);
        }
    }
    tt->curModName = NULL;
    c->phase = PHASE_POST;
}

/** @brief Check whether a specific receiver needs a callable method. */
static bool instBodyEmitted(FuncDef *md, const char *instName) {
    return planInstUsed(md, instName) || planDynTable(md);
}
/**
 * @brief Record the methods of the **same struct** reached from an instance method body as used by
 *        this instance.
 *
 * A method body is shared by all instances: `self.grow()` resolved on the template carries the method
 * template but no instance, so when deciding per instance whether to emit a body,
 * `vector<i64>::push` would be emitted while its `grow` would not. Following the resolution
 * (`planCallee`), methods of the same owner are recorded here too; the set only grows, so this
 * terminates.
 *
 * @param c       Checker (its arena walks the AST).
 * @param body    Method body to walk.
 * @param params  Instance's type-parameter names.
 * @param targs   Corresponding type arguments.
 */
static void instUseClosure(Checker *c, Stmt *body, Vec *params, Vec *targs) {
    InstUseCtx ctx;
    ctx.c = c;
    ctx.params = params;
    ctx.targs = targs;
    AstVisit v = { instUseOnExpr, NULL, &ctx };
    if (body) (void)astWalkStmtChildren(body, &v);
}

/**
 * @brief Re-check a deferred operator use for one concrete instance.
 *
 * The two batches deferred to instantiation (this operator batch and the reference-rule batch) take
 * the same path for type instances and free-function instances, so they share one helper instead of a
 * second copy for `fn f<T>`.
 *
 * @param c         Checker.
 * @param ec        Recorded check whose operand types still mention type parameters.
 * @param params    Instance's type parameters.
 * @param targs     Instance's type arguments, positionally matching `params`.
 * @param instName  Instance name used in diagnostics.
 *
 * The caller must first set `c.substParams` / `c.substArgs` to this instance (`runRefCheck` reads
 * them through `tsub`). The diagnostic names the recorded operator, not a hard-coded `==`.
 */

static void runOpCheckCore(Checker *c, OpCheck *ec, Vec *params, Vec *targs, const char *instName);

/** @brief Replay a deferred operation with diagnostics anchored in the template's defining file. */
static void runOpCheck(Checker *c, OpCheck *ec, Vec *params, Vec *targs, const char *instName) {
    Ctx *saved = c->ctx;
    if (ec->func && ec->func->ctx) c->ctx = ec->func->ctx;
    runOpCheckCore(c, ec, params, targs, instName);
    c->ctx = saved;
}

/** @brief Substitute instance types before validating recorded patterns, unary and binary operations. */
static void runOpCheckCore(Checker *c, OpCheck *ec, Vec *params, Vec *targs, const char *instName) {
    TypeTable *tt = c->tt;
    if (ec->patterns) {
        Type *type = ttSubstitute(tt, ec->node->type, params, targs);
        ckMatchInstance(c, ec->node, ec->patterns, type, ec->node->line);
        return;
    }
    if (ec->node->kind == EX_UN) {
        Type *t = ttSubstitute(tt, ec->node->u.un.operand->type, params, targs);
        if (!ckUnarySupported(t, ec->op))
            ckError(c, ec->node->line, NULL, "cannot apply unary %s to %s in %s", ec->op, typeStr(c, t), instName);
        return;
    }
    Type *lt = ttSubstitute(tt, ec->node->u.bin.left->type, params, targs);
    Type *rt2 = ttSubstitute(tt, ec->node->u.bin.right->type, params, targs);
    if (ec->node->formatPart == FSTR_APPEND || ec->node->formatPart == FSTR_STREAM) {
        FuncDef *bytes = planCallee(ec->node);
        FuncDef *direct = findOp(tt, ttBase(lt), ec->op, rt2, NULL);
        FuncDef *hook = ttDisplayMethod(rt2);
        if (!direct && !hook && rt2->scalarBase) {
            Expr *slot = ec->node->u.bin.right;
            const char *scope = ttExpressionModule(slot, ec->func ? ec->func->modName : NULL);
            if (!ckConcreteUse(c, rt2, scope, slot->line, DERIVE_DISPLAY)) return;
            direct = findOp(tt, ttBase(lt), ec->op, rt2->scalarBase, NULL);
        }
        if (!bytes || rt2->kind == TY_REF || (!direct && !hook) ||
            (direct && (planDeclaredOutput(direct) != planDeclaredOutput(bytes) ||
                        !ttEquals(direct->ret, bytes->ret)))) {
            ckErrorAt(c, ec->node->line, ec->node->focus,
                      "Provide a public @display method on the interpolated type.",
                      "cannot interpolate `%s` in `%s`", typeStr(c, rt2), instName);
            return;
        }
        if (!direct) {
            planSetUsed(hook, true);
            ckNoteInstUse(hook, rt2);
        }
        planSetUsed(direct ? direct : bytes, true);
        return;
    }
    /* A `T op T` in the template is an instance's `A op B` here. The equality of the two is
     * **not** this function's business: `typeSupportsOp` below is the authority on "can this
     * type be compared with that one" -- it accepts native numerics, judges an array by its
     * element type **and the same array type on the other side**, and finds an operator method
     * for structs. Asking "is the left operand a struct?" first skips all of that for
     * every other type, so a `[1]i32 == i32` slips through and the emitted descriptor comparison
     * reads 8 bytes out of a 4-byte operand (ASan: stack-buffer-overflow in `extc_eq`, found by
     * tools/fuzz.py in a mutation of examples/generic-free-fn.extc). Let the authority decide. */
    bool derived = isEqualityOp(ec->op) && ttEquals(lt, rt2) &&
                   typeSupportsDerivedEquality(tt, lt);
    if (!derived && !typeSupportsOp(tt, lt, ec->op, rt2)) {
        const char *op = ec->op;
        Type *b = ttBase(lt);
        /* An instance the concrete-type path rejects for a better reason than "define a
         * method", so this does not tell the reader to go and write one:
         *   - `%` on a float instance: `%` is for integers;
         *   - an ordering operator on `bool` or a payload-free enum: ordering is for
         *     numbers (the concrete path reports the same thing).
         * Both messages mirror check_expr.c, which is where the concrete rules live. */
        if ((strcmp(op, "%") == 0 && ttIsNumeric(lt)) || (!isEqualityOp(op) && cmpIsNative(lt))) {
            ckErrorAt(c, ec->node->line, ec->node->focus, NULL,
                    "cannot apply `%s` to `%s`", op, typeStr(c, lt));
            return;
        }
        /* An enum with a payload has no `==` in C, and no method could fix that; the
         * concrete path points at `match` and so does this. */
        if (b && b->kind == TY_ENUM && enumHasPayload(b->edef) && isEqualityOp(op)) {
            ckErrorAt(c, ec->node->line, ec->node->focus,
                    "an enum with a payload is a tagged union -- compare it with `match`,"
                    " or write a method that does",
                    "`%s` is an enum with a payload, so it has no `%s`", typeStr(c, lt), op);
            return;
        }
        Buf note;
        bufInit(&note, c->arena);
        bufPrintf(&note,
                  "This generic operation uses `%s` on the concrete type. "
                  "Define `fn %s` on that type or choose one that supports the operation.", op, op);
        ckErrorAt(c, ec->node->line, ec->node->focus, bufCstr(&note),
                "`%s` needs `%s` to define `%s`", instName, typeStr(c, lt), op);
        return;
    }

    /* The instance answers with a method, and a method of an instance is emitted by code
     * generation only when it is marked used. This is the one place that knows it: the
     * template could not, `T` was opaque there, and the call site cannot, because code
     * generation resolves the operator again on the substituted type and finds the same
     * method without recording anything.
     *
     * Not marking it would let `T == T` instantiated at a slice call the prelude's
     * `slice<T>::==` without anybody emitting it, so the generated C would hold a call to a
     * function that does not exist. The node itself is not touched on purpose: the template
     * has one node and many instances, so a `func` stored here would be the wrong method
     * for every other instance. */
    FuncDef *m = findOp(tt, ttBase(lt), ec->op, rt2,
                        strcmp(ec->op, "!=") == 0 ? "==" : NULL);
    if (m) ckOperatorAccess(c, ec->func, m, ec->node);
    if (m) planSetUsed(m, true);
    if (m) ckNoteInstUse(m, lt);
}

/**
 * @brief Re-judge a deferred call result's USE record.
 *
 * The template accepted it because the value's type was the error type at the time; here the receiver
 * type is concrete, the method's real return type is known, and the expected type recorded at the use
 * site can finally be enforced. `instName` is the instance name, so the diagnostic reads
 * "`f_i32` expects `i8`, found `i64`" -- doing this at instantiation rather than on the template is
 * the point.
 *
 * @param c         Checker.
 * @param du        Recorded use site.
 * @param params    Instance's type-parameter names.
 * @param targs     Instance's type arguments.
 * @param instName  Instance name, used in diagnostics.
 */
static void runDeferredUse(Checker *c, DeferredUse *du, Vec *params, Vec *targs,
                           const char *instName) {
    TypeTable *tt = c->tt;
    /* Nodes that are not deferred method nodes carry their own type: compare the substituted expression
 * type. Values of type-parameter type come this way (`s = s + c.value()` inside `fn run<T>` records a
 * sum whose type on the template is `T`). Reading `u.method.recv` on such a node is wrong: that union
 * member is not `EX_METHOD`. */
    if (du->call->kind != EX_METHOD || planCallee(du->call)) {
        Type *vt = ttSubstitute(tt, du->call->type, params, targs);
        /* **Both** sides: `want` is very often the template's own parameter too (an argument checked
         * against `gen<T>`'s parameter, say), and substituting only the value reported a bogus
         * `` `gen_i64` expects `T`, found `i64` `` for every generic call in the corpus. */
        Type *wt = ttSubstitute(tt, du->want, params, targs);
        if (ttIsError(vt) || ttIsError(wt)) return;
        checkAssignable(c, wt, vt, du->call, arenaPrintf(c->arena, "`%s`", instName));
        return;
    }
    Type *rt = ttSubstitute(tt, du->call->u.method.recv->type, params, targs);
    FuncDef *f = findMethod(ttBase(rt), du->call->u.method.name);
    /* A missing method is reported by runMethodCheck; nothing to add here. */
    if (!f || !f->ret) return;
    Type *ret = f->ret;
    if (rt && rt->kind == TY_GENERIC && f->owner == rt->sdef)
        ret = ttSubstitute(tt, f->ret, &f->owner->typeParams, &rt->targs);
    if (ttIsError(ret)) return;
    checkAssignable(c, du->want, ret, du->call, arenaPrintf(c->arena, "`%s`", instName));
}

/**
 * @brief Re-check a deferred method call for one concrete instance.
 *
 * On the template the receiver type is a type parameter and no method is found, so the call is
 * recorded; here the receiver type is concrete: when the method exists it is marked used so codegen
 * emits it, and when it does not exist that is exactly why the deferral exists -- report that this
 * instance does not support the call.
 *
 * The node deliberately **records no `func`**: a template body has several instances, and a recorded
 * `func` would be the wrong method for all the others; codegen re-resolves on the substituted receiver
 * type, just as it does for operators. The argument count is checked here because nothing else can see
 * it: the template has no signature to compare against, and letting it through would only blow up in
 * the generated C.
 *
 * @param c         Checker.
 * @param mc        Deferred call: node, method name, argument count.
 * @param params    Instance's type-parameter names.
 * @param targs     Instance's type arguments.
 * @param instName  Instance name, used in diagnostics.
 */
static void runMethodCheckCore(Checker *c, MethodCheck *mc, Vec *params, Vec *targs,
                           const char *instName);

/** @brief Replay method resolution in the defining source context of the deferred call. */
static void runMethodCheck(Checker *c, MethodCheck *mc, Vec *params, Vec *targs,
                           const char *instName) {
    Ctx *saved = c->ctx;
    if (mc->func && mc->func->ctx) c->ctx = mc->func->ctx;
    runMethodCheckCore(c, mc, params, targs, instName);
    c->ctx = saved;
}

/** @brief Resolve the concrete receiver and check a deferred method call or function-pointer invocation. */
static void runMethodCheckCore(Checker *c, MethodCheck *mc, Vec *params, Vec *targs,
                           const char *instName) {
    TypeTable *tt = c->tt;
    Type *rt = ttSubstitute(tt, mc->node->u.method.recv->type, params, targs);
    Type *rb = ttBase(rt);
    /* The instance's type is a **bare `fn(...)` pointer**: `f.call(x)` on such a value is a call
     * through the pointer, not a method of the type. The template recorded the call as deferred
     * because `F` was opaque; the signature the call has to match is the pointer's own. */
    if (rb && rb->kind == TY_FN && mc->name && strcmp(mc->name, "call") == 0) {
        if (mc->nargs != rb->params.len) ckMethodArityError(c, mc->node, rb->params.len);
        return;
    }
    FuncDef *f = findMethod(rb, mc->name);
    if (!f) {
        Buf note;
        bufInit(&note, c->arena);
        bufPrintf(&note,
                  "This generic call needs a method on the concrete type. "
                  "Define `fn %s` on that type or choose one that provides it.", mc->name);
        ckErrorAt(c, mc->node->line, mc->node->focus, bufCstr(&note),
                "`%s` needs `%s` to define `%s`", instName, typeStr(c, rb), mc->name);
        return;
    }
    size_t want = f->params.len > 0 ? f->params.len - 1 : 0;     /* minus the receiver */
    if (mc->nargs != want) {
        ckMethodArityError(c, mc->node, want);
        return;
    }
    planSetUsed(f, true);
    ckNoteInstUse(f, rb);
}

/**
 * @brief Tell whether a deferred reference check belongs to this free-function instance.
 *
 * @param rc  A check deferred from a template body.
 * @param fi  Instance being replayed.
 * @return    True when the check came from this instance's own template and the template is generic;
 *            methods take the type-instance path and answer false.
 */
static bool refCheckApplies(RefCheck *rc, FuncDef *fi) {
    FuncDef *tmpl = planTemplate(fi);
    if (!fi || !tmpl) return false;
    if (rc->func != tmpl) return false;
    return tmpl->typeParams.len > 0;
}

/**
 * @brief Re-check one deferred reference rule for a concrete instance.
 *
 * A generic body is checked once on the template, where `T` is opaque, so every rule whose outcome
 * depends on `T` is replayed here per instance.
 *
 * @param c         Checker.
 * @param rc        Deferred check: the value, its depth, the depth it must fit into, and what the
 *                  reference rule applies to.
 * @param instName  Instance name, used in diagnostics.
 *
 * The depth recorded at template time is a snapshot of a world the level solver changes afterwards, so
 * shapes whose depth is **decided by an allocation site** are recomputed here, lowering only;
 * recomputation is not allowed for bindings -- their site is not fixed yet, and answering 0 would
 * accept a truly dangling pointer.
 */
static void runRefCheck(Checker *c, RefCheck *rc, const char *instName) {
    TypeTable *tt = c->tt;
        /* Does that `T` carry a reference in this instance? If not, this rule does not
         * apply here at all: `box<i64>::set` stays legal while `boxT<slice<u8>>::stash`
         * is rejected. That is exactly why `T` cannot simply be treated as
         * reference-carrying in every instance. */
        if (rc->isDerived) {
            Type *resolved = tsub(c, rc->declType);
            c->substParams = NULL;
            c->substArgs = NULL;
            ckConcreteUse(c, resolved, rc->derivedScope, rc->line, rc->derivedUse);
            return;
        }
        if (rc->isNewSize) {
            /* Still a type parameter (or `void`) after instantiation => the size is
             * still unknown => reject, naming the instance. */
            Type *nt = tsub(c, rc->declType);
            c->substParams = NULL;
            c->substArgs   = NULL;
            if (nt->kind == TY_PARAM || ttHasParam(nt) || ttIs(nt, "void"))
                ckError(c, rc->line,
                        "`new` needs a concrete type: its size is decided at compile time,"
                        " and this one is still not concrete after instantiation.",
                        "in instance `%s`: cannot `new` `%s` -- its size is not known"
                        " even here", instName, typeStr(c, nt));
            return;
        }

        if (rc->isZero) {
            /* Zero-value kind: does this instance's `T` have a zero value? */
            Type *zt = tsub(c, rc->declType);
            c->substParams = NULL;
            c->substArgs   = NULL;
            if (typeLacksZeroValue(tt, zt))
                ckError(c, rc->line,
                        "A generic body is checked once on the template, where `T` is"
                        " opaque -- so this is re-checked for every concrete instance."
                        " Give the local an initializer.",
                        "in instance `%s`: `%s` has no zero value (it contains a"
                        " reference)", instName, rc->what);
            return;
        }

        /* Same reasoning: a function that is never called needs no per-instance recheck. */
        if (rc->func && !planUsed(rc->func)) return;
        Type *vt = tsub(c, rc->val->type);
        /* Fourth kind: an owning value stored into a view element.
         *
         * The element storage is a plain array; the store copies the bytes and no hook runs for
         * that copy, so the value would be released twice -- once by this copy and once by the
         * original name. The concrete case is reported in `checkStoreEscape`; a template sees
         * only `T`, so the decision is made here with the instance's type. This is what makes
         * `vector<vector<i64>>` a compile error instead of the silent use-after-free it was.
         */
        if (rc->viewElem && !rc->viewMove && typeHasDrop(c, vt, 0)) {
            c->substParams = NULL;
            c->substArgs   = NULL;
            /* Report through the file the store was written in, not the caller's: the store
             * lives in the callee's body, so the entry file's path with the callee's line
             * number would point at an unrelated line of the wrong file. Naming the instance
             * keeps the call path visible from there. */
            const char *msg = arenaPrintf(c->ctx->arena,
                     "in instance `%s`: a view element cannot hold `%s` -- it owns a reservation"
                     " and the copy would never be dropped", instName, typeStr(c, vt));
            ctxError(rc->ctx ? rc->ctx : c->ctx, rc->line, 1,
                     "A container's element storage is a flat array: the store copies the bytes and no"
                     " `@drop` hook runs for that copy, so the value would be released twice. A view"
                     " cannot hold an element that owns a reservation.", "%s", msg);
            return;
        }
        c->substParams = NULL;
        c->substArgs   = NULL;
        /* The instantiated MIR body owns lifetime diagnostics. Concrete
         * type, zero value and ownership checks above still apply. */
        if (rc->func || !typeContainsRef(tt, vt)) return;

        /* Recompute with the level the solver settled on: take the smaller value,
         * it can only get tighter. */
        if (depthComesFromAlloc2(c, rc->val, 0)) {
            int now = solvedDepth(rc->val);
            if (now < rc->depth) rc->depth = now;
        }
        if (dbgOn("EXTC_DBG_AT"))
            fprintf(stderr, "[at] %s what=%s depth=%d at=%d kind=%d dca=%d svd=%d\n",
                    instName, rc->what, rc->depth, rc->at, (int)rc->val->kind,
                    depthComesFromAlloc2(c, rc->val, 0)?1:0, solvedDepth(rc->val));
        if (rc->depth > rc->at) {
            ckError(c, rc->line,
                    "A generic body is checked once on the template, where `T` is"
                    " opaque -- so the reference rules are re-checked for every"
                    " concrete instance.",
                    "in instance `%s`: %s would hold a reference to something that"
                    " dies first (depth %d, but this can only hold up to %d)",
                    instName, rc->target ? "this assignment" : rc->what,
                    rc->depth, rc->at);
        } else if (rc->target && rc->at == 0 && anBorrowed(rc)
                   && !valTracesToParam(c, rc->func, rc->val)) {   /* not parameter-backed */
            ckError(c, rc->line,
                    "A generic body is checked once on the template, where `T` is"
                    " opaque -- so the reference rules are re-checked for every"
                    " concrete instance.",
                    "in instance `%s`: cannot store a borrowed value into something"
                    " that outlives this call", instName);
        }
}

/**
 * @brief Intern the type instances that appear as **local declaration types** inside a body.
 *
 * A statement walk suffices: the failing shape is `var p: pair<T>` in a generic function, and
 * interning is a side effect of substitution itself.
 *
 * @param c  Checker.
 * @param f  Function definition.
 */
static void internLocalTypes(Checker *c, FuncDef *f) {
    if (!f || !f->body) return;
    Vec *params = f->typeParams.len ? &f->typeParams
                                   : (planTemplate(f) ? &planTemplate(f)->typeParams : NULL);
    Vec *targs  = f->targs.len ? &f->targs : NULL;
    if (!params || !targs) return;
    Vec stack;
    vecInit(&stack, c->arena, sizeof(Stmt *));
    *(Stmt **)vecPush(&stack) = f->body;
    while (stack.len) {
        Stmt *st = *(Stmt **)vecAt(&stack, stack.len - 1);
        stack.len--;
        if (!st) continue;
        /* The checker writes its results back into the AST (`Stmt.type`, `Expr.type`, ...), so a
         * statement's own type is often where an instance hides -- `let sl = arr[..]` has type
         * `slice<box<T>>` and nothing else in the body mentions that slice. Substituting it here
         * interns it (`ttGeneric`), early enough for the unit list: without this the generated C
         * named an instance nobody emitted (`'slice_box_i64' undeclared`). */
        if (st->type) (void)ttSubstitute(c->tt, st->type, params, targs);
        switch (st->kind) {
        case ST_VAR:
            if (st->u.var.ann) (void)ttSubstitute(c->tt, st->u.var.ann, params, targs);
            break;
        case ST_BLOCK:
            for (size_t i = 0; i < st->u.block.stmts.len; i++)
                *(Stmt **)vecPush(&stack) = *(Stmt **)vecAt(&st->u.block.stmts, i);
            break;
        case ST_IF:
            *(Stmt **)vecPush(&stack) = st->u.ifs.thenBody;
            *(Stmt **)vecPush(&stack) = st->u.ifs.elseBody;
            break;
        case ST_WHILE:
            *(Stmt **)vecPush(&stack) = st->u.whiles.body;
            break;
        case ST_MATCH:
            for (size_t i = 0; i < st->u.match.arms.len; i++)
                *(Stmt **)vecPush(&stack) = (*(MatchArm **)vecAt(&st->u.match.arms, i))->body;
            break;
        default:
            break;
        }
    }
}

/**
 * @brief Re-resolve a deferred call site into a concrete instance under the enclosing instance's
 *        substitution.
 *
 * Three steps: substitute the type arguments, intern (or create) that concrete instance, and point the
 * call expression's `func` at it (`cc->node->func`). Instances are interned (`funcInstance`
 * deduplicates), so one argument combination has exactly one instance.
 *
 * @param c              Checker.
 * @param cc             Recorded call site whose type arguments still mention type parameters.
 * @param enclosing      Enclosing instance's function definition.
 * @param enclosingInst  Enclosing instance's type; the fallback answer for a site that belongs to no
 *                       instance.
 * @param params         Enclosing instance's type-parameter names.
 * @param targs          Enclosing instance's type arguments, positionally matching `params`.
 */
static void resolveDeferredCall(Checker *c, CallCheck *cc, FuncDef *enclosing,
                                const Type *enclosingInst, Vec *params, Vec *targs) {
    if (!targs || !params) return;
    Vec concrete;
    vecInit(&concrete, c->arena, sizeof(void *));
    for (size_t i = 0; i < cc->targs.len; i++) {
        Type *a = *(Type **)vecAt(&cc->targs, i);
        /* `a` can be NULL (a slot the inference could not fill), and `ttSubstitute` is
         * not guaranteed to be NULL-safe, so bail out first: a failed inference should
         * have been reported on the template already, so here it only means this
         * instance is not ready yet and is skipped. */
        if (!a) return;
        Type *sub = ttSubstitute(c->tt, a, params, targs);
        if (!sub || ttHasParam(sub)) return;  /* still carries `T` => wait for an outer instance */
        *(Type **)vecPush(&concrete) = sub;
    }
    CheckOrigin saved = c->origin;
    FuncDef *caller = c->curFunc;
    c->origin = (CheckOrigin){.context = cc->func ? cc->func->ctx : c->ctx, .line = cc->node->line,
                             .span = cc->node->span};
    c->curFunc = enclosing;
    FuncDef *inst = funcInstance(c, cc->tmpl, &concrete, cc->node->line);
    c->curFunc = caller;
    c->origin = saved;
    if (!inst) return;
    planSetUsed(inst, true);
    /* The site may be shared by every instance of the enclosing body (`wrap<i32>` and
     * `wrap<meter>` share one `pick(x)`), and the answer differs per instance: record it
     * against the enclosing instance as well. The plain pointer stays as the fallback
     * answer for a site that belongs to no instance. */
    planSetCallee(cc->node, inst);
    planSetAltCallee(cc->node, enclosing, enclosingInst, inst);
}

/**
 * @brief The function whose body a deferred check was written in, when that body is a lambda's.
 *
 * A check recorded inside a lambda body carries the lambda's synthesized `call` method, because the
 * recording pass stores `c->curFunc`. That method is shared by every instance of the enclosing body,
 * so neither replay branch can find it: the type-instance branch keys on `owner` (the struct the
 * method belongs to, here the environment struct, which has no instances) and the free-function
 * branch keys on `planTemplate` (a `call` method is not an instance of anything). The enclosing body
 * is recorded on the environment struct, and *it* has instances.
 *
 * @param f  The `func` a deferred check was recorded against.
 * @return   The enclosing function; NULL when the check is not inside a lambda body.
 */
static FuncDef *lamHostOf(const FuncDef *f) {
    if (!f || !f->owner) return NULL;
    return planLamScope(f->owner);
}

/**
 * @brief One deferred check, replayed in one concrete instance.
 *
 * The four batches that need instance replay (operators, methods, deferred uses, references) all
 * walk the same two lists with the same guards; only the routine that re-checks the record differs.
 * They hand that routine to `replayInTypeInstances`/`replayInFuncInstances` through this type.
 *
 * @param c         The checker.
 * @param rec       The record, as the batch stored it.
 * @param params    The instance's type parameters (`owner->typeParams` or the template's).
 * @param targs     The instance's type arguments.
 * @param instName  The instance's C name, used in the diagnostic.
 */
typedef void (*ReplayFn)(Checker *c, void *rec, Vec *params, Vec *targs, const char *instName);

/**
 * @brief Replay a deferred check once per instance of a generic *type*.
 *
 * @param c      The checker.
 * @param tt     The type table that owns the instance list.
 * @param owner  The generic struct whose instances to visit.
 * @param gate   When non-NULL, only instances whose shared body actually used that method: a body
 *               shared by every element type must not force all of them to define the operator.
 * @param fn     The re-check to run.
 * @param rec    The record to pass to `fn`.
 */
static void replayInTypeInstances(Checker *c, TypeTable *tt, StructDef *owner, FuncDef *gate,
                                  ReplayFn fn, void *rec) {
    for (size_t j = 0; j < tt->instances.len; j++) {
        Type *inst = *(Type **)vecAt(&tt->instances, j);
        if (!inst || inst->sdef != owner) continue;
        if (ttArgsHaveParam(&inst->targs)) continue;
        if (gate && !planInstUsed(gate, inst->name)) continue;
        fn(c, rec, &owner->typeParams, &inst->targs, inst->name);
    }
}

/**
 * @brief Replay a deferred check once per instance of a generic free function.
 *
 * The record stores the function it was written in, so only instances of that template are replayed
 * (a method is never an instance of a free function, which is why the caller can run this
 * unconditionally).
 *
 * @param c     The checker.
 * @param tmpl  The generic function template.
 * @param fn    The re-check to run.
 * @param rec   The record to pass to `fn`.
 */
static void replayInFuncInstances(Checker *c, FuncDef *tmpl, ReplayFn fn, void *rec) {
    for (size_t j = 0; j < c->funcInsts.len; j++) {
        FuncDef *fi = *(FuncDef **)vecAt(&c->funcInsts, j);
        if (!fi || planTemplate(fi) != tmpl) continue;
        if (ttArgsHaveParam(&fi->targs)) continue;
        fn(c, rec, &planTemplate(fi)->typeParams, &fi->targs, planInstName(fi));
    }
}

/**
 * @brief Replay a deferred check for a body written inside a lambda, once per instance of the body
 *        that lambda is written in.
 *
 * A `call` method is neither an instance of the environment struct nor an instance of a free
 * function template, so both ordinary branches skip it. The environment records the enclosing
 * function, and *that* has instances. A lambda inside a lambda is refused earlier (the inner
 * environment would have to be laid out inside the outer one), so one hop is enough.
 *
 * @param c      The checker.
 * @param tt     The type table that owns the instance list.
 * @param recFunc The function a deferred check was recorded against.
 * @param fn     The re-check to run.
 * @param rec    The record to pass to `fn`.
 * @return       true when the record was inside a lambda body (whether or not any instance exists).
 */
static bool replayInLambdaInstances(Checker *c, TypeTable *tt, FuncDef *recFunc, ReplayFn fn,
                                    void *rec) {
    FuncDef *host = lamHostOf(recFunc);
    if (!host) return false;
    if (host->owner && host->owner->typeParams.len > 0) {
        replayInTypeInstances(c, tt, host->owner, NULL, fn, rec);
    } else if (host->typeParams.len > 0) {
        replayInFuncInstances(c, host, fn, rec);
    }
    return true;
}

/** @brief Replay one recorded operator use in one instance. */
static void replayOpRecord(Checker *c, void *rec, Vec *params, Vec *targs, const char *instName) {
    runOpCheck(c, (OpCheck *)rec, params, targs, instName);
}

/** @brief Replay one recorded method call in one instance. */
static void replayMethodRecord(Checker *c, void *rec, Vec *params, Vec *targs,
                               const char *instName) {
    runMethodCheck(c, (MethodCheck *)rec, params, targs, instName);
}

/** @brief Replay one recorded deferred use in one instance. */
static void replayDeferredRecord(Checker *c, void *rec, Vec *params, Vec *targs,
                                 const char *instName) {
    runDeferredUse(c, (DeferredUse *)rec, params, targs, instName);
}

/** @brief Replay one recorded reference rule in one instance. */
static void replayRefRecord(Checker *c, void *rec, Vec *params, Vec *targs, const char *instName) {
    /* `runRefCheck` reads the substitution context from the checker rather than taking it. */
    c->substParams = params;
    c->substArgs   = targs;
    runRefCheck(c, (RefCheck *)rec, instName);
}

/** @brief Report fact-table sizes and pass visit counts when checker work tracing is enabled. */
static void reportCheckWork(const Checker *c, Module *m) {
    if (c->fxOn) {
        size_t nBodies = 0, nEdges = 0;
        for (size_t i = 0; i < m->funcs.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
            if (!f || !f->body) continue;
            nBodies++;
            nEdges += f->callees.len;
        }
        for (size_t i = 0; i < m->structs.len; i++) {
            StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
            for (size_t j = 0; j < sd->methods.len; j++) {
                FuncDef *f = *(FuncDef **)vecAt(&sd->methods, j);
                if (!f || !f->body) continue;
                nBodies++;
                nEdges += f->callees.len;
            }
        }
        fprintf(stderr, "[fx] sizes: bodies=%zu calleeEdges=%zu\n", nBodies, nEdges);
        fprintf(stderr, "[fx] effects: calls=%ld cached=%ld edges=%ld\n",
                c->fxEffCalls, c->fxEffCached, c->fxEffEdges);
    }
}

/** @brief Release the checker's resizable indexes. The keys, symbols and
 * analysis results stay in the compilation arena for the remaining passes. */
static bool finishChecker(Checker *c, bool ok) {
    free(c->gsymSlots);
    free(c->bmemo);
    return ok;
}

/**
 * @brief Check one whole module: the entry point of this pass.
 *
 * Runs its stages in a fixed order: intern names -> resolve signatures and the types in fields
 * and enum payloads -> check for duplicate declarations -> check globals -> check each function
 * body -> replay the deferred checks per concrete instance -> close the analyses (`needsHome`
 * transitive closure, the escape set, effect summaries, the level solver, the arena passed at each
 * call) -> hand the decisions to codegen.
 *
 * The order is not free. Instances are created while function bodies are checked, so the closure
 * has to run after the bodies; `needsHome` is only final after the closure; and the escape set has
 * to be known before each call's arena is chosen, so the closing stage recomputes it instead of
 * reusing per-function results. `refDepth` and `arenaLevel` describe the same thing, and after the
 * solver runs every site's `refDepth` must be resynchronised from the final `arenaLevel`, or the two
 * fields contradict each other.
 *
 * @param ctx    Compile context; `hasError` is set when a diagnostic is emitted.
 * @param arena  Arena used for this pass's allocations.
 * @param tt     Type table.
 * @param m      Module to check.
 * @return       true when the module has no errors.
 */
bool checkModule(Ctx *ctx, Arena *arena, TypeTable *tt, Module *m) {
    /* The phase is explicit state (the phase contract). */
    if (!expandModuleMacros(m)) return false;
    double tB0=0,tB1=0,tB2=0,tB3=0,tB4=0,tB5=0,tB6=0,tB7=0,tB8=0;
    Checker c;    memset(&c, 0, sizeof c);
    vecInit(&c.funcInsts, arena, sizeof(void *));   /* free function instances */
    c.ctx = ctx;
    c.arena = arena;
    c.tt = tt;
    c.m = m;
    /* `-fallow-c` is the driver escape hatch for the compiler fixtures; it arrives on the root
     * context, and the checker reads it from there. */
    c.allowC = ctx->allowC;
    c.fxOn = dbgOn("EXTC_DBG_FX");
    vecInit(&c.scopes, arena, sizeof(void *));
    vecInit(&c.opChecks, arena, sizeof(void *));
    vecInit(&c.methodChecks, arena, sizeof(void *));   /* #57: method calls on a type parameter */
    vecInit(&c.deferredUses, arena, sizeof(void *));
    vecInit(&c.explicitTargs, arena, sizeof(void *));  /* `f<i32>(...)`: handed to inference */   /* #79: uses of a deferred call's result */
    vecInit(&c.globals, arena, sizeof(void *));
    vecInit(&c.nameUses, arena, sizeof(void *));
    vecInit(&c.narrow, arena, sizeof(void *));
    vecInit(&c.refChecks, arena, sizeof(void *));
    vecInit(&c.callChecks, arena, sizeof(void *));   /* deferred call sites */
    vecInit(&c.narrowMarks, arena, sizeof(size_t));

    /* The C body rules that need the whole module: two bodies may not share a C symbol, and a
     * file-level C block follows the same standard-library rule as a function body. */
    checkCBodies(&c, m);

    /* ---- The **handle** protocol, before any body is checked ----
     * `coroutine<T>` is a storage type, so `next`/`value`/`send` on it must exist whatever order the
     * checker walks functions in: a library may drive handles without declaring a coroutine itself,
     * and the method would otherwise be missing when its body is checked. */
    for (size_t hi = 0; hi < m->structs.len; hi++) {
        StructDef *hsd = *(StructDef **)vecAt(&m->structs, hi);
        Checker   *cc  = &c;
        if (!hsd || !hsd->name || strcmp(hsd->name, "coroutine") != 0) continue;
        if (hsd->methods.len) continue;                 /* synthesized (pre-pass or on demand) */
        /* Same as the on-demand synthesis path: use **the type parameter names of the marker
         * itself**, because substitution matches by name (`param`). `A` comes in from `send` and
         * `B` goes out through `value`; a `coroutine<T>` that names only one parameter falls back
         * at the substitution. */
        const char *an = hsd->typeParams.len > 0
            ? *(const char **)vecAt(&hsd->typeParams, 0) : "A";
        const char *bn = hsd->typeParams.len > 1
            ? *(const char **)vecAt(&hsd->typeParams, 1) : an;
        Type *tpA = arenaAllocZero(cc->arena, sizeof *tpA);
        tpA->kind = TY_PARAM; tpA->name = an; tpA->param = an;
        vecInit(&tpA->targs, cc->arena, sizeof(Type *));
        Type *tpB = arenaAllocZero(cc->arena, sizeof *tpB);
        tpB->kind = TY_PARAM; tpB->name = bn; tpB->param = bn;
        vecInit(&tpB->targs, cc->arena, sizeof(Type *));
        Type *hinst = arenaAllocZero(cc->arena, sizeof *hinst);
        hinst->kind = TY_GENERIC;                       /* an instance with targs: `coroutine<T>` */
        hinst->name = hsd->name;
        hinst->sdef = hsd;
        vecInit(&hinst->targs, cc->arena, sizeof(Type *));
        *(Type **)vecPush(&hinst->targs) = tpA;
        *(Type **)vecPush(&hinst->targs) = tpB;
        addCoroMethods(cc, hinst, tpA, tpB, true, hsd->line, NULL);
    }

    c.tI32  = ttFromName(tt, "i32");
    c.tI64  = ttFromName(tt, "i64");
    c.tF64  = ttFromName(tt, "f64");
    c.tBool = ttFromName(tt, "bool");
    /* A string literal has type `slice<u8>`.
     * It comes from the prelude, so the string type itself is written in extC and the
     * compiler only has to turn the literal into one of its values. */
    {
        Type *base = ttFromName(tt, "slice");
        if (base && base->kind == TY_STRUCT && base->sdef) {
            c.sliceDef = base->sdef;
            Vec args;
            vecInit(&args, arena, sizeof(void *));
            *(Type **)vecPush(&args) = ttFromName(tt, "u8");
            c.tSliceU8 = ttGeneric(tt, base->sdef, &args);
        } else {
            c.tSliceU8 = ttError(tt);
            ctxError(ctx, 1, 1,
                     "the prelude (stdlib/prelude.extc) must define `slice<T>`",
                     "the prelude does not define `slice`, so string literals cannot work");
        }
    }

    /* Intern every struct / type first: method signature comparison needs them. */
    for (size_t i = 0; i < m->structs.len; i++)
        ttFromName(tt, (*(StructDef **)vecAt(&m->structs, i))->name);
    for (size_t i = 0; i < m->types.len; i++)
        ttFromName(tt, (*(TypeDef **)vecAt(&m->types, i))->name);

    /* The thread primitives decode by name, once, here: `task<T>` and `chan<T>` are prelude
     * markers whose methods the checker synthesizes (see check_threads.c). Doing it after the
     * interning loop is what makes `ttFromName` resolve both markers; doing it before any body is
     * checked is what makes a call site find the methods. */
    ckTypeProcedures(&c);
    ckThreadsSetup(&c);
    /* Attach every `impl` block to its target type.
     *
     * This has to happen before signatures are resolved, because the attachment makes the
     * methods **indistinguishable** from methods written inside the type's body: from here on
     * every pass that walks "struct x method" (signature resolution, body checks, the escape and
     * borrow rules, operator collection, code generation) reaches them with no pass changed at
     * all. That is what makes an attachment point this cheap.
     *
     * A builtin scalar has no declaration body to attach to, so a synthetic holder is created
     * for it: the holder goes into this module's struct list (so those passes see the methods)
     * but is NOT interned under its name in the type table (so `i64` keeps resolving to the
     * builtin, never to a struct) and code generation emits no C struct for it. `Type.mholder`
     * points back at it, which is where method lookup ends up.
     *
     * The holder is keyed off the **type**, not off this module: attaching the same method twice
     * -- from two impl blocks, from two modules, or from the prelude and the program -- hits the
     * duplicate check below. A type has one method set, and coherence is enforced by that check
     * rather than by "the last one silently wins". */
    if (dbgOn("EXTC_DBG_IMPL"))
        fprintf(stderr, "[impl] %zu block(s), %zu struct(s), %zu type(s)\n",
                m->impls.len, m->structs.len, m->types.len);
    Vec prefixOnly;
    vecInit(&prefixOnly, arena, sizeof(FuncDef *));
    for (size_t i = 0; i < m->impls.len; i++) {
        ImplDef *im = *(ImplDef **)vecAt(&m->impls, i);
        tt->curModName = im->modName;
        if (ttAliasDefinition(tt, im->typeName)) {
            ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                       "Declare the implementation on the original type.",
                       "a transparent alias cannot own an `impl` block");
            continue;
        }
        if (dbgOn("EXTC_DBG_IMPL"))
            fprintf(stderr, "[impl]   target `%s` with %zu method(s)\n", im->typeName, im->methods.len);
        /* `impl Trait for Type` asks three questions, and all three are about the **pair**, which
         * is why they are answered here -- at the attachment point, where the type's one method
         * set is decided -- rather than in a pass of their own. */
        if (im->traitName) {
            TraitDef *tr = NULL;
            for (size_t k = 0; k < m->traits.len; k++) {
                TraitDef *cand = *(TraitDef **)vecAt(&m->traits, k);
                if (cand->name && strcmp(cand->name, im->traitName) == 0) {
                    /* Check arity before substituting the explicit arguments
                     * into each required signature. */
                    if (im->traitArgs.len != cand->typeParams.len) {
                        ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                                 "Name the trait's type arguments here: `impl Codec<i64> for X`.",
                                 "`impl %s for %s`: the trait has %zu type parameter(s), %zu given",
                                 DN(cand), im->typeName, cand->typeParams.len, im->traitArgs.len);
                        break;
                    }
                    tr = cand;
                    break;
                }
            }
            if (!tr) {
                ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->traitSpan,
                         "A trait is declared with `trait Name { ... }`, and an `impl` block must"
                         " name one that exists.",
                         "`impl` on unknown trait `%s`", im->traitName);
                continue;
            }
            /* One implementation per (trait, type): the method set of a type is flat, so a second
             * implementation could only be a silent redefinition. */
            bool dup = false;
            for (size_t k = 0; k < i && !dup; k++) {
                ImplDef *prev = *(ImplDef **)vecAt(&m->impls, k);
                dup = prev->traitName && strcmp(prev->traitName, im->traitName) == 0 &&
                      strcmp(prev->typeName, im->typeName) == 0;
                if (dup)
                    ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                             "A type has one implementation of a trait. Two behaviours means two"
                             " traits.",
                             "`%s` is already implemented for `%s` (first at line %d)",
                             DN(tr), im->typeName, prev->line);
            }
            planSetImplTrait(im, tr);
            /* Completeness. Whether the signatures agree is a question for the types, and is
             * answered once those are resolved; this half asks whether the names are there. */
            for (size_t k = 0; k < tr->methods.len; k++) {
                FuncDef *want = *(FuncDef **)vecAt(&tr->methods, k);
                bool found = false;
                for (size_t j = 0; j < im->methods.len && !found; j++)
                    found = strcmp((*(FuncDef **)vecAt(&im->methods, j))->name, want->name) == 0;
                if (!found)
                    ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                             "An implementation supplies every method the trait declares.",
                             "`impl %s for %s` is missing `%s`",
                             DN(tr), im->typeName, want->name);
            }
        }
        /* Resolve the target the way a type annotation is resolved: `ttResolve` consults the
         * module's rename table and the bare-name aliases (`string` -> `stl$string`), counts
         * matches, and refuses an ambiguous bare name with the message every other type
         * position gets. `ttFromName` alone only knows the builtins and the declarations of
         * this module -- which silently made `impl string { ... }` from an importing module an
         * "unknown type" (found by writing `stl/stringio.extc`, the streaming pilot). */
        Type *base = typeNamed(arena, im->typeName);
        /* `impl slice<u8>`: the arguments belong to the target, and `ttResolve` resolves them the
         * way it resolves an annotation's (`targs` is recursed into). */
        base->targs = im->typeArgs;
        base->nameSpan = im->targetSpan;
        Type *t = ttResolve(tt, im->ctx ? im->ctx : ctx, base, im->line,
                            im->typeParams.len ? &im->typeParams : NULL);
        StructDef *sd = NULL;
        if (ttIsError(t)) continue;
        if (!t) {
            ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                     "An `impl` block extends a type that exists: a struct declaration, or a "
                     "builtin scalar such as `i64`.",
                     "`impl` on unknown type `%s`", im->typeName);
            continue;
        }
        if (!implHomeAllowed(&c, im, t)) continue;
        if (t->kind == TY_BUILTIN) {
            sd = t->mholder;
            if (!sd) {
                sd = (StructDef *)arenaAllocZero(arena, sizeof(StructDef));
                sd->name = im->typeName;
                sd->line = im->line;
                planSetBuiltinHolder(sd, true);
                sd->type = t;
                vecInit(&sd->typeParams, arena, sizeof(void *));
                vecInit(&sd->fields, arena, sizeof(void *));
                vecInit(&sd->methods, arena, sizeof(void *));
                t->mholder = sd;
                *(StructDef **)vecPush(&m->structs) = sd;
            }
        } else if (t->kind == TY_ENUM) {
            /* An enum owns methods the same way a builtin scalar does: through a synthetic holder
             * that hangs off the type. The two have the same reason -- neither has a declaration
             * body the methods could be written into -- and every pass already reaches a holder
             * (signature resolution walks `StructDef.methods`, `findMethod` asks `mholder`
             * first, and codegen emits no C struct for a holder but does emit its methods). */
            sd = t->mholder;
            if (!sd) {
                if (im->typeParams.len > 0) {
                    /* Unlike a struct, an enum has no declaration body a generic method set could
                     * live in: the holder is always per type. So a generic `impl` block has no
                     * home yet -- reject it by name instead of letting the signature pass discover
                     * an unresolved `T` two errors later. */
                    ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                             "An enum owns methods per type: write the instance's type arguments,"
                             " e.g. `impl maybe<i64>`.",
                             "`impl` on a generic enum declaration is not supported yet");
                    continue;
                }
                sd = (StructDef *)arenaAllocZero(arena, sizeof(StructDef));
                /* A method's C symbol carries its owner's name (`stone_isBlack`), so the holder
                 * takes the type's own name -- the mangled one, which is what `cType` prints for
                 * the receiver. And the declaring module comes along, because the `@ext` rule
                 * below asks whether the block lives where the type does. */
                sd->name = (t->name && t->name[0]) ? t->name : "$enum";
                sd->modName = t->edef ? t->edef->modName : NULL;
                sd->line = im->line;
                planSetBuiltinHolder(sd, true);   /* no C struct: the enum's own type is the layout */
                sd->type = t;
                vecInit(&sd->typeParams, arena, sizeof(void *));
                vecInit(&sd->fields, arena, sizeof(void *));
                vecInit(&sd->methods, arena, sizeof(void *));
                t->mholder = sd;
                *(StructDef **)vecPush(&m->structs) = sd;
            }
        } else {
            sd = structOf(t);
            if (!sd) {
                ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                         "A type that can own methods is a `struct`, an `enum`, or a builtin"
                         " scalar. A view and a reference are not declarations.",
                         "`impl` on `%s`, which cannot own methods", im->typeName);
                continue;
            }
            /* `impl<T> pair<T> { ... }`: the methods belong to the generic declaration's body --
             * `structOf(t)` already is that body, and the machinery that instantiates
             * body-declared methods (`resolveSignature` + `ttSubstitute` over `tt->instances`)
             * then gives every instance its own copy. The only thing to check is the names: a
             * method's signature resolves against `f->owner->typeParams`, so a block that renames
             * `T` to `U` would leave `U` unknown. Flat on purpose -- a nested version of this
             * check is what broke the build the first time. */
            if (im->typeParams.len > 0) {
                bool bad = im->typeParams.len != sd->typeParams.len;
                for (size_t pi = 0; !bad && pi < im->typeParams.len; pi++)
                    bad = strcmp(*(const char **)vecAt(&im->typeParams, pi),
                                 *(const char **)vecAt(&sd->typeParams, pi)) != 0;
                if (bad) {
                    ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                             "Name the block's type parameters exactly as the type declares them:"
                             " the methods are resolved against the declaration's body.",
                             "`impl` on `%s`: the type parameters must match the declaration's",
                             im->typeName);
                    continue;
                }
            }
            if (sd->typeParams.len > 0 && im->typeParams.len == 0) {
                if (t->targs.len == 0) {
                    ctxErrorAt(im->ctx ? im->ctx : ctx, im->line, im->targetSpan,
                             "A generic type's methods are declared inside its own body; extending "
                             "every instance at once needs the block's own type parameters.",
                             "`impl` on generic type `%s` is not supported yet", im->typeName);
                    continue;
                }
                /* The block names an **instance** (`slice<u8>`), and an instance's method set is
                 * its own: attaching to the generic body would hand `slice<i32>` the same methods
                 * and substitute `Self` to the wrong type. The holder hangs off the `Type`, which
                 * is exactly how a builtin scalar's `impl i64 { ... }` block is kept. */
                StructDef *ih = t->mholder;
                if (!ih) {
                    ih = (StructDef *)arenaAllocZero(arena, sizeof(StructDef));
                    /* The holder is a **distinct declaration** from the generic one, so it needs a
                     * distinct name: reusing `im->typeName` collided with the generic's own
                     * declaration and tripped the reserved-definition check (`slice` comes from
                     * the prelude). The mangled name of the instance is unique by construction. */
                    ih->name = (t->name && t->name[0]) ? t->name : "$inst";
                    ih->line = im->line;
                    planSetBuiltinHolder(ih, true);   /* no C struct of its own: the instance has one */
                    ih->type = t;
                    vecInit(&ih->typeParams, arena, sizeof(void *));
                    vecInit(&ih->fields, arena, sizeof(void *));
                    vecInit(&ih->methods, arena, sizeof(void *));
                    t->mholder = ih;
                    /* The holder has to be in `m->structs`, exactly like a builtin scalar's: the
                     * pass that resolves method signatures walks `StructDef.methods`, so a holder
                     * nobody walks keeps `TY_UNRESOLVED` signatures -- which showed up as
                     * "initializer expects `i64`, found `i64`" (two names, one unresolved type). */
                    *(StructDef **)vecPush(&m->structs) = ih;
                }
                sd = ih;
            }
        }
        /* No duplicate check here **on purpose**. Attaching a method must make it
         * indistinguishable from one written in the body, and the rules for a method set then
         * apply to it exactly as they apply to the body -- including the one that matters here:
         * an operator name may be defined once per **right-operand type** (`isOverloadableOp`),
         * which is how `io::istream` carries `>>` for `i64`, `slice<u8>`, `u8` and now `string`.
         * A second copy of those rules in this pass rejected the legitimate overload with
         * "already has a method named `>>`" (found by attaching `>>` to `io::istream`) -- two
         * copies of a rule drift, and the stricter copy wins silently. The single authority is
         * `checkDeclarations` below, which runs after types are resolved (it needs `ttEquals` on
         * the operand types, which is only meaningful then). */
        planSetImplTarget(im, t); /* a marker trait can have no methods */
        for (size_t j = 0; j < im->traitArgs.len; ++j) {
            Type **arg = vecAt(&im->traitArgs, j);
            *arg = ttResolve(tt, im->ctx ? im->ctx : ctx, *arg, im->line, &im->typeParams);
        }
        for (size_t j = 0; j < im->methods.len; j++) {
            FuncDef *mth = *(FuncDef **)vecAt(&im->methods, j);
            mth->owner = sd;
            if (mth->displaysOwner) {
                const TypeDef *td = t->scalarBase ? t->edef : sd->derived;
                if (!td || ttDisplayMethod(t) || !sameModule(td->modName, im->modName) || im->isExt) {
                    ctxErrorAt(im->ctx ? im->ctx : ctx, mth->line, mth->nameSpan, NULL,
                               "@display requires one method in the defining module of a derived type");
                    continue;
                }
            }
            if (mth->fromRepresentation && ckForwardUnary(&c, mth, t)) {
                if (t->scalarBase) *(FuncDef **)vecPush(&prefixOnly) = mth;
                continue;
            }
            if (mth->fromRepresentation && !ckForwardOperator(&c, mth, t)) continue;
            *(FuncDef **)vecPush(&sd->methods) = mth;
        }
    }

    /* A parent's impl may appear after the child's. */
    for (size_t j = 0; j < prefixOnly.len; j++) {
        FuncDef *op = *(FuncDef **)vecAt(&prefixOnly, j);
        Type *t = op->owner->type;
        if (!ckUnarySupported(t, op->name))
            ctxErrorAt(op->ctx ? op->ctx : ctx, op->line, op->nameSpan,
                       "The parent must provide this operator and the result must stay in the declared domain.",
                       "cannot derive unary %s for %s", op->name, typeStr(&c, t));
    }
    tt->curModName = NULL;
    if (!ckBindTypeSets(&c)) return finishChecker(&c, false);
    if (!ttBindAliases(tt, ctx)) return finishChecker(&c, false);
    if (tt->apply) ckCollectSignatures(&c);
    /* First pass: resolve the type names in every signature and field. */
    /* Enum payload types are resolved here as well (`| circle(f64) | rect(f64, f64)`). */
    ctPhase("ckB0", tB0); tB1 = ctNow();
    if (tt->hasValueDomains) ckValueDomains(&c);
    for (size_t i = 0; i < m->types.len; i++) {
        TypeDef *td = *(TypeDef **)vecAt(&m->types, i);
        tt->curModName = td->modName;
        if (td->aliasParent) {
            /* The classifier needed just the head. Check even arguments
             * discarded by a transparent alias before accepting the parent. */
            Ctx *owner = td->ctx ? td->ctx : ctx;
            Type *parent = ttResolve(tt, owner, td->aliasParent, td->line, &td->typeParams);
            if (!ttIsError(parent) && !ttEquals(parent, td->type->scalarParent))
                ctxErrorAt(owner, td->line, td->nameSpan, NULL, "inconsistent scalar parent for `%s`", DN(td));
        }
        for (size_t j = 0; j < td->variants.len; j++) {
            Variant *v = *(Variant **)vecAt(&td->variants, j);
            for (size_t k = 0; k < v->types.len; k++)
                *(Type **)vecAt(&v->types, k) =
                    ttResolve(tt, ctx, *(Type **)vecAt(&v->types, k), v->line, &td->typeParams);
        }
    }
    ctPhase("ckB1", tB1); tB2 = ctNow();
    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        tt->curModName = sd->modName;
        for (size_t j = 0; j < sd->fields.len; j++) {
            FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, j);
            fd->type = ttResolve(tt, ctx, fd->type, fd->line, &sd->typeParams);
            if (sd->derived && (fd->type->kind == TY_VOID || fd->type->kind == TY_NEVER ||
                isProtoType(fd->type, "coroutine", 1) || isProtoType(fd->type, "coroutine", 2))) {
                ctxErrorAt(sd->ctx ? sd->ctx : ctx, sd->derived->line, sd->derived->nameSpan,
                           "Use a concrete value with a transferable representation.",
                           "cannot derive '%s' from this representation", DN(sd));
            }
            /* A `task<T>` field would hold a handle after its nursery is gone; a `chan<X>`
             * field is allowed (a handle may be stored) but its element type still has to be
             * sendable. */
            ckValidateThreadType(&c, fd->type, fd->line);
        }
    }
    /* Methods can reach dependent fields of a later record through self. */
    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        tt->curModName = sd->modName;
        for (size_t j = 0; j < sd->methods.len; j++)
            resolveSignature(&c, *(FuncDef **)vecAt(&sd->methods, j));
    }
    if (!ctx->hasError && !ttFiniteDeclarations(tt, ctx, m)) return finishChecker(&c, false);
    /* @frozen promises the layout even if the type is never passed to an
     * extern in this program. Check after resolving all forward references. */
    if (tt->tuples.len && !ctx->hasError) {
        for (size_t i = 0; i < m->structs.len; ++i) {
            StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
            if (sd->frozen && tupleAbiError(tt, sd->ctx ? sd->ctx : ctx, sd->type,
                                            sd->line, sd->nameSpan, DN(sd)))
                return finishChecker(&c, false);
        }
    }
    ctPhase("ckB2", tB2); tB3 = ctNow();
    for (size_t i = 0; i < m->funcs.len; i++)
        resolveSignature(&c, *(FuncDef **)vecAt(&m->funcs, i));
    tt->curModName = NULL;

    /* `@export`: the function is called **from C**, so C has to be able to write its signature down.
     * The predicate is the one `extern!` obeys (`ttCrossesC`), asked in the other direction -- one
     * spelling and two callers, which is what keeps the two halves of the boundary from drifting.
     * One more thing can break the promise (a hidden arena/zone parameter) and is refused by MIR validation,
     * where that transitive closure is final. */
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f || !f->isExport) continue;
        /* Imported exports are visible to C even without an extC call site. */
        const char *en = cBodyBaseName(f);
        const char *file = f->srcPath ? f->srcPath : ctx->path;
        Ctx *source = f->ctx ? f->ctx : ctx;
        if (cIdentIsKeyword(en))
            ctxErrorAt(source, f->line, f->nameSpan,
                     arenaPrintf(arena, "%s:%d: Choose another name. C callers use the exported name verbatim.",
                                 file, f->line),
                     "`@export` on `%s`: that name is a C keyword", en);
        for (size_t j = 0; j < i; j++) {
            FuncDef *o = *(FuncDef **)vecAt(&m->funcs, j);
            if (!o || !o->isExport || strcmp(cBodyBaseName(o), en)) continue;
            ctxErrorAt(source, f->line, f->nameSpan,
                     arenaPrintf(arena, "%s:%d and %s:%d export the same C symbol. Module prefixes"
                                 " are removed, so the functions need distinct names.",
                                 o->srcPath ? o->srcPath : ctx->path, o->line, file, f->line),
                     "`@export` name `%s` is already taken by another exported function", en);
            break;
        }

        for (size_t j = 0; j < f->params.len; j++) {
            Param *p = *(Param **)vecAt(&f->params, j);
            if (ttCrossesC(tt, source, p->type, false)) continue;
            if (tupleAbiError(tt, source, p->type, p->line, p->nameSpan, p->name)) continue;
            ctxErrorAt(source, p->line ? p->line : f->line, p->nameSpan,
                     "A function C calls must take what C can pass: one machine word per parameter"
                     " -- a scalar, a pointer, a function pointer, or a `@frozen` struct. A"
                     " `slice<T>` is two C parameters, so it cannot be one.",
                     "`@export` parameter %zu has type `%s`, which C cannot pass",
                     j + 1, typeStr(&c, p->type));
        }
        Type *rt = f->ret ? f->ret : ttVoid(tt);
        if (!ttCrossesC(tt, source, rt, true) &&
            !tupleAbiError(tt, source, rt, f->line, f->nameSpan, "return"))
            ctxErrorAt(source, f->line, f->nameSpan,
                     "A function C calls must return what C can return: `void`, one machine word, or"
                     " a `@frozen` struct.",
                     "`@export` returns `%s`, which C cannot return", typeStr(&c, rt));
    }

    /* Trait method signatures are resolved here for the same reason struct methods are: the
     * conformance check compares resolved types on both sides. `Self` resolves because the
     * parser gave every signature that type parameter (see parseTrait) -- which is the whole
     * implementation of "`Self` is an implicit type parameter". */
    ctPhase("ckB3", tB3); tB4 = ctNow();
    for (size_t i = 0; i < m->traits.len; i++) {
        TraitDef *td = *(TraitDef **)vecAt(&m->traits, i);
        for (size_t j = 0; j < td->methods.len; j++)
            resolveSignature(&c, *(FuncDef **)vecAt(&td->methods, j));
    }


    ckIndexFunctions(&c);
    checkGlobals(&c);
    tt->curModName = NULL;
    ckIndexFunctions(&c); /* global initializers may have instantiated functions */
    checkDeclarations(&c);

    ctPhase("ckB4", tB4); tB5 = ctNow();
    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        for (size_t j = 0; j < sd->methods.len; j++)
            checkMethodShape(&c, *(FuncDef **)vecAt(&sd->methods, j));
    }
    ctPhase("ckB5", tB5); tB6 = ctNow();
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *fx = *(FuncDef **)vecAt(&m->funcs, i);
        if (planTemplate(fx)) continue;      /* an instance is not checked separately */
        checkMethodShape(&c, fx);
    }

    /* Second pass: check function bodies. */
    c.phase = PHASE_BODIES;   /* from here on scopes exist (the phase contract) */
    ctPhase("ckB6", tB6); tB7 = ctNow();
    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        for (size_t j = 0; j < sd->methods.len; j++) {
            FuncDef *mth = *(FuncDef **)vecAt(&sd->methods, j);
            tt->curModName = mth->modName;
            if (mth->stagedBody) {
                if (mth->typeParams.len) {
                    if (funcIsMethod(mth)) continue;
                    ckError(&c, mth->line, NULL, "staged methods use the receiver's type parameters");
                    continue;
                }
                if (sd->typeParams.len || !ckExpandBody(&c, mth)) continue;
            }
            checkFunc(&c, mth, NULL);
        }
    }
    ctPhase("ckB7", tB7); tB8 = ctNow();
    for (size_t i = 0; i < m->funcs.len; i++) {
        /* `m->funcs` grows during this loop (instance materialisation pushes to it), so the base
         * pointer is still taken through vecAt every time -- only the next function is prefetched. */
        if (i + 4 < m->funcs.len) __builtin_prefetch(*(FuncDef **)vecAt(&m->funcs, i + 4), 0, 0);
        FuncDef *fx = *(FuncDef **)vecAt(&m->funcs, i);
        if (fx->stagedBody) {
            if (fx->typeParams.len || ttArgsHaveParam(&fx->targs)) continue;
            tt->curModName = fx->modName;
            checkStagedFunction(&c, fx);
            continue;
        } else if (planTemplate(fx)) continue; /* the ordinary template is shared */
        /* A block task has no signature yet: its parameters are the names its block captures,
         * and those are only known once the body holding the `spawn { ... }` is checked. The
         * second pass below checks it, after that fill-in. */
        if (fx->isNurseryBlock) continue;
        tt->curModName = fx->modName;
        checkFunc(&c, fx, NULL);
    }

    /* Block tasks. A block's parameters are the names its body captures, and those are only
     * known once the body that holds its `spawn { ... }` site has been checked -- so which block
     * is ready first is not a matter of parse order (a block nested in another one becomes ready
     * only after the outer body is checked). Sweep until nothing new becomes ready; each block is
     * checked once. One that never becomes ready belongs to a body that failed before reaching
     * its spawn site, and checking it would only repeat that diagnostic. */
    Vec blkDone;
    vecInit(&blkDone, c.arena, sizeof(FuncDef *));
    bool grew = true;
    while (grew) {
        grew = false;
        for (size_t i = 0; i < m->funcs.len; i++) {
            FuncDef *fx = *(FuncDef **)vecAt(&m->funcs, i);
            if (!fx->isNurseryBlock || !planTaskBlockLowered(fx)) continue;
            bool seen = false;
            for (size_t k = 0; k < blkDone.len; k++)
                if (*(FuncDef **)vecAt(&blkDone, k) == fx) { seen = true; break; }
            if (seen) continue;
            *(FuncDef **)vecPush(&blkDone) = fx;
            tt->curModName = fx->modName;
            checkFunc(&c, fx, NULL);
            grew = true;
            break;      /* the check may have readied more blocks: start the sweep again */
        }
    }

    tt->curModName = NULL;

    /* This batch has to run **before** the requirement batches below.
     *
     * It repoints the call sites of a provisional instance at a concrete one (`less_T` ->
     * `less_i64`), while the batches below (operators / protocol methods / result types /
     * reference rules) only ever look at concrete instances. The other order let the concrete
     * instance this batch had just created miss its own re-check: it was built, but nobody
     * asked whether `T` really has `hash()`, so the missing check travelled all the way to code
     * generation, which can only emit a `0` for a call it cannot resolve.
     *
     * Three steps per site: substitute the type arguments, intern (or create) that instance,
     * and point the call expression's `func` at it. Instances are interned (`funcInstance`), so
     * one argument combination has exactly one instance. */
    /* Re-resolve each deferred call site into a concrete instance under the
     * substitution of the enclosing instance.
     *
     * `params` / `targs` are the enclosing instance's type parameters and type arguments
     * (and `c.substParams` / `c.substArgs` are set to that same pair). Three steps per
     * site: substitute the type arguments, intern (or create) that concrete instance,
     * then point the call expression's `func` at it. Static instances are interned
     * (`funcInstance` de-duplicates), so one argument combination has exactly one
     * instance. */
    size_t checkedFunctions = m->funcs.len;
    c.phase = PHASE_POST;    /* **no scopes** after this: only tables and the identity recorded on nodes and symbols */
    ctPhase("ckB8", tB8);   /* after the last of the eight: the rest of checkModule */
    /* **To a fixpoint**, not in a single pass.
     *
     * One round is, in order: register the per-instance @drop hooks, close the per-instance
     * method-use set, then resolve the deferred call sites of the bodies that will be emitted.
     * The order matters both ways. The closure has to see the drop hooks (the hook body is a
     * root, and the private helper it calls is reached from no other site). Resolution marks new
     * things used and can create new instances whose bodies need another closure round, so the
     * three steps repeat until none of the three tables grows.
     *
     * The resolution is **gated on the same predicate code generation uses to decide whether a
     * method body is emitted for that instance** (instBodyEmitted: planInstUsed, or a dyn table
     * naming it). Without that gate one method calling a generic function made *every* instance
     * of its struct create that function's instance -- vector<T>::sort calling seq::sort gave
     * every program holding a vector<X> a seq$sort_X, and the replayed operator check then
     * demanded X: < for a call the program never makes.
     *
     * The loop is also the reason the inner resolve pass runs to a fixpoint: resolving one call
     * site can *create* the callee's instance (funcInstance interns on demand), and that new
     * instance has deferred call sites of its own. One pass left the inner ones dangling: fn f<T>
     * / fn g<T> { f(x) } / fn m<T> { g(x) } **declared in that order** generated a call to f_T
     * that was never emitted, so the C did not compile -- while the same program with the
     * declarations reversed compiled, which is what made this look like a declaration-order
     * oddity instead of a missing round. resolveDeferredCall is idempotent (interning the same
     * argument combination gives the same instance), so repeating the pass is free. The bound is
     * high enough that a real program never reaches it (each round strictly grows a table).
     */
    for (int round = 0; round < 64; round++) {
        size_t usesSeen = planInstUseCount();
        size_t instsSeen = c.funcInsts.len, tinstsSeen = tt->instances.len;

        /* Every instance of a type with a @drop hook needs that hook's body: the instance body
         * calls it by the **instance** name, so the template alone leaves the C with an undeclared
         * function. A var that declares such a value registers the instance through its own
         * statement, but a value that only ever appears as a temporary, such as
         * take(buf<i64>::withCap(4)), has no such site, so the registration is done here for
         * every instance. */
        for (size_t i = 0; i < tt->instances.len; i++) {
            Type *inst = *(Type **)vecAt(&tt->instances, i);
            if (!inst || !inst->sdef || !inst->sdef->releaseMethod) continue;
            if (ttArgsHaveParam(&inst->targs)) continue;
            planSetInstUsed(inst->sdef->releaseMethod, inst->name);
        }

        /* Per-instance method-use closure: a method body is emitted for one type instance only
         * when that instance really used it. A body that is emitted calls other methods of the
         * **same** generic struct -- vector<T>::push calls grow -- and those calls were resolved
         * on the template, so they carry no instance. Close the set here: for every used
         * (method, instance) pair, mark the callees of its body that belong to the same struct,
         * until it stops growing. Monotone, so it terminates. */
        for (;;) {
            size_t before = planInstUseCount();
            for (size_t j = 0; j < tt->instances.len; j++) {
                Type *inst = *(Type **)vecAt(&tt->instances, j);
                if (!inst || inst->kind != TY_GENERIC || !inst->sdef) continue;
                if (ttArgsHaveParam(&inst->targs)) continue;
                for (size_t k = 0; k < inst->sdef->methods.len; k++) {
                    FuncDef *md = *(FuncDef **)vecAt(&inst->sdef->methods, k);
                    if (!md || !md->body || !planUsed(md)) continue;
                    if (!planInstUsed(md, inst->name)) continue;
                    instUseClosure(&c, md->body, &inst->sdef->typeParams, &inst->targs);
                }
            }
            /* The instance body of a free generic function: it mentions associated calls such as
             * ndview<T>::rowMajor(...), and the receiver type is substituted with the instance's
             * type arguments the same way. */
            for (size_t j = 0; j < c.funcInsts.len; j++) {
                FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
                FuncDef *tmpl = fi ? planTemplate(fi) : NULL;
                if (!fi || !tmpl || !planUsed(tmpl) || !fi->body) continue;
                if (ttArgsHaveParam(&fi->targs)) continue;
                instUseClosure(&c, fi->body, &tmpl->typeParams, &fi->targs);
            }
            if (planInstUseCount() == before) break;   /* fixpoint: the count only grows, so it stops */
        }

        /* The deferred call sites themselves. Three steps per site: substitute the type
         * arguments, intern (or create) that concrete instance, and point the call expression's
         * func at it; instances are interned (funcInstance), so one argument combination has
         * exactly one instance. */
        for (size_t i = 0; i < c.callChecks.len; i++) {
            CallCheck *cc = *(CallCheck **)vecAt(&c.callChecks, i);
            if (!cc->node || !cc->tmpl) continue;
            /* (1) The enclosing body is a free-function instance. */
            for (size_t j = 0; j < c.funcInsts.len; j++) {
                FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
                if (planTemplate(fi) != cc->func) continue;   /* not a call in this template body */
                resolveDeferredCall(&c, cc, fi, NULL, &planTemplate(fi)->typeParams, &fi->targs);
            }
            /* (2) The enclosing body is a type instance (a generic call inside a method);
             * owner is the struct or enum definition. */
            StructDef *owner = cc->func ? cc->func->owner : NULL;
            if (!owner) continue;
            for (size_t j = 0; j < tt->instances.len; j++) {
                Type *inst = *(Type **)vecAt(&tt->instances, j);
                if (inst->sdef != owner) continue;
                /* The enclosing body is a **type** instance: the same method body is shared by
                 * every instance of that struct, so the answer is keyed on the type instance
                 * (planEnterInst on the code generation side). Only the instances that really
                 * emit this method body need it; see the gate comment above. */
                if (cc->func && !instBodyEmitted(cc->func, inst->name)) continue;
                resolveDeferredCall(&c, cc, NULL, inst, &owner->typeParams, &inst->targs);
            }
        }

        /* A generic caller can supply its final arguments only after
         * substitution. Check each newly concrete staged body once and let
         * the next round see its calls, too. No partially checked instance
         * may enter the ordinary closure. */
        checkMethodInstances(&c);
        if (checkedFunctions < m->funcs.len) {
            c.phase = PHASE_BODIES;
            while (checkedFunctions < m->funcs.len) {
                FuncDef *next = *(FuncDef **)vecAt(&m->funcs, checkedFunctions++);
                if (!next->stagedBody || next->typeParams.len || ttArgsHaveParam(&next->targs)) continue;
                tt->curModName = next->modName;
                checkStagedFunction(&c, next);
            }
            tt->curModName = NULL;
            c.phase = PHASE_POST;
        }

        if (planInstUseCount() == usesSeen && c.funcInsts.len == instsSeen &&
            tt->instances.len == tinstsSeen)
            break;   /* fixpoint: nothing grew, so nothing is left to do */
    }

    /* Recheck each deferred operator for each concrete instance. The diagnostic
     * must name the instance that required the operation. */
    for (size_t i = 0; i < c.opChecks.len; i++) {
        OpCheck *ec = *(OpCheck **)vecAt(&c.opChecks, i);
        /* The function holding the operator is never called, so none of its instances can
         * run and the per-instance recheck is unnecessary. This also spares the user from
         * having to define the operator for a type that is never used with it. */
        if (ec->func && !planUsed(ec->func)) continue;
        /* (1) Type instances (an operator used on a method's `T`). A free function has no
         * owner, so it has no type instances; it is covered by (2).
         *
         * The two branches are separate on purpose: a `goto done` when `ec->owner` is NULL
         * would skip (2) as well, leaving every `T: ==` inside a free generic function to
         * code generation, whose message happens to be word for word the same -- and which
         * cannot see the `%`-on-float case at all. So the loop boundary is written out here. */
        if (ec->owner) {
            for (size_t j = 0; j < tt->instances.len; j++) {
                Type *inst = *(Type **)vecAt(&tt->instances, j);
                if (inst->sdef != ec->owner) continue;
                if (ttArgsHaveParam(&inst->targs)) continue;
                /* Only instances that really used this method: a shared body must not
                 * force every element type of the container to define the operator. */
                if (ec->func && !planInstUsed(ec->func, inst->name)) continue;
                runOpCheck(&c, ec, &ec->owner->typeParams, &inst->targs, inst->name);
            }
        }
        /* (2) Free-function instances: an operator used on `T` inside `fn f<T>`. */
        for (size_t j = 0; j < c.funcInsts.len; j++) {
            FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
            if (ec->func != planTemplate(fi)) continue;
            if (ttArgsHaveParam(&fi->targs)) continue;
            runOpCheck(&c, ec, &planTemplate(fi)->typeParams, &fi->targs, planInstName(fi));
        }
        if (replayInLambdaInstances(&c, tt, ec->func, replayOpRecord, ec)) continue;
    }

    /* Deferred method calls on a type parameter: the same shape as the operator batch
     * above -- replayed once per concrete instance, with the instance named in the message.
     *
     * This is what makes a generic container able to do anything with its elements at all:
     * `hashMap<K, V>` hashes a `K`, which means calling `hash()` on a value whose type is a type
     * parameter. On the template there is no such method to find, so the call is recorded and
     * the instance decides. */
    for (size_t i = 0; i < c.methodChecks.len; i++) {
        MethodCheck *mc = *(MethodCheck **)vecAt(&c.methodChecks, i);
        /* A template that is never called has no instances, so nothing can be wrong yet. */
        if (mc->func && !planUsed(mc->func)) continue;
        /* (1) Type instances: a method call inside a generic type's method, where `T` comes
         * from the type arguments of the struct that owns it. */
        if (mc->owner) {
            for (size_t j = 0; j < tt->instances.len; j++) {
                Type *inst = *(Type **)vecAt(&tt->instances, j);
                if (inst->sdef != mc->owner) continue;
                if (ttArgsHaveParam(&inst->targs)) continue;
                if (mc->func && !planInstUsed(mc->func, inst->name)) continue;
                runMethodCheck(&c, mc, &mc->owner->typeParams, &inst->targs, inst->name);
            }
        }
        /* (2) Free-function instances: a method call on `T` inside `fn f<T>`. */
        for (size_t j = 0; j < c.funcInsts.len; j++) {
            FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
            if (mc->func != planTemplate(fi)) continue;
            if (ttArgsHaveParam(&fi->targs)) continue;
            runMethodCheck(&c, mc, &planTemplate(fi)->typeParams, &fi->targs, planInstName(fi));
        }
        if (replayInLambdaInstances(&c, tt, mc->func, replayMethodRecord, mc)) continue;
    }

    for (size_t j = 0; j < c.funcInsts.len; j++) {
        FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
        FuncDef *tmpl = planTemplate(fi);
        if (!fi || !tmpl || !planIsCoro(tmpl) || planCoroFrameType(fi)) continue;
        if (ttArgsHaveParam(&fi->targs)) continue;
        planSetIsCoro(fi, true);
        if (planYieldType(tmpl))
            planSetYieldType(fi, ttSubstitute(c.tt, planYieldType(tmpl),
                                              &tmpl->typeParams, &fi->targs));
        coroSetup(&c, fi);
        /* A local declaration's type inside a generic body is substituted only while the body is
         * **emitted** -- which happens after code generation has built its unit list and emitted the
         * struct definitions. A type instance that appears **only** as a local's type was therefore
         * never interned in time and its C struct was never emitted: `unknown type name 'pair_i64'`
         * on a local inside `mk<i64>`. Substituting the annotation here interns
         * it (`ttGeneric`), early enough for the unit list to see it. It is the same kind of fix as
         * the `coroSetup` re-run above: the instance existed, it just appeared too late. */
        coroFrameLay(&c, fi);
    }

    /* Every generic function **instance**: intern the type instances its body declares as local
     * types. The loop above is coroutine-only (it skips instances that already have a frame), and the
     * substitution that would normally intern such a type happens during **body emission** -- after
     * code generation built its unit list and emitted the struct definitions, so the struct never
     * appeared (`unknown type name 'pair_i64'`). */
    for (size_t j = 0; j < c.funcInsts.len; j++) {
        FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
        if (fi && planTemplate(fi)) internLocalTypes(&c, fi);
    }

    /* Deferred uses of such a call's result: same two branches, but the question is now
     * whether the instance's real return type fits the type the use site expected. */
    for (size_t i = 0; i < c.deferredUses.len; i++) {
        DeferredUse *du = *(DeferredUse **)vecAt(&c.deferredUses, i);
        if (du->func && !planUsed(du->func)) continue;
        if (du->owner) {
            for (size_t j = 0; j < tt->instances.len; j++) {
                Type *inst = *(Type **)vecAt(&tt->instances, j);
                if (inst->sdef != du->owner) continue;
                if (ttArgsHaveParam(&inst->targs)) continue;
                if (du->func && !planInstUsed(du->func, inst->name)) continue;
                runDeferredUse(&c, du, &du->owner->typeParams, &inst->targs, inst->name);
            }
        }
        for (size_t j = 0; j < c.funcInsts.len; j++) {
            FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
            if (du->func != planTemplate(fi)) continue;
            if (ttArgsHaveParam(&fi->targs)) continue;
            runDeferredUse(&c, du, &planTemplate(fi)->typeParams, &fi->targs, planInstName(fi));
        }
        if (replayInLambdaInstances(&c, tt, du->func, replayDeferredRecord, du)) continue;
    }


    /* Materialise every concrete instance's field types.
     *
     * A generic struct that holds another generic instance (`vals: pool<V>`) declares that field
     * with a parameter, so checking the template interns nothing: `pool<V>` is not concrete, and
     * correctly so. The concrete `pool<i32>` only comes into being when the field type is
     * substituted with the instance's arguments. Leaving that to code generation is too late: it
     * snapshots the instance table first, so the mangled call is emitted while the callee's
     * functions are not, and the C compiler reports
     * `implicit declaration of function 'pool$pool_i32_withCap'`.
     *
     * Substituting here is what interns it in time. It is also required for plain correctness:
     * the C struct emitted for `hashMap_i64Key_i32` has a `pool_i32` field, so that typedef has to
     * exist whether or not some other path noticed. The loop walks the table as it grows, so a
     * nested instance's own fields are materialised in turn. */
    for (size_t i = 0; i < tt->instances.len; i++) {
        Type *inst = *(Type **)vecAt(&tt->instances, i);
        if (!inst->sdef) continue;
        /* A generic frozen record may acquire a tuple only after substitution. */
        StructDef *sd = inst->sdef;
        if (sd->frozen && tupleAbiError(tt, sd->ctx ? sd->ctx : ctx, inst,
                                        sd->line, sd->nameSpan, DN(sd)))
            return finishChecker(&c, false);
        for (size_t j = 0; j < inst->sdef->fields.len; j++) {
            FieldDef *fd = *(FieldDef **)vecAt(&inst->sdef->fields, j);
            (void)ttSubstitute(tt, fd->type, &inst->sdef->typeParams, &inst->targs);
        }
    }

    /* ------------------------------------------------- deferred generic rechecks
     *
     * The `==` batch was handled above; this is the reference-rule batch. On the
     * template, a value that mentions `T` was only recorded (`T` is opaque there), and
     * every concrete instance is now re-run with its substitution in place.
     *
     * Why it has to be done this way: `typeContainsRef(T)` can only answer false for an
     * opaque `T`, so `targetDepth` / `exprBorrowed` return early for it --
     *     struct boxT<T> {
     *         v: T
     *         fn stash(self: mut ref boxT<T>, value: T) { self.v = value }
     *     }
     * instantiated as `boxT<slice<u8>>`, that launders a view into a longer-lived object
     * => a dangling reference. The two-line conservative fix ("any `T` may carry a
     * reference") would also reject the textbook `box<T>::set`, which is entirely safe
     * for `T = i64`, so the check has to be done per instance. */
    for (size_t i = 0; i < c.refChecks.len; i++) {
        RefCheck *rc = *(RefCheck **)vecAt(&c.refChecks, i);
        StructDef *owner = rc->func->owner;
        /* Free-function instances need the same recheck: same rule, with `T` coming
         * from the function's own parameter list. */
        for (size_t j = 0; j < c.funcInsts.len; j++) {
            FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, j);
            if (!refCheckApplies(rc, fi)) continue;
            if (ttArgsHaveParam(&fi->targs)) continue;
            c.substParams = &planTemplate(fi)->typeParams;
            c.substArgs   = &fi->targs;
            runRefCheck(&c, rc, planInstName(fi));
        }
        if (replayInLambdaInstances(&c, tt, rc->func, replayRefRecord, rc)) continue;
        /* (2) Type instances, the original path: a method's `T` is fixed by the type
         * arguments of the struct that owns it. */
        if (!owner) continue;                    /* free function: handled by the loop above */
        for (size_t j = 0; j < tt->instances.len; j++) {
            Type *inst = *(Type **)vecAt(&tt->instances, j);
            if (inst->sdef != owner) continue;
            if (ttArgsHaveParam(&inst->targs)) continue;

            c.substParams = &owner->typeParams;
            c.substArgs   = &inst->targs;
            runRefCheck(&c, rc, inst->name);
        }
    }

    /* ----------------------------- effect summaries, recomputed per instance
     *
     * On the template `T` is opaque, so the `carrier` test needs `mentionsParam`:
     * "anything mentioning `T` counts as carrying a reference". That charges the `Cont`
     * bit to instances such as `vector<i32>` that carry no reference at all -- a loss
     * of precision, not a wrong answer.
     *
     * Here the summary is recomputed inside each instance's substitution context
     * (`c.substParams` / `c.substArgs` set). The `carrier` line goes through
     * `tsub(c, e->type)`, so `carrier` is false when `T = i32` and that bit stays clear,
     * while `T = slice<u8>` still sets it. Safety rests on the latter case.
     *
     * The `mentionsParam` clause cannot be deleted in place of this recompute: without it,
     * `generic borrowed store case` goes from rejected to
     * accepted, with a real dangling reference. That clause plugs a hole; it is not
     * redundant conservatism.
     *
     * The summary must be cleared before recomputing. `*in = *tmpl` is a shallow copy, so
     * an instance starts out holding the template's summary, and `callees` is copied from
     * the template as well (`collectEffects` does not reset a non-NULL `callees`).
     * Without the clear, the leaf count doubles and `effState` still claims to be
     * finished, so the transitive closure reads the template's stale bookkeeping. */
    for (size_t i = 0; i < c.funcInsts.len; i++) {
        FuncDef *fi = *(FuncDef **)vecAt(&c.funcInsts, i);
        if (!fi || !fi->body || fi->isExtern) continue;
        c.substParams = &planTemplate(fi)->typeParams;
        c.substArgs   = &fi->targs;
        anSetAddrMask(fi, 0);
        anSetContMask(fi, 0);
        anSetOtherMask(fi, 0);
        anSetHomeAddrMask(fi, 0);
        anSetHomeContMask(fi, 0);
        anSetAddrFromLocal(fi, false);
        anSetFreshCount(fi, 0);
        anSetEffState(fi, EFF_NONE);  anSetEffComplete(fi, false);  anSetEffUnknown(fi, false);
        vecInit(&fi->callees, c.arena, sizeof(FuncDef *));
        collectEffects(&c, fi);
    }
    for (size_t i = 0; i < tt->instances.len; i++) {
        Type *inst = *(Type **)vecAt(&tt->instances, i);
        StructDef *sd = inst->sdef;
        if (!sd || sd->typeParams.len == 0) continue;
        for (size_t k = 0; k < sd->methods.len; k++) {
            FuncDef *f = *(FuncDef **)vecAt(&sd->methods, k);
            if (!f || !f->body || f->isExtern) continue;
            c.substParams = &sd->typeParams;
            c.substArgs   = &inst->targs;
            anSetAddrMask(f, 0);
            anSetContMask(f, 0);
            anSetOtherMask(f, 0);
            anSetHomeAddrMask(f, 0);
            anSetHomeContMask(f, 0);
            anSetAddrFromLocal(f, false);
            anSetFreshCount(f, 0);
            anSetEffState(f, EFF_NONE);  anSetEffComplete(f, false);  anSetEffUnknown(f, false);
            vecInit(&f->callees, c.arena, sizeof(FuncDef *));
            collectEffects(&c, f);
        }
    }
    c.substParams = NULL;
    c.substArgs   = NULL;

    /* The instance recompute just above makes summaries complete that a caller may already have
     * been closed against in an earlier, incomplete state: `hashMapI64::remove` is a method of a
     * *different* type instance than `hashMap::find`, and the instance lists are not in call order,
     * so the facade could have merged the template's incomplete summary and cached "incomplete".
     * Dropping the cached closure makes the next query recompute it from the summaries as they
     * stand now. Masks are only merged upward by a closure, so recomputing cannot lose a bit; it
     * can only keep one that is freshly attributable. */
    {
        Vec all; vecInit(&all, arena, sizeof(FuncDef *));
        for (size_t i = 0; i < m->funcs.len; i++)
            *(FuncDef **)vecPush(&all) = *(FuncDef **)vecAt(&m->funcs, i);
        for (size_t i = 0; i < m->structs.len; i++) {
            StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
            if (!sd) continue;
            for (size_t k = 0; k < sd->methods.len; k++)
                *(FuncDef **)vecPush(&all) = *(FuncDef **)vecAt(&sd->methods, k);
        }
        for (size_t i = 0; i < all.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&all, i);
            if (!f || !f->body || f->isExtern) continue;
            /* Drop the cached closure only; the raw summary is still valid, so the next query
             * closes the call graph again instead of starting from "nothing collected". */
            anSetEffState(f, EFF_RAW);
            anSetEffComplete(f, false);
        }
    }

    /* `@inline` is a requirement, not a hint, so a request that cannot be honoured has to
     * be refused here -- before code generation, and at the line the request was written on.
     *
     * The generated C asks for inlining with `always_inline`; a function on a call-graph cycle
     * cannot be inlined, and the C compiler then fails with "inlining failed in call to
     * 'always_inline'" pointing into the generated file, which is no place to explain anything.
     * The call graph is complete by now: `collectEffects` has just filled in `callees` for every
     * function and instance.
     *
     * What is asked is "does a call chain lead from `f` back to `f`", once per annotated function
     * over the shared graph. It is deliberately not "does `f` reach some recursive function": a
     * function that calls a recursive function is itself perfectly inlinable, and the recursive
     * callee is refused on its own annotation. Bounded depth is no substitute either -- a deep
     * acyclic chain is legal, and guessing "cycle" from hop count refuses it. */
    {
        Vec inl; vecInit(&inl, arena, sizeof(FuncDef *));
        Vec work; vecInit(&work, arena, sizeof(FuncDef *));
        Vec seen; vecInit(&seen, arena, sizeof(FuncDef *));
        for (size_t i = 0; i < m->funcs.len; i++)
            *(FuncDef **)vecPush(&inl) = *(FuncDef **)vecAt(&m->funcs, i);
        for (size_t i = 0; i < m->structs.len; i++) {
            StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
            for (size_t j = 0; j < sd->methods.len; j++)
                *(FuncDef **)vecPush(&inl) = *(FuncDef **)vecAt(&sd->methods, j);
        }
        for (size_t i = 0; i < inl.len; i++) {
            FuncDef *f = *(FuncDef **)vecAt(&inl, i);
            if (!f || !f->isInline || !f->body) continue;
            if (!funcReachesItself(f, &work, &seen)) continue;
            Ctx *savedCtx = c.ctx;
            if (f->ctx) c.ctx = f->ctx;
            ckErrorAt(&c, f->line, f->nameSpan,
                    "Inlining is a requirement here, not a hint: the generated C asks the C"
                    " compiler for it, and a function that calls itself cannot be inlined."
                    " Make it a loop, or drop `@inline`.",
                    "`@inline` cannot be honoured: `%s` reaches itself, and a recursive"
                    " function cannot be inlined", f->name ? f->name : "?");
            c.ctx = savedCtx;
        }
    }

    ckCheckTypeInstances(&c);
    reportCheckWork(&c, m);

    return finishChecker(&c, !ctx->hasError);
}

/* ---- the frame of a coroutine -------------------------------
 *
 * Which locals live in the frame? The ones **live across a `yield`**: declared before it and used
 * after it. One walk answers both questions the design needs:
 *
 *   1. rule 2 -- such a local may not carry a reference (a view, a `ref`, a container): its storage
 *      is either the C stack of this very call, which is gone the moment the coroutine yields, or an
 *      arena that dies before the task does. The rejection message carries the two fixes.
 *   2. the frame layout codegen needs (slice B): those locals by value, plus `pc`, the return slot,
 *      and the zone id when the body can create a pool.
 *
 * The walk is the authoritative one (`astWalkStmtChildren` / `astWalkExprChildren`), so a new kind
 * cannot be forgotten here, and its pre-order visit order is what "before" and "after" mean.
 *
 * **Loop-back edges** make "after" more than source order: a use that sits inside a loop which also
 * encloses the `yield` can run again *after* the resume, even when the textual use comes first --
 * `while c { use(a)  yield x }` uses `a` again on the next iteration. So a local counts as live
 * across when the use and the yield **share an enclosing loop** (the loop chain is recorded per node;
 * deeper than the chain array means "assume shared", which is the conservative direction). Getting
 * this wrong the other way would let a dangling view through silently, which is exactly what these
 * rounds exist to prevent.
 */
#define CORO_CHAIN_MAX 8
typedef struct {
    const char *cname;
    int         index;
    int         chain[CORO_CHAIN_MAX];      /* the enclosing loop ids, outermost first */
    int         nchain;
} CoroUse;
typedef struct {
    const char *cname;
    Type       *type;
    Expr       *init;
    int         index;
    /* A `global` declaration's storage is not in any frame, so it must **not** go into the
     * frame: its C form is a block-scope `static` that already lives to the end of the process.
     * Putting it in the frame would make every resume read and write a frame field instead. */
    /* The statement itself, so the layout pass can **read** the syntax facts it needs
     * (`st->u.var.isGlobal`) and the plan results (`planVarInitOutOfFrame(st)`) instead of
     * copying them into this descriptor -- one source of truth, and no field name that the
     * AST-freeze scan has to tell apart from an AST node member. */
    const Stmt *st;
} CoroDecl;
typedef struct {
    int index;
    int line;
    int chain[CORO_CHAIN_MAX];
    int nchain;
} CoroYield;
typedef struct {
    AstVisit v;                 /* so the callbacks can share one context */
    int      index;
    int      chain[CORO_CHAIN_MAX];
    int      nchain;
    int      nextLoop;
    Vec      decls;             /* CoroDecl*  */
    Vec      uses;              /* CoroUse*   */
    Vec      yields;            /* CoroYield* */
} CoroScan;

/**
 * @brief Push a loop id onto the current loop chain.
 *
 * When the chain gets too deep, set the sentinel: `coroSharesLoop` then answers "shared".
 *
 * @param s   Scan state.
 * @param id  Loop id.
 */
static void coroPushLoop(CoroScan *s, int id) {
    if (s->nchain < CORO_CHAIN_MAX) s->chain[s->nchain++] = id;
    else s->nchain = CORO_CHAIN_MAX + 1;      /* too deep: `coroSharesLoop` then says yes */
}
/**
 * @brief Pop the top of the current loop chain.
 *
 * @param s  Scan state.
 */
static void coroPopLoop(CoroScan *s) {
    if (s->nchain == CORO_CHAIN_MAX + 1) s->nchain = CORO_CHAIN_MAX;
    else if (s->nchain > 0) s->nchain--;
}
/**
 * @brief Copy the current loop chain.
 *
 * @param s      Scan state.
 * @param chain  Output buffer, at least `CORO_CHAIN_MAX` ints.
 * @param n      Output: how many entries were copied.
 */
static void coroCopyChain(CoroScan *s, int *chain, int *n) {
    *n = s->nchain > CORO_CHAIN_MAX ? CORO_CHAIN_MAX : s->nchain;
    for (int i = 0; i < *n; i++) chain[i] = s->chain[i];
}
/**
 * @brief Do two nodes share an enclosing loop?
 *
 * A chain longer than `CORO_CHAIN_MAX` means "assume shared".
 *
 * @param ac  First node's loop chain.
 * @param an  First chain length.
 * @param bc  Second node's loop chain.
 * @param bn  Second chain length.
 * @return    True when they share a loop id.
 */
static bool coroSharesLoop(const int *ac, int an, const int *bc, int bn) {
    for (int i = 0; i < an; i++)
        for (int j = 0; j < bn; j++)
            if (ac[i] == bc[j]) return true;
    return false;
}

static bool coroScanStmt(void *ctx, Stmt *s);
static bool coroScanExpr(void *ctx, Expr *e);

/**
 * @brief Scan callback: record reads of bindings in an expression along with their loop chains.
 *
 * @param ctx  `CoroScan *`.
 * @param e    Expression.
 * @return     True to continue the traversal.
 */
static bool coroScanExpr(void *ctx, Expr *e) {
    CoroScan *s = (CoroScan *)ctx;
    if (e->kind == EX_IDENT && planCName(e)) {
        CoroUse *u = (CoroUse *)vecPush(&s->uses);   /* by value: never a pointer into the vec */
        u->cname = planCName(e);
        u->index = s->index++;
        coroCopyChain(s, u->chain, &u->nchain);
    } else {
        s->index++;
    }
    AstVisit v = { coroScanExpr, coroScanStmt, ctx };
    return astWalkExprChildren(e, &v);
}

/**
 * @brief Scan callback: record local declarations and `yield` sites, and maintain the loop chain.
 *
 * @param ctx  `CoroScan *`.
 * @param s    Statement.
 * @return     True to continue the traversal.
 */
static bool coroScanStmt(void *ctx, Stmt *s) {
    CoroScan *sc = (CoroScan *)ctx;
    if (s->kind == ST_VAR && planCName(s)) {
        CoroDecl *d = (CoroDecl *)vecPush(&sc->decls);   /* by value */
        d->cname = planCName(s);
        d->type = s->type;
        d->init = s->u.var.init;
        d->st = s;
        d->index = sc->index++;
    } else if (s->kind == ST_YIELD) {
        CoroYield *y = (CoroYield *)vecPush(&sc->yields);
        y->index = sc->index++;
        y->line = s->line;
        coroCopyChain(sc, y->chain, &y->nchain);
    } else {
        sc->index++;
    }
    const bool loop = s->kind == ST_WHILE;
    if (loop) coroPushLoop(sc, sc->nextLoop++);
    AstVisit v = { coroScanExpr, coroScanStmt, ctx };
    bool ok = astWalkStmtChildren(s, &v);
    if (loop) coroPopLoop(sc);
    return ok;
}

/**
 * @brief Does declaration `d` live across yield `y`?
 *
 * @param s  Scan state.
 * @param d  Local declaration.
 * @param y  Yield site.
 * @return   True when used after `y` or sharing a loop with it.
 */
static bool coroLiveAcross(const CoroScan *s, const CoroDecl *d, const CoroYield *y) {
    for (size_t i = 0; i < s->uses.len; i++) {
        const CoroUse *u = (const CoroUse *)vecAt((Vec *)&s->uses, i);
        if (!u->cname || strcmp(u->cname, d->cname) != 0) continue;
        if (u->index > y->index) return true;
        if (u->index > d->index && coroSharesLoop(u->chain, u->nchain, y->chain, y->nchain))
            return true;
    }
    return false;
}

/**
 * @brief Lay out a coroutine's frame and reject what cannot go into it.
 *
 * Runs after the body is checked, when every declaration's type is final. Scan results are stored
 * **by value** in vectors: those vectors grow while being filled, so a pointer to an element would
 * dangle immediately.
 *
 * @param c  Checker.
 * @param f  Coroutine function; returns immediately when it is not a coroutine or has no body.
 */
static void coroFrameLay(Checker *c, FuncDef *f) {
    if (!f || !planIsCoro(f) || !f->body) return;
    CoroScan s;
    memset(&s, 0, sizeof s);
    s.index = 0;
    /* Stored **by value**: these vectors grow while they are being filled, so holding pointers to
     * their elements would leave dangling pointers the moment one of them reallocates. */
    vecInit(&s.decls, c->arena, sizeof(CoroDecl));
    vecInit(&s.uses, c->arena, sizeof(CoroUse));
    vecInit(&s.yields, c->arena, sizeof(CoroYield));
    CoroScan *sp = &s;
    for (size_t i = 0; i < f->body->u.block.stmts.len; i++)
        coroScanStmt(sp, *(Stmt **)vecAt(&f->body->u.block.stmts, i));
    if (s.yields.len == 0) return;                  /* nothing to lay out */

    /* The frame holds the **parameters** too: a resume has no arguments to pass them again, so they
     * are captured at spawn and read back on every step. */
    vecInit(&f->coroFrame, c->arena, sizeof(Param));   /* by value, like the scan above */
    for (size_t i = 0; i < f->params.len; i++) {
        Param *src = *(Param **)vecAt(&f->params, i);
        Param *p = (Param *)vecPush(&f->coroFrame);
        *p = *src;
    }
    for (size_t i = 0; i < s.decls.len; i++) {
        const CoroDecl *d = (const CoroDecl *)vecAt(&s.decls, i);
        bool live = false;
        for (size_t k = 0; k < s.yields.len && !live; k++) {
            const CoroYield *y = (const CoroYield *)vecAt(&s.yields, k);
            if (d->index < y->index && coroLiveAcross(&s, d, y)) { live = true; }
        }
        if (!live) continue;                        /* stays an ordinary C local ✓ */
        if (d->st && d->st->u.var.isGlobal) continue;   /* `global`: storage is already out of frame ✓ */
        /* MIR keeps addressed storage in the activation and proves borrowed
         * inputs against the handle's lifetime at construction. */
        Param *p = (Param *)vecPush(&f->coroFrame);
        p->name = d->cname;
        p->cname = d->cname;
        /* The frame is laid out from the **body's** recorded declarations, and for an instance that
         * body is still the template's -- so a local declared `var b: box<T>` kept the parameter
         * spelling in the frame: the instance's frame had `box_i64 ret` next to `box_T b` and the C
         * said "incompatible types when assigning to type 'box_i64' from type 'box_T'"). Substitute with the instance's arguments here; the template keeps its
         * own spelling, which is what `ttSubstitute` returns unchanged when there is no template. */
        p->type = (planTemplate(f) && f->targs.len)
                    ? ttSubstitute(c->tt, d->type, &planTemplate(f)->typeParams, &f->targs)
                    : d->type;
        p->line = f->body->line;
    }
    /* The frame is a **real type**, with real fields: the units pass scans a struct's fields to
     * find the instances its storage needs, and a `vector<i32>` living in the frame is exactly how a
     * coroutine pulls in that container's helpers. `zone` is always present -- eight bytes, and it
     * keeps the layout independent of the pool fixpoint, which only runs later. */
    {
        StructDef *fsd = planCoroFrameType(f) ? planCoroFrameType(f)->sdef : NULL;
        if (fsd) {
            if (!fsd->fields.arena) vecInit(&fsd->fields, c->arena, sizeof(FieldDef *));
            Type *i64t = ttFromName(c->tt, "i64");
            /* Field order is part of the lowering contract in coroutine.inc. */
            addFrameField(c, fsd, "pc", i64t, f->line);
            addFrameField(c, fsd, "ret", planYieldType(f), f->line);
            addFrameField(c, fsd, "zone", i64t, f->line);
            addFrameField(c, fsd, "task", i64t, f->line);
            Type *proto = planCoroRetProto(f);
            addFrameField(c, fsd, "in", *(Type **)vecAt(&proto->targs, 0), f->line);
            /* The block arenas, one per block level. A step has no C-stack arena array, and a block in
             * a coroutine can span a suspension (`new` ... `yield` ... use), so the arena lives here
             * and the block's release point still reclaims it. `cType` renders the synthesized field
             * type verbatim, so the generated struct says `extc_arena arena1;` and friends. */
            {
                int maxLv = 1 + blkMaxOfBlock(f->body);
                for (int lv = 1; lv <= maxLv; lv++) {
                    Type *at = arenaAllocZero(c->arena, sizeof *at);
                    at->kind = TY_STRUCT;
                    at->name = "extc_arena";
                    addFrameField(c, fsd, arenaPrintf(c->arena, "arena%d", lv), at, f->line);
                }
            }
            /* `yield` bindings recorded while the body was checked: frame locals like any other. */
            for (size_t i = 0; i < c->coroBinds.len; i++) {
                CoroBind *cb = *(CoroBind **)vecAt(&c->coroBinds, i);
                if (cb->fn != f) continue;
                bool dup = false;
                for (size_t k = 0; k < f->coroFrame.len && !dup; k++) {
                    const Param *pp = (const Param *)vecAt(&f->coroFrame, k);
                    dup = pp->name && strcmp(pp->name, cb->name) == 0;
                }
                if (dup) continue;
                Param bp = {0};
                bp.name = bp.cname = cb->name;
                bp.type = cb->type;
                bp.line = cb->line;
                *(Param *)vecPush(&f->coroFrame) = bp;
            }
            for (size_t k = 0; k < f->coroFrame.len; k++) {
                const Param *p = (const Param *)vecAt(&f->coroFrame, k);
                addFrameField(c, fsd, p->name, p->type, f->line);
            }
            if (!fsd->type) fsd->type = planCoroFrameType(f);
        }
    }

    if (dbgOn("EXTC_DBG_CORO")) {
        fprintf(stderr, "[coro] %s: frame = pc, ret%s", f->name,
                planMakesPool(f) ? ", zone" : "");
        for (size_t i = 0; i < f->coroFrame.len; i++) {
            const Param *p = (const Param *)vecAt(&f->coroFrame, i);
            fprintf(stderr, ", %s: %s", p->name, typeStr(c, p->type));
        }
        fprintf(stderr, "   (%zu fields: %zu param%s + %zu live-across-yield local%s)\n",
                f->coroFrame.len, f->params.len, f->params.len == 1 ? "" : "s",
                f->coroFrame.len - f->params.len,
                f->coroFrame.len - f->params.len == 1 ? "" : "s");
    }
}

/** @brief Type selectors use the ordinary checker with separate local scopes. */
void ckCheckSelector(Checker *c, FuncDef *code) {
    const FuncDef *saved = resultsCurrentOwner();
    c->phase = PHASE_BODIES;
    checkFunc(c, code, NULL);
    resultsEnterOwner(saved);
}
