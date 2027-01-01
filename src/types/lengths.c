/** @file lengths.c
 * @brief Resolve fixed array dimensions after namespace merging. Only the
 * existing integer folder and structural member counts are evaluated here.
 * Neither a function call nor its generated code can influence type layout. */
#include "types.h"
#include "constfold.h"

#include <string.h>

typedef struct {
    GlobalDef *decl;
    CxFoldValue word;
} LengthWord;

struct LengthTable {
    LengthWord *words;
    size_t mask;
};

typedef struct {
    TypeTable *tt;
    Ctx *ctx;
    Vec *params, *substitutions;
    bool dependent;
} LengthScope;

/** @brief Use the actual merged declaration name, including module renames.
 * A table with at least twice as many slots as globals always has an empty slot. */
static LengthWord *lengthSlot(TypeTable *tt, const char *name) {
    struct LengthTable *table = tt->lengths;
    size_t k = 2166136261u;
    for (const unsigned char *s = (const unsigned char *)name; *s; ++s)
        k = (k ^ *s) * 16777619u;
    k &= table->mask;
    while (table->words[k].decl && strcmp(table->words[k].decl->name, name))
        k = (k + 1) & table->mask;
    return &table->words[k];
}

/** @brief Preserve declaration order even when the lookup happens at specialization. */
static bool lengthName(void *ctx, const Expr *id, CxFoldValue *out, const char **why) {
    LengthScope *scope = ctx;
    const char *name = id->u.ident.name;
    LengthWord *slot = lengthSlot(scope->tt, name);
    GlobalDef *g = slot->decl;
    if (!g || (g->ctx == scope->ctx && g->nameSpan.begin >= id->span.begin) ||
        (g->ctx != scope->ctx && (!g->modName || g->isPrivate))) {
        *why = arenaPrintf(scope->tt->arena, "`%s` must be an earlier integer constant",
                           ttDispName(id->u.ident.srcName, name));
        return false;
    }
    if (!slot->word.bits) {
        *why = arenaPrintf(scope->tt->arena, "`%s` is a `const`, but its value is not an integer constant",
                           ttDispName(id->u.ident.srcName, name));
        return false;
    }
    *out = slot->word;
    return true;
}

/** @brief Match the visibility and order of a staged fields/variants query. */
static bool memberCount(Type *owner, const char *list, const char *module, int64_t *n) {
    if (!owner || owner->forming) return false;
    if (!strcmp(list, "variants") && owner->kind == TY_ENUM && owner->edef) {
        if (owner->edef->typeParams.len && !owner->targs.len) return false;
        *n = (int64_t)owner->edef->variants.len;
        return true;
    }
    StructDef *sd = owner->sdef;
    if (strcmp(list, "fields") || !sd || sd->derived || ttIsViewType(owner) ||
        (sd->typeParams.len && !owner->targs.len)) return false;
    *n = 0;
    for (size_t j = 0; j < sd->fields.len; j++) {
        FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, j);
        if (!fd->isPrivate || sd->modName == module) ++*n;
    }
    return true;
}

/**
 * @brief Resolve an owner or index type in the module writing the bound.
 * Parameter identity survives both the signature pass and specialization.
 */
static Type *dimensionType(LengthScope *scope, Expr *id) {
    TypeTable *tt = scope->tt;
    const char *name = id->u.ident.name;
    Type *owner = id->typeArg;
    if (!owner && scope->params) {
        for (size_t i = 0; i < scope->params->len; ++i)
            if (!strcmp(name, *(const char **)vecAt(scope->params, i)))
                owner = typeParam(tt->arena, name, (int)i);
    }
    if (owner && scope->substitutions)
        owner = ttSubstitute(tt, owner, scope->params, scope->substitutions);
    if (!owner) {
        owner = ttFromNameScoped(tt, name);
        /* A dimension can refer to an alias declared after the array.
         * Use the normal declaration scope and cycle guard in that case. */
        if (!owner && ttAliasDefinition(tt, name)) {
            Type *syntax = typeNamed(tt->arena, name);
            syntax->nameSpan = id->span;
            owner = ttResolve(tt, scope->ctx, syntax, id->line, NULL);
        }
        if (!owner) {
            const char *target = ttTypeAlias(tt, name, NULL);
            if (target) owner = ttFromNameScoped(tt, target);
        }
    }
    return owner;
}

/** @brief A payload-free enum has exactly one index for each variant.
 * A numeric dimension uses the same backing array, with no index type. */
static Type *enumDimension(LengthScope *scope, Expr *id, Type *domain, Type *item) {
    TypeTable *tt = scope->tt;
    if (ttHasParam(domain)) {
        exprBindOwner(id, domain);
        tt->hasDependentBounds = true;
        Type *open = typeArray(tt->arena, -1, item);
        open->bound = arenaAlloc(tt->arena, sizeof *open->bound);
        *open->bound = (ArrayBound){id, scope->ctx};
        vecInit(&open->targs, tt->arena, sizeof(Type *));
        *(Type **)vecPush(&open->targs) = domain;
        return open;
    }
    TypeDef *td = domain->edef;
    if (domain->kind != TY_ENUM || domain->forming || !td || !td->variants.len ||
        td->typeParams.len != domain->targs.len) {
        ctxErrorAt(scope->ctx, id->line, id->span, NULL,
                   "array index type must be a concrete payload-free enum");
        return ttError(tt);
    }
    for (size_t i = 0; i < td->variants.len; ++i) {
        Variant *variant = *(Variant **)vecAt(&td->variants, i);
        if (variant->types.len) {
            ctxErrorAt(scope->ctx, id->line, id->span,
                       "Use E.variants.len for a numeric array that counts all variants.",
                       "array index type must be a payload-free enum: `%s` carries a payload", variant->name);
            return ttError(tt);
        }
    }
    return ttDomainArray(tt, (int64_t)td->variants.len, item, domain);
}

/** @brief Replace only closed structural queries within integer expressions.
 * Resolve a type parameter once, then carry its identity through substitution.
 * Other field accesses are left to the ordinary expression checker. */
static void bindCounts(LengthScope *scope, Expr **slot) {
    Expr *e = *slot;
    if (!e || !scope->ctx) return;
    if (e->kind == EX_BIN) {
        bindCounts(scope, &e->u.bin.left);
        bindCounts(scope, &e->u.bin.right);
    } else if (e->kind == EX_UN) bindCounts(scope, &e->u.un.operand);
    else if (e->kind == EX_CONV) bindCounts(scope, &e->u.conv.operand);
    if (e->kind != EX_FIELD || e->projectedMember || strcmp(e->u.field.name, "len")) return;
    Expr *list = e->u.field.obj;
    if (list->kind != EX_FIELD || list->projectedMember ||
        (strcmp(list->u.field.name, "variants") && strcmp(list->u.field.name, "fields"))) return;
    Expr *id = list->u.field.obj;
    if (id->kind != EX_IDENT) return;
    TypeTable *tt = scope->tt;
    Type *owner = dimensionType(scope, id);
    if (owner && ttHasParam(owner)) {
        exprBindOwner(id, owner);
        scope->dependent = true;
        return;
    }
    int64_t n;
    if (memberCount(owner, list->u.field.name, tt->curModName, &n))
        *slot = exprAtUse(exprStaticInt(tt->arena, n, e->line), e);
}

/** @brief Fold each integer global once in dependency order, before signatures.
 * The later initializer check still validates the original declared type. */
void ttBindLengths(TypeTable *tt, Module *m) {
    size_t capacity = 16;
    while (capacity < 2 * m->globals.len) capacity *= 2;
    tt->lengths = arenaAlloc(tt->arena, sizeof *tt->lengths);
    tt->lengths->mask = capacity - 1;
    tt->lengths->words = arenaAllocZero(tt->arena, capacity * sizeof(LengthWord));
    const char *saved = tt->curModName;
    for (size_t i = 0; i < m->globals.len; i++) {
        GlobalDef *g = *(GlobalDef **)vecAt(&m->globals, i);
        if (!g->isConst || !g->init) continue;
        tt->curModName = g->modName;
        LengthScope scope = {.tt = tt, .ctx = g->ctx};
        if (!g->foldKnown) bindCounts(&scope, &g->init);
        CxFoldEnv env = {.arena = tt->arena, .ctx = &scope, .lookup = lengthName};
        CxFoldValue word;
        if (g->foldKnown && g->ann && cxIntTypeName(g->ann->name, &word.bits, &word.isSigned)) {
            word.name = g->ann->name;
            word.v = (uint64_t)g->foldValue;
        } else {
            CxFold value = cxFoldExpr(&env, g->init);
            Type *ann = g->ann;
            if (value.status == CXF_OK && ann && ann->kind == TY_UNRESOLVED &&
                ttAliasDefinition(tt, ann->name))
                ann = ttResolve(tt, g->ctx, ann, g->line, NULL);
            if (!cxDeclaredWord(g, ann, value, &word)) word = (CxFoldValue){0};
        }
        *lengthSlot(tt, g->name) = (LengthWord){g, word};
    }
    tt->curModName = saved;
}

/** @brief Fold in the lexical module, including on a generic instantiation
 * requested from a different module. Never intern a provisional shape. */
Type *ttResolveBound(TypeTable *tt, Type *array, Type *item, Vec *params, Vec *args) {
    ArrayBound *bound = array->bound;
    Expr *expr = bound->expr;
    Ctx *ctx = bound->ctx;
    const char *saved = tt->curModName;
    if (expr->originModule) tt->curModName = *expr->originModule ? expr->originModule : NULL;
    LengthScope scope = {.tt = tt, .ctx = ctx, .params = params, .substitutions = args};
    if (params && params->len)
        expr = astExpandExpr(&(AstExpansion){.arena = tt->arena}, expr);
    /* A value name retains its existing meaning in [N]. Only a whole
     * dimension may select an enum domain, never part of arithmetic. */
    if (expr->kind == EX_IDENT &&
        (expr->typeArg || !lengthSlot(tt, expr->u.ident.name)->decl)) {
        Type *domain = dimensionType(&scope, expr);
        if (domain) {
            tt->curModName = saved;
            return enumDimension(&scope, expr, domain, item);
        }
    }
    bindCounts(&scope, &expr);
    tt->curModName = saved;
    if (scope.dependent) {
        tt->hasDependentBounds = true;
        Type *open = typeArray(tt->arena, -1, item);
        open->bound = arenaAlloc(tt->arena, sizeof *open->bound);
        *open->bound = (ArrayBound){expr, ctx};
        return open;
    }
    CxFoldEnv env = {.arena = tt->arena, .ctx = &scope, .lookup = lengthName};
    CxFold result = cxFoldExpr(&env, expr);
    if (result.status != CXF_OK) {
        ctxErrorAt(ctx, expr->line, expr->span,
                   "Array lengths must be fixed before native comptime calls run. "
                   "Use an integer, E.variants.len, S.fields.len or a payload-free enum E.",
                   "array length%s: %s", result.status == CXF_TRAP ? " would trap" : "", result.why);
    } else if (!result.value.isSigned && result.value.v > INT64_MAX) {
        ctxErrorAt(ctx, expr->line, expr->span, NULL, "array length is too large");
    } else if ((int64_t)result.value.v <= 0) {
        ctxErrorAt(ctx, expr->line, expr->span, NULL,
                   "array length must be positive, got %lld", (long long)result.value.v);
    } else return ttArray(tt, (int64_t)result.value.v, item);
    return ttError(tt);
}
