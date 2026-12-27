/** @file derived.c
 * @brief Which nominal values a source operation would create or expose.
 *
 * Follow only published values. An empty slice, a null reference and an
 * inactive variant have no payload. A foreign call can reach through a
 * pointer or invoke a callback, so it needs the full signature instead.
 */
#include "derived.h"
#include <string.h>

/** @brief Prefer the expression's source module to the module instantiating it. */
const char *ttExpressionModule(const Expr *e, const char *fallback) {
    return e && e->originModule ? e->originModule : fallback;
}

/** @brief Treat a missing module qualifier and the empty root qualifier alike. */
static bool sameScope(const char *a, const char *b) {
    return a == b || !strcmp(a ? a : "", b ? b : "");
}

/** @brief Allow public conversion everywhere and sealed conversion inside the declaring module. */
bool ttOwnsRepresentation(const TypeDef *td, const char *scope) {
    return !td || !td->sealed || sameScope(td->modName, scope);
}

typedef struct Path {
    Type *t;
    const struct Path *parent;
} Path;

/** @brief Select an explicit display operation for this receiver without inheriting a parent's renderer. */
FuncDef *ttDisplayMethod(Type *t) {
    if (!t) return NULL;
    StructDef *owner = t->scalarBase ? t->mholder : t->sdef;
    if (!owner) return NULL;
    if (!t->scalarBase && !owner->derived) return owner->displayMethod;
    for (size_t j = 0; j < owner->methods.len; ++j) {
        FuncDef *method = *(FuncDef **)vecAt(&owner->methods, j);
        if (method->displaysOwner) return method;
    }
    return NULL;
}

static Type *restriction(TypeTable *tt, Type *t, const char *scope, DerivedUse use,
                         const Path *parent) {
    if (!t || ttIsError(t)) return NULL;
    if (use == DERIVE_DISPLAY && ttDisplayMethod(t)) return NULL;
    bool zero = use == DERIVE_ZERO || use == DERIVE_STORAGE;
    if (t->scalarBase) {
        if (!ttOwnsRepresentation(t->edef, scope)) return t;
        if (use == DERIVE_PACK || use == DERIVE_UNPACK) return NULL;
        if (t->scalarParent && t->scalarParent->scalarBase) {
            /* A child does not inherit its parent's public renderer. */
            DerivedUse inspect = use == DERIVE_DISPLAY ? DERIVE_MATCH : use;
            Type *hidden = restriction(tt, t->scalarParent, scope, inspect, parent);
            if (hidden) return hidden;
        }
        const ValueDomain *d = t->valueDomain;
        if (d && (use == DERIVE_FOREIGN || (zero && !keysContain(d->allowed, d->bias)))) return t;
        return NULL;
    }
    if (t->sdef && t->sdef->derived && !ttOwnsRepresentation(t->sdef->derived, scope))
        return t;
    if (use == DERIVE_PACK || use == DERIVE_UNPACK) return NULL;
    if (t->kind == TY_BUILTIN || t->kind == TY_PARAM) return NULL;
    for (const Path *p = parent; p; p = p->parent)
        if (p->t == t || ttEquals(p->t, t)) return NULL;
    Path path = {t, parent};
    if (t->kind == TY_REF)
        return use == DERIVE_FOREIGN ? restriction(tt, t->inner, scope, use, &path) : NULL;
    if (t->kind == TY_ARRAY)
        return t->asize == 0 ? NULL : restriction(tt, t->inner, scope, use, &path);
    if (t->kind == TY_FN && use == DERIVE_FOREIGN) {
        for (size_t k = 0; k < t->params.len; ++k) {
            Type *bad = restriction(tt, *(Type **)vecAt(&t->params, k), scope, use, &path);
            if (bad) return bad;
        }
        return restriction(tt, t->ret, scope, use, &path);
    }
    if (ttIsViewType(t))
        return zero ? NULL : restriction(tt, *(Type **)vecAt(&t->targs, 0), scope, use, &path);
    if (t->edef) {
        TypeDef *ed = t->edef;
        if (use == DERIVE_DISPLAY) return NULL; /* only the active tag is printed */
        for (size_t k = 0; k < ed->variants.len && (!zero || k == 0); ++k) {
            Variant *v = *(Variant **)vecAt(&ed->variants, k);
            for (size_t j = 0; j < v->types.len; ++j) {
                Type *p = *(Type **)vecAt(&v->types, j);
                if (t->targs.len) p = ttSubstitute(tt, p, &ed->typeParams, &t->targs);
                Type *bad = restriction(tt, p, scope, use, &path);
                if (bad) return bad;
            }
        }
    } else if (t->sdef) {
        StructDef *sd = t->sdef;
        if (use == DERIVE_ZERO && sd->emptyMethod) return NULL;
        for (size_t k = 0; k < sd->fields.len; ++k) {
            FieldDef *f = *(FieldDef **)vecAt(&sd->fields, k);
            if (use == DERIVE_DISPLAY && f->isPrivate && !sameScope(sd->modName, scope)) continue;
            Type *p = f->type;
            if (t->targs.len) p = ttSubstitute(tt, p, &sd->typeParams, &t->targs);
            Type *bad = restriction(tt, p, scope, use, &path);
            if (bad) return bad;
        }
    }
    return NULL;
}

/** @brief Find the first inaccessible representation or invalid default required by the operation. */
Type *ttRestricted(TypeTable *tt, Type *t, const char *scope, DerivedUse use) {
    if (!tt->hasRestrictedValues) return NULL;
    return restriction(tt, t, scope, use, NULL);
}

/** @brief Return inclusive ordered bounds, biasing the sign bit for signed integers. */
ValueDomain ttIntegerSpace(Type *base) {
    int bits = ttIntBits(base);
    if (ttIs(base, "bool")) return (ValueDomain){.last = 1};
    if (bits <= 0 || bits > 64) return (ValueDomain){0};
    if (!ttIntSigned(base))
        return (ValueDomain){.last = UINT64_MAX >> (64 - bits)};
    uint64_t half = UINT64_C(1) << (bits - 1);
    uint64_t bias = UINT64_C(1) << 63;
    return (ValueDomain){.first = bias - half, .last = bias + (half - 1), .bias = bias};
}

/* The spelling selects a sum or a derived type before any lookup. Resolve
 * forward parent references after module renaming, once per declaration. */
typedef struct {
    enum { UNKNOWN, VISITING, RESOLVED } state;
    TypeDef *result;
} ParentResolution;

typedef struct {
    Arena *arena;
    Module *module;
    Ctx *ctx;
    ParentResolution *items;
} Derivation;

/** @brief Resolve the parent chain and diagnose recursive or excessively deep derivations. */
static bool classify(const Derivation *pass, size_t index, unsigned depth) {
    ParentResolution *p = &pass->items[index];
    if (p->state == RESOLVED) return true;
    Module *m = pass->module;
    TypeDef *td = p->result;
    if (!td->representation || td->scalarName) return true;
    Ctx *source = td->ctx ? td->ctx : pass->ctx;
    if (p->state == VISITING || depth > 256) {
        ctxError(source, td->line, 0, NULL, depth > 256 ?
                 "derived type chain exceeds 256 levels at '%s'" : "cyclic representation of '%s'", td->name);
        return false;
    }
    p->state = VISITING;
    Type *base = td->representation;
    if (base->kind == TY_UNRESOLVED && !base->targs.len && !base->applicationLine && !td->typeParams.len) {
        for (size_t k = 0; k < m->types.len; ++k) {
            TypeDef *parent = *(TypeDef **)vecAt(&m->types, k);
            if (strcmp(parent->name, base->name)) continue;
            if (!classify(pass, k, depth + 1)) return false;
            parent = pass->items[k].result;
            if (!parent->scalarName) break;
            if (parent->derivationDepth >= 256) {
                ctxError(source, td->line, 0, NULL, "derived type chain exceeds 256 levels at '%s'", td->name);
                return false;
            }
            p->result = astScalarChild(pass->arena, td, parent);
            p->state = RESOLVED;
            return true;
        }
    }
    if (td->predicate) {
        ctxError(source, td->line, 0, NULL, "a value constraint requires an integer or bool representation");
        return false;
    }
    p->state = RESOLVED;
    return true;
}

/** @brief Resolve forward references and materialize the scalar and record forms of nominal types. */
bool ttPrepareDerived(TypeTable *tt, Ctx *ctx, Module *m) {
    size_t start = 0;
    while (start < m->types.len && !(*(TypeDef **)vecAt(&m->types, start))->representation) ++start;
    if (start == m->types.len) return true;
    ParentResolution *all = arenaAllocZero(tt->arena, m->types.len * sizeof *all);
    for (size_t j = 0; j < m->types.len; ++j) all[j].result = *(TypeDef **)vecAt(&m->types, j);
    Derivation pass = {tt->arena, m, ctx, all};
    for (size_t j = start; j < m->types.len; ++j)
        if (!classify(&pass, j, 0)) return false;
    /* A non-scalar representation is a transparent, single-field product.
     * All existing resource, pointer-layout, lifetime and validity passes
     * visit the actual field. No tag or second ownership protocol exists. */
    size_t sums = 0;
    for (size_t j = 0; j < m->types.len; ++j) {
        TypeDef *td = all[j].result;
        if (!td->representation || td->scalarName) {
            *(TypeDef **)vecAt(&m->types, sums++) = td;
            continue;
        }
        StructDef *sd = astRepresentation(tt->arena, td);
        *(StructDef **)vecPush(&m->structs) = sd;
        if (td->sealed) tt->hasRestrictedValues = true;
    }
    m->types.len = sums;
    return true;
}
