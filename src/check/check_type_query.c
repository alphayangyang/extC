/** @file check_type_query.c
 * @brief Demand-driven type selection with batched native evaluation.
 *
 * A return recipe remains inside this compilation. The runner sees an ordinary
 * function returning a one-based i64 index. Only after verifying that index
 * do we resolve the selected type in the procedure's defining module.
 */
#include "check_internal.h"
#include "plan.h"
#include <string.h>

typedef enum { WAITING, SELECTING, READY, SELECTED, RESOLVING, RESOLVED, FAILED } QueryState;

typedef struct {
    FuncDef *procedure;
    Type *use;
    Vec choices; /* Type* */
    TypeSelection job;
    QueryState state;
    Type *result;
} Request;

typedef struct {
    Checker seed; /* initialized before any body or scope was entered */
    Vec procedures; /* FuncDef* */
    Vec requests; /* Request*, stable through recursive queries */
    Vec *collecting;
    unsigned depth;
} Applications;

/** @brief Look up a real declaration in lexical scope, including module aliases. */
static FuncDef *lookupProcedure(Applications *s, Ctx *ctx, Type *use) {
    for (size_t k = 0; k < s->procedures.len; k++) {
        FuncDef *f = *(FuncDef **)vecAt(&s->procedures, k);
        if (strcmp(f->name, use->name)) continue;
        if ((f->isPrivate && s->seed.tt->curModName != f->modName) ||
            (s->seed.tt->curModName && !f->modName)) break;
        size_t n = f->buildParams.len;
        if (n && ((CtParam *)vecAt(&f->buildParams, n - 1))->pack && use->targs.len >= n - 1) {
            Vec parts;
            vecInit(&parts, s->seed.arena, sizeof(Type *));
            for (size_t k = n - 1; k < use->targs.len; ++k)
                *(Type **)vecPush(&parts) = *(Type **)vecAt(&use->targs, k);
            Type *shape = parts.len ? ttTuple(s->seed.tt, &parts) : ttFromName(s->seed.tt, "unit");
            if (!shape || ttIsError(shape)) {
                ctxError(ctx, use->applicationLine, 1, NULL, "a type pack requires value types");
                return NULL;
            }
            use->targs.len = n - 1;
            *(Type **)vecPush(&use->targs) = shape;
        }
        if (f->typeParams.len != use->targs.len) {
            ctxError(ctx, use->applicationLine, 1, NULL, "type procedure %s expects %zu arguments",
                     FN(f), f->typeParams.len);
            return NULL;
        }
        for (size_t j = 0; j < use->targs.len; j++) {
            Type *arg = *(Type **)vecAt(&use->targs, j);
            int kind = CT_TYPE;
            for (size_t i = 0; i < f->buildParams.len; i++) {
                CtParam *p = vecAt(&f->buildParams, i);
                if (p->formalIndex == j) kind = p->kind;
            }
            if (kind == CT_TYPE ? arg->kind != TY_VALUE :
                (arg->kind == TY_VALUE && ttIs(arg->inner, kind == CT_BOOL ? "bool" : "i64"))) continue;
            ctxError(ctx, use->applicationLine, 1, NULL, "type procedure %s argument %zu requires %s",
                     FN(f), j + 1, kind == CT_TYPE ? "a type" : kind == CT_BOOL ? "bool" : "i64");
            return NULL;
        }
        if (f->bounds && !ckCheckBounds(s->seed.tt, ctx, f->bounds, &f->typeParams,
                                        &use->targs, FN(f), use->applicationLine)) return NULL;
        return f;
    }
    ctxError(ctx, use->applicationLine, 1, NULL, "unknown or inaccessible type procedure %s", use->name);
    return NULL;
}

/** @brief Identical explicit and inferred arguments request a single computation. */
static Request *internRequest(Applications *s, FuncDef *f, Type *use) {
    for (size_t i = 0; i < s->requests.len; i++) {
        Request *r = *(Request **)vecAt(&s->requests, i);
        if (r->procedure != f) continue;
        size_t k = 0;
        for (; k < use->targs.len; k++)
            if (!ttEquals(*(Type **)vecAt(&use->targs, k), *(Type **)vecAt(&r->use->targs, k))) break;
        if (k == use->targs.len) return r;
    }
    Request *r = arenaAllocZero(s->seed.arena, sizeof *r);
    r->procedure = f;
    r->use = use;
    vecInit(&r->choices, s->seed.arena, sizeof(Type *));
    *(Request **)vecPush(&s->requests) = r;
    if (s->collecting) *(Request **)vecPush(s->collecting) = r;
    return r;
}

/** @brief An ordered selector is bound to one concrete lexical owner. */
static Type *selectionOwner(Checker *c, FuncDef *f, Vec *args) {
    for (size_t j = 0; j < f->typeParams.len; j++) {
        if (strcmp(f->fieldOwner, *(const char **)vecAt(&f->typeParams, j))) continue;
        Type *t = *(Type **)vecAt(args, j);
        if (t->sdef && !ttIsViewType(t) && !ttHasParam(t)) return t;
    }
    ckError(c, f->line, NULL, "fields(%s) requires a concrete record type parameter", f->fieldOwner);
    return NULL;
}

/** @brief Apply arguments, erase the type result to an ordinal and use normal
 * name resolution, arithmetic, control flow and definite-return checking. */
static bool checkSelection(Applications *s, Request *r) {
    Checker *c = arenaAlloc(s->seed.arena, sizeof *c);
    *c = s->seed;
    FuncDef *f = r->procedure;
    if (f->ctx) c->ctx = f->ctx;
    Type *result = c->tI64;
    size_t width = 0;
    if (f->fieldOwner) {
        Type *owner = selectionOwner(c, f, &r->use->targs);
        if (!owner) return false;
        width = 1; /* count followed by the visible ordinals */
        if (owner->sdef->derived) {
            ckError(c, f->line, NULL, "derived types have no source fields");
            return false;
        }
        for (size_t i = 0; i < owner->sdef->fields.len; i++) {
            FieldDef *member = *(FieldDef **)vecAt(&owner->sdef->fields, i);
            if (!member->isPrivate || owner->sdef->modName == f->modName) width++;
        }
        result = ttArray(c->tt, (int64_t)width, c->tI64);
    }
    FuncDef *code = astTypeSelector(c->arena, f, &r->use->targs, result);
    const char *saved = c->tt->curModName;
    c->tt->curModName = f->modName;
    r->state = SELECTING;
    if (ckExpandSelection(c, code, f, &r->choices)) {
        /* The selector is closed. Do not export target types as host-side
         * layouts even when a request mentions a very large fixed array. */
        code->targs.len = 0;
        if (f->fieldOwner) code->body = astFieldResult(c->arena, code->body, result);
        if (!f->fieldOwner && !r->choices.len) ckError(c, f->line, NULL, "type procedure %s has no type return", FN(f));
        else ckCheckSelector(c, code);
    }
    c->tt->curModName = saved;
    if (c->ctx->hasError || r->state == FAILED) return false;
    r->state = READY;
    r->job = (TypeSelection){.code = code, .optionCount = width ? width : r->choices.len,
                              .sequence = f->fieldOwner != NULL};
    return true;
}

/** @brief All requests of a group commit together after validating every reply. */
static bool evaluate(Applications *s, Ctx *ctx, Vec *requests) {
    if (!requests->len) return true;
    TypeTable *tt = s->seed.tt;
    Vec batch, active;
    vecInit(&batch, tt->arena, sizeof(TypeSelection));
    vecInit(&active, tt->arena, sizeof(Request *));
    bool ok = !ctx->hasError;
    for (size_t i = 0; ok && i < requests->len; i++) {
        Request *r = *(Request **)vecAt(requests, i);
        if (r->state == WAITING) ok = checkSelection(s, r);
        if (r->state == FAILED) ok = false;
    }
    /* Preparing another request can demand and finish an earlier one. */
    for (size_t i = 0; i < requests->len; i++) {
        Request *r = *(Request **)vecAt(requests, i);
        if (r->state != READY) {
            if (!ok && r->state != RESOLVED) r->state = FAILED;
            continue;
        }
        /* A single, unconditional type return is already fully checked.
         * No effect, branch, or termination decision is left for a runner. */
        FuncDef *proc = r->procedure;
        if (!proc->fieldOwner && r->choices.len == 1 && proc->body->kind == ST_BLOCK &&
            proc->body->u.block.stmts.len == 1 &&
            (*(Stmt **)vecAt(&proc->body->u.block.stmts, 0))->kind == ST_RETURN) {
            r->job.selected = 1;
            r->state = ok ? SELECTED : FAILED;
            continue;
        }
        *(Request **)vecPush(&active) = r;
        *(TypeSelection *)vecPush(&batch) = r->job;
    }
    if (ok && batch.len && !tt->selectTypes) {
        ctxError(ctx, 1, 1, NULL, "type selection requires a native build driver");
        ok = false;
    }
    if (ok && batch.len) ok = tt->selectTypes(tt, ctx, &batch);
    for (size_t i = 0; i < active.len; i++) {
        Request *r = *(Request **)vecAt(&active, i);
        r->state = ok ? SELECTED : FAILED;
        if (ok) r->job = *(TypeSelection *)vecAt(&batch, i);
    }
    return ok;
}

/** @brief Resolve only the winning recipe. Composition re-enters this query
 * with an independent key. Reject a dependency on an unfinished choice. */
static Type *applyProcedure(void *opaque, Ctx *ctx, Type *use) {
    Applications *s = opaque;
    TypeTable *tt = s->seed.tt;
    if (!ctx) ctx = s->seed.ctx;
    if (ctx->hasError) return tt->tError;
    if (use->projection) return ckSignatureProjection(&s->seed, use);
    Type *request = arenaAlloc(s->seed.arena, sizeof *request);
    *request = *use;
    vecInit(&request->targs, s->seed.arena, sizeof(Type *));
    for (size_t i = 0; i < use->targs.len; ++i)
        *(Type **)vecPush(&request->targs) = *(Type **)vecAt(&use->targs, i);
    use = request;
    if (use->spreadTypes && use->targs.len) {
        Type *tail = *(Type **)vecAt(&use->targs, --use->targs.len);
        if (!ttIsTuple(tail) && tail != ttFromName(tt, "unit")) {
            ctxError(ctx, use->applicationLine, 1, NULL, "type expansion requires a tuple shape");
            return tt->tError;
        }
        for (size_t j = 0; j < tail->targs.len; j++)
            *(Type **)vecPush(&use->targs) = *(Type **)vecAt(&tail->targs, j);
        use->spreadTypes = false;
    }
    FuncDef *f = lookupProcedure(s, ctx, use);
    if (!f) return tt->tError;
    if (f->fieldOwner) {
        ctxError(ctx, use->applicationLine, 1, NULL, "a field sequence cannot be used as a type");
        return tt->tError;
    }
    Request *r = internRequest(s, f, use);
    if (r->state == RESOLVED || (r->state == RESOLVING && r->result))
        return r->result; /* only the nominal identity is available while forming */
    if (s->collecting || r->state == FAILED) return tt->tError;
    if (r->state == SELECTING || r->state == RESOLVING || s->depth >= 64) {
        ctxError(ctx, use->applicationLine, 1, NULL, "%s in type procedure %s",
                 s->depth >= 64 ? "excessive type dependency depth" : "cyclic type dependency", FN(f));
        r->state = FAILED;
        return tt->tError;
    }
    s->depth++;
    if (r->state == WAITING || r->state == READY) {
        Vec one;
        vecInit(&one, tt->arena, sizeof(Request *));
        *(Request **)vecPush(&one) = r;
        evaluate(s, ctx, &one);
    }
    if (r->state == SELECTED) {
        r->state = RESOLVING;
        Type *recipe = *(Type **)vecAt(&r->choices, r->job.selected - 1);
        const char *saved = tt->curModName;
        tt->curModName = f->modName;
        Ctx *where = f->ctx ? f->ctx : ctx;
        if (recipe->applicationLine && !strcmp(recipe->name, f->name) &&
            f->body->u.block.stmts.len == 1 &&
            (*(Stmt **)vecAt(&f->body->u.block.stmts, 0))->kind == ST_RETURN)
            ctxError(where, recipe->applicationLine, 1, NULL,
                     "unconditional cyclic type dependency in %s", FN(f));
        Type *result = where->hasError ? tt->tError :
                       recipe->kind == TY_UNRESOLVED && !recipe->projection && recipe->recipe ?
                       ckBuildShape(&s->seed, where, f, &r->use->targs, recipe, &r->result) :
                       ttResolve(tt, where, recipe, f->line, NULL);
        tt->curModName = saved;
        if (result && !ttIsError(result) && !ttHasParam(result) && result->kind != TY_VALUE) {
            r->result = result;
            r->state = RESOLVED;
        } else {
            if (!where->hasError)
                ctxError(where, f->line, 1, NULL, "type procedure %s must select a concrete type", FN(f));
            r->state = FAILED;
        }
    }
    s->depth--;
    return r->state == RESOLVED ? r->result : tt->tError;
}

/** @brief Ordinary value calls can also be followed by .len. Do not issue
 * a query or consume their arguments just because the syntax overlaps. */
bool ckHasFieldSelection(Checker *c, const char *name) {
    Applications *s = c->tt->applications;
    for (size_t j = 0; s && j < s->procedures.len; j++) {
        FuncDef *f = *(FuncDef **)vecAt(&s->procedures, j);
        if (f->fieldOwner && !strcmp(name, f->name)) return true;
    }
    return false;
}

/** @brief Obtain a validated sequence in the definition's visibility order.
 * The consuming procedure independently filters ordinals according to its scope. */
static bool fieldSelection(Checker *c, Type *app, Type **owner, const char **scope, Vec *indices) {
    Applications *s = c->tt->applications;
    if (!s || c->ctx->hasError) return false;
    FuncDef *f = lookupProcedure(s, c->ctx, app);
    if (!f) return false;
    if (!f->fieldOwner) {
        ckError(c, app->applicationLine, NULL, "expected a procedure returning fields(T)");
        return false;
    }
    Request *r = internRequest(s, f, app);
    if (r->state == SELECTING || s->depth >= 64) {
        ckError(c, app->applicationLine, NULL, "cyclic or excessive field selection dependency in %s", FN(f));
        r->state = FAILED;
        return false;
    }
    if (r->state == WAITING) {
        Vec one;
        vecInit(&one, c->arena, sizeof(Request *));
        *(Request **)vecPush(&one) = r;
        s->depth++;
        bool ok = evaluate(s, c->ctx, &one);
        s->depth--;
        if (!ok) return false;
    }
    if (r->state != SELECTED || !r->job.sequence) return false;
    *owner = selectionOwner(c, f, &app->targs);
    *scope = f->modName;
    *indices = r->job.indices;
    return *owner != NULL;
}

/** @brief Convert validated producer ordinals to a concrete consumer-visible
 * sequence. Both staging and product construction use this authority check. */
bool ckSelectedFields(Checker *c, Type *app, const char *consumer, Type **owner, Vec *items) {
    const char *scope;
    Vec selected;
    if (!fieldSelection(c, app, owner, &scope, &selected)) return false;
    StructDef *sd = (*owner)->sdef;
    if (sd->derived || (*owner)->forming) {
        ckError(c, app->applicationLine, NULL, "selection requires a complete record shape");
        return false;
    }
    size_t visible = 0, width = 0;
    SelectedField *map = arenaAllocZero(c->arena, (sd->fields.len + 1) * sizeof *map);
    for (size_t i = 0; i < sd->fields.len; i++) {
        FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
        bool from = !fd->isPrivate || sd->modName == scope;
        bool to = !fd->isPrivate || sd->modName == consumer;
        if (from && to) map[width] = (SelectedField){fd, visible};
        if (from) width++;
        if (to) visible++;
    }
    vecInit(items, c->arena, sizeof(SelectedField));
    for (size_t i = 0; i < selected.len; i++) {
        size_t k = *(size_t *)vecAt(&selected, i);
        if (k >= width) {
            ckError(c, app->applicationLine, NULL, "invalid reflected field index");
            return false;
        }
        if (map[k].field) *(SelectedField *)vecPush(items) = map[k];
    }
    return true;
}

/** @brief Only type applications with known inputs are eligible for prefetch. */
static bool collectType(Checker *c, Type *t, Vec *params) {
    if (!t) return false;
    bool nested = collectType(c, t->inner, params);
    nested |= collectType(c, t->ret, params);
    for (size_t j = 0; j < t->params.len; j++) nested |= collectType(c, *(Type **)vecAt(&t->params, j), params);
    for (size_t j = 0; j < t->targs.len; j++) nested |= collectType(c, *(Type **)vecAt(&t->targs, j), params);
    if (t->applicationLine && !nested)
        (void)ttResolve(c->tt, c->ctx, t, t->applicationLine, params);
    return nested || t->applicationLine;
}

/** @brief Batch independently resolvable uses in declarations. No unselected
 * body is visited and no assembled product declaration is run. */
void ckCollectSignatures(Checker *c) {
    Applications *s = c->tt->applications;
    if (!s || !s->procedures.len) return;
    Vec pending;
    vecInit(&pending, c->arena, sizeof(Request *));
    Ctx *saved = c->ctx;
    const char *savedMod = c->tt->curModName;
    s->collecting = &pending;
    for (size_t i = 0; i < c->m->types.len; i++) {
        TypeDef *ed = *(TypeDef **)vecAt(&c->m->types, i);
        c->tt->curModName = ed->modName;
        c->ctx = ed->ctx ? ed->ctx : saved;
        for (size_t j = 0; j < ed->variants.len; j++) {
            Variant *v = *(Variant **)vecAt(&ed->variants, j);
            for (size_t k = 0; k < v->types.len; k++)
                collectType(c, *(Type **)vecAt(&v->types, k), &ed->typeParams);
        }
    }
    for (size_t i = 0; i < c->m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&c->m->structs, i);
        c->tt->curModName = sd->modName;
        c->ctx = sd->ctx ? sd->ctx : saved;
        for (size_t j = 0; j < sd->fields.len; j++) {
            FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, j);
            collectType(c, fd->type, &sd->typeParams);
        }
    }
    for (size_t i = 0; i < c->m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&c->m->funcs, i);
        c->tt->curModName = f->modName;
        c->ctx = f->ctx ? f->ctx : saved;
        for (size_t j = 0; j < f->params.len; j++)
            collectType(c, (*(Param **)vecAt(&f->params, j))->type, funcTParams(f));
        collectType(c, f->ret, funcTParams(f));
    }
    c->tt->curModName = savedMod;
    c->ctx = saved;
    s->collecting = NULL;
    evaluate(s, saved, &pending);
}

typedef struct { AstVisit walk; Checker *c; Vec *params; } Collect;

/** @brief Body annotations occur in statements and inside block expressions. */
static bool collectExpr(void *ctx, Expr *e) {
    Collect *p = ctx;
    if (e->kind == EX_LAMBDA) return true;
    return astWalkExprChildren(e, &p->walk);
}

/** @brief Unselected syntax is never a dependency of the active instance. */
static bool collectStmt(void *ctx, Stmt *stmt) {
    Collect *p = ctx;
    if (stmt->control) return true;
    if (stmt->kind == ST_VAR) collectType(p->c, stmt->u.var.ann, p->params);
    return astWalkStmtChildren(stmt, &p->walk);
}

/** @brief Batch all independent type annotations in a concrete body. */
void ckCollectTypes(Checker *c, FuncDef *f) {
    Applications *s = c->tt->applications;
    if (!s || s->collecting || !s->procedures.len) return;
    Vec pending;
    vecInit(&pending, c->arena, sizeof(Request *));
    Ctx *saved = c->ctx;
    if (f->ctx) c->ctx = f->ctx;
    s->collecting = &pending;
    Collect work = {{collectExpr, collectStmt, NULL}, c, funcTParams(f)};
    work.walk.ctx = &work;
    collectStmt(&work, f->body);
    s->collecting = NULL;
    evaluate(s, c->ctx, &pending);
    c->ctx = saved;
}

/** @brief Type procedures share module visibility and naming with functions,
 * then leave the run-time overload set before signatures are checked. */
void ckTypeProcedures(Checker *c) {
    Applications *s = arenaAllocZero(c->arena, sizeof *s);
    s->seed = *c;
    vecInit(&s->procedures, c->arena, sizeof(FuncDef *));
    vecInit(&s->requests, c->arena, sizeof(Request *));
    Vec *funcs = &c->m->funcs;
    size_t out = 0;
    for (size_t k = 0; k < funcs->len; k++) {
        FuncDef *f = *(FuncDef **)vecAt(funcs, k);
        if (!f->typeProcedure) {
            *(FuncDef **)vecAt(funcs, out++) = f;
            continue;
        }
        if (f->fieldOwner) {
            bool found = false;
            for (size_t j = 0; j < f->typeParams.len; j++) {
                if (strcmp(*(const char **)vecAt(&f->typeParams, j), f->fieldOwner)) continue;
                found = true;
                for (size_t k = 0; k < f->buildParams.len; k++) {
                    CtParam *p = vecAt(&f->buildParams, k);
                    if (p->formalIndex == j && p->kind != CT_TYPE) found = false;
                }
            }
            if (!found) ckError(c, f->line, NULL, "field selection owner must name a type parameter");
        }
        if (!f->body || f->cBody || f->isUnchecked || !strcmp(f->name, "main"))
            ckError(c, f->line, NULL, "a type procedure requires a checked native body and a non-entry name");
        for (size_t i = 0; i < funcs->len; i++) {
            FuncDef *other = *(FuncDef **)vecAt(funcs, i);
            if (other != f && !strcmp(f->name, other->name)) {
                ckError(c, f->line, NULL, "duplicate type procedure %s", FN(f));
                break;
            }
        }
        *(FuncDef **)vecPush(&s->procedures) = f;
    }
    funcs->len = out;
    c->tt->applications = s;
    c->tt->apply = applyProcedure;
}

/** @brief Resolve bounds for type procedures in the module that declares each procedure. */
bool ckBindProcedureBounds(Checker *c) {
    Applications *s = c->tt->applications;
    for (size_t i = 0; s && i < s->procedures.len; i++) {
        FuncDef *fn = *(FuncDef **)vecAt(&s->procedures, i);
        if (!ckBindFunctionBounds(c, fn)) return false;
    }
    return true;
}
