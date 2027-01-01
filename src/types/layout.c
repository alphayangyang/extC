/** @file layout.c
 * @brief Physical data dependencies of concrete type applications. */
#include "types.h"

typedef struct {
    TypeTable *tt;
    Ctx *ctx;
    bool resolved;
    Vec stack, done; /* Type* */
} LayoutWalk;

/** @brief Follow only layout dependencies, not arbitrary generic arguments.
 * An opaque pointer does not expose the pointed-to object. A callback does
 * expose both halves of its signature, even through another pointer. */
static const char *tuplePath(TypeTable *tt, Ctx *ctx, Vec *seen, Type *t, unsigned depth) {
    if (!t || ttIsError(t) || ttIsViewType(t)) return NULL;
    if (ttIsTuple(t)) return "";
    if (t->kind == TY_REF) {
        while (t && t->kind == TY_REF) t = t->inner;
        if (!t || t->kind != TY_FN) return NULL;
    }
    if (t->kind != TY_ARRAY && t->kind != TY_FN && t->kind != TY_STRUCT &&
        t->kind != TY_GENERIC && t->kind != TY_ENUM) return NULL;
    for (size_t i = 0; i < seen->len; ++i)
        if (ttEquals(*(Type **)vecAt(seen, i), t)) return NULL;
    if (depth >= 256) {
        /* Callback edges do not take part in the ordinary finite-size check. */
        if (ctx) ctxError(ctx, 1, 1, NULL, "excessive C layout depth through callbacks");
        return "";
    }
    *(Type **)vecPush(seen) = t;
    if (t->kind == TY_ARRAY) {
        const char *path = tuplePath(tt, ctx, seen, t->inner, depth + 1);
        if (path) return arenaPrintf(tt->arena, "[]%s", path);
    } else if (t->kind == TY_FN) {
        const char *path = tuplePath(tt, ctx, seen, t->ret, depth + 1);
        if (path) return arenaPrintf(tt->arena, ".return%s", path);
        for (size_t i = 0; i < t->params.len; ++i) {
            path = tuplePath(tt, ctx, seen, *(Type **)vecAt(&t->params, i), depth + 1);
            if (path) return arenaPrintf(tt->arena, ".argument[%zu]%s", i + 1, path);
        }
    } else if (t->sdef) {
        for (size_t i = 0; i < t->sdef->fields.len; ++i) {
            FieldDef *f = *(FieldDef **)vecAt(&t->sdef->fields, i);
            Type *item = t->targs.len ? ttQueryMember(tt, ctx, t, f->type, f->line) : f->type;
            const char *path = tuplePath(tt, ctx, seen, item, depth + 1);
            if (path) return arenaPrintf(tt->arena, ".%s%s", f->name, path);
        }
    } else if (t->edef) {
        for (size_t j = 0; j < t->edef->variants.len; ++j) {
            Variant *v = *(Variant **)vecAt(&t->edef->variants, j);
            for (size_t i = 0; i < v->types.len; ++i) {
                Type *item = *(Type **)vecAt(&v->types, i);
                if (t->targs.len) item = ttQueryMember(tt, ctx, t, item, v->line);
                const char *path = tuplePath(tt, ctx, seen, item, depth + 1);
                if (path) return arenaPrintf(tt->arena, ".%s[%zu]%s", v->name, i + 1, path);
            }
        }
    }
    return NULL;
}

/** @brief Diagnose tuple layout exposure independently of other C slot restrictions. */
const char *ttTupleCPath(TypeTable *tt, Ctx *ctx, Type *t) {
    if (!tt->tuples.len) return NULL;
    Vec seen;
    vecInit(&seen, tt->arena, sizeof(Type *));
    return tuplePath(tt, ctx, &seen, t, 0);
}

/** @brief Walk inline child types, distinguishing a shared subgraph from a cycle on the active path. */
static bool finite(LayoutWalk *w, Type *t, int line) {
    if (!t || ttIsError(t)) return false;
    if (t->forming || ttIsViewType(t)) return true; /* the outer request checks the completed graph */
    if (t->kind != TY_ARRAY && t->kind != TY_STRUCT && t->kind != TY_GENERIC && t->kind != TY_ENUM) return true;
    for (size_t i = 0; i < w->done.len; ++i)
        if (*(Type **)vecAt(&w->done, i) == t) return true;
    for (size_t i = 0; i < w->stack.len; ++i) {
        if (!ttEquals(*(Type **)vecAt(&w->stack, i), t)) continue;
        Buf path;
        bufInit(&path, w->tt->arena);
        for (; i < w->stack.len; ++i) {
            ttRender(*(Type **)vecAt(&w->stack, i), &path);
            bufPuts(&path, " -> ");
        }
        ttRender(t, &path);
        ctxError(w->ctx, line, 1, "Introduce a reference on at least one edge of this path.",
                 "infinite size through inline members of %s", bufCstr(&path));
        return false;
    }
    if (w->stack.len >= 256) {
        ctxError(w->ctx, line, 1, NULL, "excessive inline layout depth");
        return false;
    }
    *(Type **)vecPush(&w->stack) = t;
    if (t->kind == TY_ARRAY) {
        if (!finite(w, t->inner, line)) return false;
    } else if (t->sdef) {
        for (size_t i = 0; i < t->sdef->fields.len; ++i) {
            FieldDef *f = *(FieldDef **)vecAt(&t->sdef->fields, i);
            Type *field = w->resolved && !t->targs.len ? f->type : ttQueryMember(w->tt, w->ctx, t, f->type, f->line);
            if (!finite(w, field, line)) return false;
        }
    } else if (t->edef) {
        for (size_t j = 0; j < t->edef->variants.len; ++j) {
            Variant *v = *(Variant **)vecAt(&t->edef->variants, j);
            for (size_t i = 0; i < v->types.len; ++i) {
                Type *p = *(Type **)vecAt(&v->types, i);
                Type *value = w->resolved && !t->targs.len ? p : ttQueryMember(w->tt, w->ctx, t, p, v->line);
                if (!finite(w, value, line)) return false;
            }
        }
    }
    w->stack.len--;
    *(Type **)vecPush(&w->done) = t;
    return true;
}

/** @brief Check a concrete layout after substituting all member types. */
bool ttFiniteShape(TypeTable *tt, Ctx *ctx, Type *type, int line) {
    LayoutWalk walk = {.tt = tt, .ctx = ctx};
    vecInit(&walk.stack, tt->arena, sizeof(Type *));
    vecInit(&walk.done, tt->arena, sizeof(Type *));
    return finite(&walk, type, line);
}

/** @brief Share the completed subgraphs across roots. Generic bodies wait for a
 * concrete instantiation. A signature that already failed needs no echo. */
bool ttFiniteDeclarations(TypeTable *tt, Ctx *ctx, Module *m) {
    LayoutWalk w = {.tt = tt, .resolved = true};
    vecInit(&w.stack, tt->arena, sizeof(Type *));
    vecInit(&w.done, tt->arena, sizeof(Type *));
    for (size_t i = 0; i < m->structs.len; ++i) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        if (sd->typeParams.len || !sd->fields.len) continue;
        w.ctx = sd->ctx ? sd->ctx : ctx;
        Type *type = sd->type ? sd->type : ttFromName(tt, sd->name);
        if (!finite(&w, type, sd->line)) return false;
    }
    for (size_t i = 0; i < m->types.len; ++i) {
        TypeDef *td = *(TypeDef **)vecAt(&m->types, i);
        if (td->typeParams.len || !td->variants.len) continue;
        w.ctx = td->ctx ? td->ctx : ctx;
        Type *type = td->type ? td->type : ttFromName(tt, td->name);
        if (!finite(&w, type, td->line)) return false;
    }
    return true;
}
