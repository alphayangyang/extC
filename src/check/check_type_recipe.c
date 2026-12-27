/** @file check_type_recipe.c
 * @brief Materialize a selected shape only after all member types have
 * concrete identities. Nothing from the runner is used as a pointer. */
#include "check_internal.h"
#include <string.h>

typedef struct {
    TypeTable *tt;
    Ctx *ctx;
    FuncDef *proc;
    StructDef *product;
    TypeDef *sum;
} Shape;

/** @brief Require each generated payload or field to have a concrete value type. */
static bool realValue(Shape *s, Type *t, const RecipeMember *where) {
    if (!t || ttIsError(t)) return false;
    if (t->kind != TY_VOID && t->kind != TY_NEVER && t->kind != TY_VALUE &&
        t->kind != TY_UNRESOLVED && !ttHasParam(t)) return true;
    ctxErrorAt(s->ctx, where->line, where->span, NULL, "a generated member needs a concrete value type");
    return false;
}

/** @brief Reject duplicate names before adding a generated product field or sum alternative. */
static bool append(Shape *s, const RecipeMember *m, const char *name, Vec *items) {
    Arena *a = s->tt->arena;
    Vec *list = s->sum ? &s->sum->variants : &s->product->fields;
    for (size_t j = 0; j < list->len; j++) {
        const char *prior = s->sum ? (*(Variant **)vecAt(list, j))->name : (*(FieldDef **)vecAt(list, j))->name;
        if (!strcmp(prior, name)) {
            ctxErrorAt(s->ctx, m->line, m->span, NULL, "duplicate generated %s '%s'",
                       s->sum ? "variant" : "field", name);
            return false;
        }
    }
    if (s->sum) *(Variant **)vecPush(list) = astVariant(a, name, m->line, *items);
    else *(FieldDef **)vecPush(list) = astField(a, name, m->line, *(Type **)vecAt(items, 0));
    return true;
}

/** @brief Resolve a field against the source instance and retain its declared name. */
static bool copyField(Shape *s, const RecipeMember *m, Type *owner, FieldDef *fd) {
    Type *member = ttQueryMember(s->tt, s->ctx, owner, fd->type, fd->line);
    if (!realValue(s, member, m)) return false;
    Vec one;
    vecInit(&one, s->tt->arena, sizeof(Type *));
    *(Type **)vecPush(&one) = member;
    return append(s, m, fd->name, &one);
}

/** @brief Expand a field selection in producer order with the consumer's visibility. */
static bool spreadSelected(Shape *s, Checker *c, const RecipeMember *m, Type *application) {
    Type *app = ttResolveArguments(s->tt, s->ctx, application, NULL);
    if (ttIsError(app)) return false;
    Checker local = *c;
    local.ctx = s->ctx;
    Type *owner;
    Vec items;
    if (!ckSelectedFields(&local, app, s->proc->modName, &owner, &items)) return false;
    for (size_t i = 0; i < items.len; ++i) {
        SelectedField *selected = vecAt(&items, i);
        if (!copyField(s, m, owner, selected->field)) return false;
    }
    return true;
}

/** @brief Import only the declaration's visible data. In particular, storage
 * descriptors and representation fields are not record-building syntax. */
static bool spread(Shape *s, const RecipeMember *m, Type *t) {
    TypeTable *tt = s->tt;
    if (ttIsError(t)) return false;
    if (t->forming) {
        ctxErrorAt(s->ctx, m->line, m->span, NULL, "cyclic type dependency while expanding members");
        return false;
    }
    if (s->product && t->sdef && !t->sdef->derived && !ttIsViewType(t)) {
        StructDef *sd = t->sdef;
        for (size_t k = 0; k < sd->fields.len; ++k) {
            FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, k);
            if (fd->isPrivate && sd->modName != s->proc->modName) continue;
            if (!copyField(s, m, t, fd)) return false;
        }
        return true;
    }
    if (s->sum && t->kind == TY_ENUM && t->edef) {
        for (size_t k = 0; k < t->edef->variants.len; ++k) {
            Variant *v = *(Variant **)vecAt(&t->edef->variants, k);
            Vec items;
            vecInit(&items, tt->arena, sizeof(Type *));
            for (size_t j = 0; j < v->types.len; ++j) {
                Type *item = ttQueryMember(tt, s->ctx, t, *(Type **)vecAt(&v->types, j), v->line);
                if (!realValue(s, item, m)) return false;
                *(Type **)vecPush(&items) = item;
            }
            if (!append(s, m, v->name, &items)) return false;
        }
        return true;
    }
    ctxErrorAt(s->ctx, m->line, m->span, NULL, "expected a %s type after ...", s->sum ? "sum" : "record");
    return false;
}

/** @brief A generated name may enter a specialization key. Include declaration
 * identities, permissions and typed constants, independent of query order.
 * The request table checks full equality, and any name collision is refused. */
static void appendKey(Buf *b, Type *t) {
    const char *id = t->sdef ? t->sdef->name : t->edef ? t->edef->name :
                     (t->kind == TY_BUILTIN || t->kind == TY_DYN) ? t->name : "";
    bufPrintf(b, "%u/%u/%u/%zu:%s(", (unsigned)t->kind, t->mut, t->nullable, strlen(id), id);
    if (t->kind == TY_ARRAY) bufPrintf(b, "%lld/", (long long)t->asize);
    if (t->kind == TY_VALUE) bufPrintf(b, "%lld/", (long long)t->number);
    if (t->inner) appendKey(b, t->inner);
    if (t->ret) appendKey(b, t->ret);
    for (size_t i = 0; i < t->params.len; ++i) appendKey(b, *(Type **)vecAt(&t->params, i));
    for (size_t i = 0; i < t->targs.len; ++i) appendKey(b, *(Type **)vecAt(&t->targs, i));
    bufPutc(b, ')');
}

/** @brief Derive a stable internal name from the procedure and the resolved argument sequence. */
static const char *shapeName(TypeTable *tt, FuncDef *proc, Vec *args) {
    Buf b;
    bufInit(&b, tt->arena);
    for (size_t j = 0; j < args->len; ++j) appendKey(&b, *(Type **)vecAt(args, j));
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)bufCstr(&b); *p; ++p)
        hash = (hash ^ *p) * UINT64_C(1099511628211);
    return arenaPrintf(tt->arena, "$shape$%s$%016llx", proc->name, (unsigned long long)hash);
}

/** @brief Install an incomplete identity for recursive references and then resolve its inline members. */
Type *ckBuildShape(Checker *c, Ctx *ctx, FuncDef *proc, Vec *args, Type *recipe, Type **identity) {
    TypeTable *tt = c->tt;
    Arena *a = tt->arena;
    TypeRecipe *syntax = recipe->recipe;
    Shape s = {.tt = tt, .ctx = ctx, .proc = proc};
    /* Identity is the interned (procedure, typed arguments) request. The
     * readable application is only for diagnostics and reflection. */
    Buf label;
    bufInit(&label, a);
    bufPrintf(&label, "%s(", FN(proc));
    for (size_t j = 0; j < args->len; ++j) {
        if (j) bufPuts(&label, ", ");
        ttRender(*(Type **)vecAt(args, j), &label);
    }
    bufPuts(&label, ")");
    const char *name = shapeName(tt, proc, args);
    if (ttFromName(tt, name)) {
        ctxError(ctx, syntax->line, 1, NULL, "ambiguous generated type identity for %s", bufCstr(&label));
        return tt->tError;
    }
    if (syntax->sum) {
        s.sum = astGeneratedSum(a, name, bufCstr(&label), syntax->line, proc->modName, ctx);
        *(TypeDef **)vecPush(&tt->enums) = s.sum;
        *(TypeDef **)vecPush(&c->m->types) = s.sum;
    } else {
        s.product = astGeneratedRecord(a, name, bufCstr(&label), syntax->line, proc->modName, ctx);
        *(StructDef **)vecPush(&tt->structs) = s.product;
        *(StructDef **)vecPush(&c->m->structs) = s.product;
    }
    Type *result = *identity = ttFromName(tt, name);
    result->forming = true;
    for (size_t j = 0; j < syntax->members.len; ++j) {
        RecipeMember *member = vecAt(&syntax->members, j);
        if (s.product && member->spread) {
            Type *source = *(Type **)vecAt(&recipe->targs, member->first);
            if (source->applicationLine && ckHasFieldSelection(c, source->name)) {
                if (!spreadSelected(&s, c, member, source)) return tt->tError;
                continue;
            }
        }
        Vec items;
        vecInit(&items, a, sizeof(Type *));
        for (size_t k = 0; k < member->arity; ++k) {
            Type *t = *(Type **)vecAt(&recipe->targs, member->first + k);
            Type *concrete = ttResolve(tt, ctx, t, member->line, NULL);
            if (!realValue(&s, concrete, member)) return tt->tError;
            if (!member->spread) ckValidateThreadType(c, concrete, member->line);
            *(Type **)vecPush(&items) = concrete;
        }
        bool ok = member->spread ? spread(&s, member, *(Type **)vecAt(&items, 0)) :
                                   append(&s, member, member->name, &items);
        if (!ok) return tt->tError;
    }
    if (s.sum && !s.sum->variants.len) {
        ctxError(ctx, syntax->line, 1, NULL, "a generated sum needs at least one variant");
        return tt->tError;
    }
    result->forming = false;
    return ttFiniteShape(tt, ctx, result, syntax->line) ? result : tt->tError;
}
