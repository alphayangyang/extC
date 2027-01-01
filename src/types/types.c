/* The type table: interning, resolving, equality, rendering, and widening.
 *
 * Sits between the parser and the checker. The parser produces type syntax only
 * (names and `TY_UNRESOLVED` nodes); this file turns that into interned types that
 * the checker compares by pointer, and it is the only place that knows how a type
 * is spelled in C. No inference happens here.
 */

#include <stdio.h>
#include <stdlib.h>
#include "types.h"
#include "editor.h"

#include <string.h>

/* ------------------------------------------------------------ built-in types */

/* Names of the built-in types, in the order they are interned; NULL-terminated. */
static const char *BUILTIN_NAMES[] = {
    "i8", "i16", "i32", "i64",
    "u8", "u16", "u32", "u64",
    "f32", "f64",
    "bool",
    NULL
};

/**
 * @brief Tell whether `name` is a builtin type name.
 *
 * @param name  Type name.
 * @return      `true` when it is a builtin type name.
 */
bool ttIsBuiltinName(const char *name) {
    for (size_t i = 0; BUILTIN_NAMES[i]; i++)
        if (strcmp(BUILTIN_NAMES[i], name) == 0) return true;
    return false;
}

/**
 * @brief Allocate a zero-initialized type node and record its kind and name.
 *
 * @param a     Arena that owns the new node.
 * @param kind  Type kind.
 * @param name  The node's name: the source name for a builtin type, the mangled name for a
 *              constructed type.
 * @return      The new node; every field other than the kind and the name is zero.
 */
static Type *mkType(Arena *a, TypeKind kind, const char *name) {
    Type *t = (Type *)arenaAllocZero(a, sizeof(Type));
    t->kind = kind;
    t->name = name;
    return t;
}

/**
 * @brief Build a type table and intern the builtin types, `void`, and the error type into it.
 *
 * @param a  Arena: owns this table and every type in it.
 * @param m  Module whose declarations are registered immediately; NULL registers nothing.
 * @return   The new table, ready to hand to `ttRegister` or `ttResolve`.
 */
TypeTable *ttNew(Arena *a, Module *m) {
    TypeTable *tt = (TypeTable *)arenaAllocZero(a, sizeof(TypeTable));
    tt->arena = a;
    vecInit(&tt->builtins, a, sizeof(void *));
    vecInit(&tt->structs, a, sizeof(void *));
    vecInit(&tt->tuples, a, sizeof(StructDef *));
    vecInit(&tt->enums, a, sizeof(void *));
    vecInit(&tt->sets, a, sizeof(TypeDef *));
    vecInit(&tt->transparent, a, sizeof(TypeDef *));
    vecInit(&tt->aliases, a, sizeof(Alias));
    vecInit(&tt->stagedMethods, a, sizeof(MethodInstance));
    vecInit(&tt->instances, a, sizeof(void *));
    vecInit(&tt->enumInstances, a, sizeof(void *));
    vecInit(&tt->viewShadows, a, sizeof(void *));
    vecInit(&tt->fnTypes, a, sizeof(void *));

    for (size_t i = 0; BUILTIN_NAMES[i]; i++)
        *(Type **)vecPush(&tt->builtins) = mkType(a, TY_BUILTIN, BUILTIN_NAMES[i]);

    tt->tNever = mkType(a, TY_NEVER, "never");
    tt->tVoid  = mkType(a, TY_VOID, "void");
    tt->tAny   = mkType(a, TY_ANY, "any");
    tt->tError = mkType(a, TY_ERROR, "<error>");

    if (m) ttRegister(tt, m);
    return tt;
}

/**
 * @brief Register one module's struct and enum declarations; names that already exist are
 * skipped.
 *
 * The prelude's declarations and the user files must land in one table: types are interned and
 * compared by pointer, and two tables would give the same `bool` two pointers, so every check
 * would report "bool is not bool"; `ttEquals`'s pointer comparison rests on exactly this.
 * Repeated calls are expected and have no side effects.
 *
 * @param tt  The type table to register into.
 * @param m   Module to read; NULL is ignored.
 */
void ttRegister(TypeTable *tt, Module *m) {
    if (!m) return;

    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        bool seen = false;
        for (size_t j = 0; j < tt->structs.len && !seen; j++)
            seen = strcmp((*(StructDef **)vecAt(&tt->structs, j))->name, sd->name) == 0;
        if (!seen) *(StructDef **)vecPush(&tt->structs) = sd;
    }
    for (size_t i = 0; i < m->types.len; i++) {
        TypeDef *td = *(TypeDef **)vecAt(&m->types, i);
        if (td->aliasTarget) {
            *(TypeDef **)vecPush(&tt->transparent) = td;
            continue;
        }
        if (td->members) {
            *(TypeDef **)vecPush(&tt->sets) = td;
            continue;
        }
        bool seen = false;
        for (size_t j = 0; j < tt->enums.len && !seen; j++)
            seen = strcmp((*(TypeDef **)vecAt(&tt->enums, j))->name, td->name) == 0;
        if (!seen) *(TypeDef **)vecPush(&tt->enums) = td;
        if (td->predicate) tt->hasValueDomains = true;
        if (td->sealed || td->predicate) tt->hasRestrictedValues = true;
    }
}

/**
 * @brief Get the one `void` type.
 *
 * @param tt  Type table.
 * @return    The table's `void` type.
 */
Type *ttVoid(TypeTable *tt)  { return tt->tVoid; }

Type *ttAny(TypeTable *tt)   { return tt->tAny; }

/**
 * @brief Get the error type: the result of a failed parse; it suppresses cascading
 * diagnostics.
 *
 * @param tt  Type table.
 * @return    The error type.
 */
Type *ttError(TypeTable *tt) { return tt->tError; }

/**
 * @brief Build (or reuse) a fixed-length array type `[n]elem`.
 *
 * Array types live in the instance table together with generic instances: both need a C struct
 * emitted, and codegen treats them the same way.
 *
 * @param tt    Type table.
 * @param n     Number of elements, a compile-time constant.
 * @param elem  Element type.
 * @return      The interned array type: equal length and element type yield the same pointer.
 */
Type *ttArray(TypeTable *tt, int64_t n, Type *elem) {
    return ttDomainArray(tt, n, elem, NULL);
}

/** @brief The sole optional type argument of an array is its enum domain.
 * It is never stored as part of the array value. */
Type *ttArrayDomain(Type *array) {
    return array && array->kind == TY_ARRAY && array->targs.len ?
           *(Type **)array->targs.data : NULL;
}

/** @brief Intern equal layouts separately when their index types differ. */
Type *ttDomainArray(TypeTable *tt, int64_t n, Type *elem, Type *domain) {
    for (size_t i = 0; i < tt->instances.len; i++) {
        Type *c = *(Type **)vecAt(&tt->instances, i);
        if (c->kind == TY_ARRAY && c->asize == n && ttEquals(c->inner, elem) &&
            ttEquals(ttArrayDomain(c), domain)) return c;
    }
    Type *t = (Type *)arenaAllocZero(tt->arena, sizeof(Type));
    t->kind = TY_ARRAY;
    t->asize = n;
    t->inner = elem;
    if (domain) {
        vecInit(&t->targs, tt->arena, sizeof(Type *));
        *(Type **)vecPush(&t->targs) = domain;
    }
    t->name = ttMangle(tt, t);
    *(Type **)vecPush(&tt->instances) = t;
    return t;
}

/**
 * @brief Intern a fixed-array type whose length is a `const` parameter.
 *
 * Kept apart from `ttArray` so a symbolic length can never be mistaken for a real one: the
 * length field is `-1` and the parameter's name is the identity. Two signatures that both write
 * `[N]T` share this node, and instantiation replaces it with a concrete `ttArray`.
 *
 * @param tt        Type table that owns the type.
 * @param lenParam  Name of the `const` parameter.
 * @param elem      Element type.
 * @return          The interned symbolic array type.
 */
Type *ttArraySym(TypeTable *tt, const char *lenParam, Type *elem) {
    for (size_t i = 0; i < tt->instances.len; i++) {
        Type *c = *(Type **)vecAt(&tt->instances, i);
        if (c->kind != TY_ARRAY || c->asize >= 0 || !c->param) continue;
        if (strcmp(c->param, lenParam) == 0 && ttEquals(c->inner, elem)) return c;
    }
    Type *t = (Type *)arenaAllocZero(tt->arena, sizeof(Type));
    t->kind = TY_ARRAY;
    t->asize = -1;
    t->param = lenParam;
    t->inner = elem;
    t->name = ttMangle(tt, t);
    *(Type **)vecPush(&tt->instances) = t;
    return t;
}

/**
 * @brief Build a `ref T` type.
 *
 * A reference is **deliberately not interned**: it is rare, and the caller sets `mut` /
 * `nullable` on it afterwards, so `ttEquals` compares them field by field instead.
 *
 * @param tt     Type table that owns the new type.
 * @param inner  The referenced type.
 * @return       A new read-only, non-nullable reference.
 */
Type *ttRef(TypeTable *tt, Type *inner) {
    Type *t = (Type *)arenaAllocZero(tt->arena, sizeof(Type));
    t->kind = TY_REF;
    t->inner = inner;
    return t;
}

/**
 * @brief Build a reference that copies `src`'s permission flags.
 *
 * Both `mut` and `nullable` are part of the type, so they must not be lost when a reference is
 * resolved or substituted.
 *
 * @param tt     Type table.
 * @param src    The reference type that provides the flags.
 * @param inner  The type the new reference points to.
 * @return       A reference carrying `src`'s `mut` and `nullable`.
 */
static Type *refLike(TypeTable *tt, Type *src, Type *inner) {
    Type *t = ttRef(tt, inner);
    t->mut = src->mut;
    t->nullable = src->nullable;
    return t;
}

/**
 * @brief Look up a registered type by name: builtins first, then structs, then enums.
 *
 * Only a **bare name** is looked up: when two modules export the same name both matches are
 * returned, and a caller that may not pick one has to count the matches itself (see
 * `ttResolve`).
 *
 * @param tt    Type table.
 * @param name  The name as written in the source, not the module-renamed name.
 * @return      That type; `NULL` when it was never registered. A struct's / enum's type node is
 *              built on first use and cached on its declaration.
 */
/**
 * @brief Look a bare name up, optionally ignoring the entry file's own declarations.
 *
 * The built-ins come first, then every declaration that belongs to the prelude (`reserved`)
 * or to a module (`modName` set), and last the entry file's own declarations. A name is
 * visible in one file only because a `use` line brought it there, and a flat name table
 * cannot express that -- `skipEntryFile` is how the caller asks for the module's view.
 *
 * @param tt            The type table.
 * @param name          The bare name, as written.
 * @param skipEntryFile Leave the entry file's declarations out of the search.
 * @return              The interned type, or NULL when nothing matches.
 */
static Type *ttFromNameFiltered(TypeTable *tt, const char *name, bool skipEntryFile) {
    if (strcmp(name, "void") == 0) return tt->tVoid;
    if (strcmp(name, "any") == 0) return tt->tAny;

    for (size_t i = 0; i < tt->builtins.len; i++) {
        Type *t = *(Type **)vecAt(&tt->builtins, i);
        if (strcmp(t->name, name) == 0) return t;
    }
    for (size_t i = 0; i < tt->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&tt->structs, i);
        if (skipEntryFile && sd->modName == NULL && !sd->reserved) continue;
        if (strcmp(sd->name, name) == 0) {
            if (!sd->type) {
                sd->type = mkType(tt->arena, TY_STRUCT, sd->name);
                sd->type->sdef = sd;
            }
            return sd->type;
        }
    }
    for (size_t i = 0; i < tt->enums.len; i++) {
        TypeDef *td = *(TypeDef **)vecAt(&tt->enums, i);
        if (skipEntryFile && td->modName == NULL && !td->reserved) continue;
        if (strcmp(td->name, name) == 0) {
            if (!td->type) {
                td->type = mkType(tt->arena, td->scalarName ? TY_BUILTIN : TY_ENUM, td->name);
                td->type->edef = td;
                if (td->scalarName) {
                    td->type->scalarBase = ttFromName(tt, td->scalarName);
                    td->type->scalarParent = td->representation ?
                        ttFromName(tt, td->representation->name) : td->type->scalarBase;
                }
            }
            return td->type;
        }
    }
    return NULL;
}

/** @brief A set can be named in a constraint, never as a value layout. */
TypeDef *ttSetDefinition(TypeTable *tt, const char *name) {
    if (!name) return NULL;
    for (size_t j = 0; j < tt->sets.len; ++j) {
        TypeDef *td = *(TypeDef **)vecAt(&tt->sets, j);
        if (tt->curModName && !td->modName) continue;
        if (td->isPrivate && td->modName != tt->curModName) continue;
        if (!strcmp(name, td->name)) return td;
    }
    return NULL;
}

/** @brief Match a module-renamed alias without falling through to another scope. */
static TypeDef *directAlias(TypeTable *tt, const char *name) {
    for (size_t i = 0; i < tt->transparent.len; ++i) {
        TypeDef *td = *(TypeDef **)vecAt(&tt->transparent, i);
        if (tt->curModName && *tt->curModName && !td->modName) continue;
        if (td->isPrivate && td->modName != tt->curModName) continue;
        if (!strcmp(td->name, name)) return td;
    }
    return NULL;
}

/** @brief A local type hides any imported alias of the same name. */
TypeDef *ttAliasDefinition(TypeTable *tt, const char *name) {
    if (!name || !tt->transparent.len) return NULL;
    TypeDef *td = directAlias(tt, name);
    if (td) return td;
    const char *resolved = ttTypeAlias(tt, name, NULL);
    if (!resolved || ttFromNameFiltered(tt, name, tt->curModName && *tt->curModName)) return NULL;
    return directAlias(tt, resolved);
}

/** @brief Expression lookup can only use names whose arguments are already fixed. */
static Type *knownAlias(TypeTable *tt, const char *name) {
    TypeDef *td = ttAliasDefinition(tt, name);
    return td && !td->typeParams.len ? td->type : NULL;
}

/**
 * @brief `ttFromName`, in the scope the checker is currently in.
 *
 * Inside a module body the entry file's declarations are not in scope, so they are skipped;
 * everywhere else this is exactly `ttFromName`. Keeping the distinction here, in the one
 * function the *resolver* uses, leaves the many direct `ttFromName` callers (which ask for
 * built-ins and prelude types by name) untouched.
 */
Type *ttFromNameScoped(TypeTable *tt, const char *name) {
    Type *t = ttFromNameFiltered(tt, name, tt->curModName && *tt->curModName);
    return t ? t : knownAlias(tt, name);
}

/**
 * @brief Look up a registered type by name, seeing every declaration including the entry file's.
 *
 * The scope-free entry point: callers that ask for a built-in or a prelude type by name keep
 * this behaviour, while the resolver (`ttResolve`) goes through `ttFromNameScoped`.
 */
Type *ttFromName(TypeTable *tt, const char *name) {
    Type *t = ttFromNameFiltered(tt, name, false);
    return t ? t : knownAlias(tt, name);
}

/** @brief Use only the imports visible in the declaration being checked.
 * Identical paths to one owner are coalesced during module loading. */
const char *ttTypeAlias(TypeTable *tt, const char *name, int *matches) {
    const char *target = NULL;
    bool opened = false;
    int count = 0;
    for (size_t i = 0; i < tt->aliases.len; ++i) {
        Alias *alias = vecAt(&tt->aliases, i);
        if (alias->importer != tt->curModName || (opened && !alias->opened) ||
            strcmp(alias->from, name)) continue;
        if (!opened && alias->opened) {
            opened = true;
            count = 0;
        }
        ++count;
        target = alias->to;
    }
    if (matches) *matches = count;
    return count == 1 ? target : NULL;
}

/* Use the same entry-file boundary as ttFromNameScoped. Qualified names
 * and imports require an explicit choice of module, never guess one. */
/** @brief Suggest an unambiguous, nearby type spelling in the current scope. */
static void suggestType(TypeTable *tt, Ctx *ctx, int before, Type *t, Vec *params) {
    if (ctx->diagCount != before + 1 || strlen(t->name) < 3) return;
    DiagChoice pick = {0};
    if (!t->targs.len) {
        for (size_t i = 0; params && i < params->len; i++) {
            const char *name = *(const char **)vecAt(params, i);
            if (diagOneEdit(t->name, name)) diagChoose(&pick, name);
        }
        for (size_t i = 0; BUILTIN_NAMES[i]; i++)
            if (diagOneEdit(t->name, BUILTIN_NAMES[i])) diagChoose(&pick, BUILTIN_NAMES[i]);
    }
    bool skipEntry = tt->curModName && *tt->curModName;
    for (size_t i = 0; i < tt->structs.len && !pick.ambiguous; i++) {
        StructDef *sd = *(StructDef **)vecAt(&tt->structs, i);
        if (sd->typeParams.len != t->targs.len || (!sd->reserved && (skipEntry || sd->modName))) continue;
        if (diagOneEdit(t->name, sd->name)) diagChoose(&pick, sd->name);
    }
    for (size_t i = 0; i < tt->enums.len && !pick.ambiguous; i++) {
        TypeDef *td = *(TypeDef **)vecAt(&tt->enums, i);
        if (td->typeParams.len != t->targs.len || (!td->reserved && (skipEntry || td->modName))) continue;
        if (diagOneEdit(t->name, td->name)) diagChoose(&pick, td->name);
    }
    diagSuggest(ctx, before, t->name, pick);
}

/** @brief Resolve nested type and constant arguments before dispatching on the outer declaration. */
Type *ttResolveArguments(TypeTable *tt, Ctx *ctx, Type *t, Vec *params) {
    Type *application = arenaAlloc(tt->arena, sizeof *application);
    *application = *t;
    vecInit(&application->targs, tt->arena, sizeof(Type *));
    for (size_t k = 0; k < t->targs.len; k++) {
        Type *arg = *(Type **)vecAt(&t->targs, k);
        arg = ttResolve(tt, ctx, arg, t->applicationLine, params);
        if (ttIsError(arg)) return tt->tError;
        *(Type **)vecPush(&application->targs) = arg;
    }
    return application;
}

/** @brief A short chain such as pair<T,T> can double its expansion at
 * each use. Bound the type tree that substitution and mangling would walk.
 * Stop at nominal declarations, whose fields are not part of the spelling. */
static bool aliasFits(Type *t, Vec *args, size_t *budget, unsigned depth) {
    if (!t) return true;
    if (t->kind == TY_PARAM && args && t->tpIndex >= 0 && (size_t)t->tpIndex < args->len)
        return aliasFits(*(Type **)vecAt(args, t->tpIndex), NULL, budget, depth);
    if (!*budget || depth > 256) return false;
    --*budget;
    if (!aliasFits(t->inner, args, budget, depth + 1) ||
        !aliasFits(t->ret, args, budget, depth + 1)) return false;
    Vec *items = t->kind == TY_FN ? &t->params : &t->targs;
    for (size_t j = 0; j < items->len; ++j)
        if (!aliasFits(*(Type **)vecAt(items, j), args, budget, depth + 1)) return false;
    return true;
}

/** @brief Resolve a target once in the declaring module, with only its own
 * type parameters visible. A reference is a real type constructor, so it
 * cannot end a cycle of abbreviations that has no nominal anchor. */
static Type *resolveAlias(TypeTable *tt, Ctx *ctx, TypeDef *td) {
    if (td->type) return td->type;
    Ctx *owner = td->ctx ? td->ctx : ctx;
    if (td->resolvingAlias || tt->aliasDepth >= 64) {
        ctxErrorAt(owner, td->line, td->nameSpan, NULL, td->resolvingAlias ?
                   "cyclic type alias `%s`" : "type alias chain exceeds 64 levels at `%s`",
                   td->srcName ? td->srcName : td->name);
        return tt->tError;
    }
    const char *saved = tt->curModName;
    tt->curModName = td->modName;
    td->resolvingAlias = true;
    ++tt->aliasDepth;
    td->type = ttResolve(tt, owner, td->aliasTarget, td->line, &td->typeParams);
    size_t budget = 65536;
    if (!aliasFits(td->type, NULL, &budget, 0)) {
        ctxErrorAt(owner, td->line, td->nameSpan, NULL, "excessive type alias expansion");
        td->type = tt->tError;
    }
    --tt->aliasDepth;
    td->resolvingAlias = false;
    tt->curModName = saved;
    return td->type;
}

/** @brief Diagnose unused aliases too. They never enter the enum or struct layout tables. */
bool ttBindAliases(TypeTable *tt, Ctx *ctx) {
    for (size_t i = 0; i < tt->transparent.len; ++i) {
        TypeDef *td = *(TypeDef **)vecAt(&tt->transparent, i);
        Ctx *owner = td->ctx ? td->ctx : ctx;
        if (ttFromNameFiltered(tt, td->name, false)) {
            ctxErrorAt(owner, td->line, td->nameSpan, NULL,
                       "alias `%s` conflicts with an existing type", td->srcName ? td->srcName : td->name);
            return false;
        }
        if (ttIsError(resolveAlias(tt, owner, td)) || owner->hasError) return false;
    }
    return true;
}

/** @brief Resolve arguments in the caller's scope, then substitute into the
 * declaration's checked target. No type node or method table belongs to the alias. */
static Type *applyAlias(TypeTable *tt, Ctx *ctx, TypeDef *td, Type *use, int line, Vec *params) {
    if (td->typeParams.len != use->targs.len) {
        ctxErrorAt(ctx, line, use->nameSpan, NULL, "alias `%s` expects %zu type argument(s), got %zu",
                   td->srcName ? td->srcName : td->name, td->typeParams.len, use->targs.len);
        return tt->tError;
    }
    Type *target = resolveAlias(tt, ctx, td);
    if (ttIsError(target)) return target;
    if (use->targs.len) {
        Vec args;
        vecInit(&args, tt->arena, sizeof(Type *));
        for (size_t j = 0; j < use->targs.len; ++j) {
            Type *arg = ttResolve(tt, ctx, *(Type **)vecAt(&use->targs, j), line, params);
            if (ttIsError(arg)) return arg;
            *(Type **)vecPush(&args) = arg;
        }
        size_t budget = 65536;
        if (!aliasFits(target, &args, &budget, 0)) {
            ctxErrorAt(ctx, line, use->nameSpan, NULL, "excessive type alias expansion");
            return tt->tError;
        }
        bool tuple = ttIsTuple(target);
        target = ttSubstitute(tt, target, &td->typeParams, &args);
        if (tuple && ttIsError(target)) {
            ctxErrorAt(ctx, line, use->nameSpan, "Use `unit` for an empty value.",
                       "tuple elements must have a value type");
            return target;
        }
        if (tt->checkTypeBounds) tt->checkTypeBounds(tt, ctx, target, line);
    }
    if (!use->mut) return target;
    if (ttIsViewType(target)) return ttViewMut(tt, target, true);
    if (target->kind == TY_REF) {
        Type *ref = refLike(tt, target, target->inner);
        ref->mut = true;
        return ref;
    }
    ctxErrorAt(ctx, line, use->nameSpan, NULL, "`mut` cannot qualify `%s`", use->name);
    return tt->tError;
}

static Type *resolveType(TypeTable *, Ctx *, Type *, int, Vec *);

/**
 * @brief Resolve a type the parser built into an interned type.
 *
 * A `TY_UNRESOLVED` name is first compared against the type parameters in scope, then against
 * the registered declarations; `TY_REF` keeps its own flags; a generic name with type arguments
 * becomes the corresponding instance.
 *
 * When two imported modules export the same bare name this is an error and never a pick: all
 * matches are counted and the diagnostic asks for `module::Name`. Picking the first would
 * silently bind the wrong type -- a program that compiles with the wrong type is worse than a
 * rejection.
 *
 * @param tt      Type table.
 * @param ctx     Context that receives diagnostics.
 * @param t       The type node the parser built.
 * @param line    Which line the diagnostic is attributed to.
 * @param params  Type parameter names in scope; NULL or empty means "not in a generic
 *                declaration".
 * @return        The interned type. On failure an error is reported and the error type is
 *                returned, so the caller keeps checking without producing cascading errors.
 */
Type *ttResolve(TypeTable *tt, Ctx *ctx, Type *t, int line, Vec *params) {
    Type *r = resolveType(tt, ctx, t, line, params);
    if (ctx && ctx->editor && t && t->nameSpan.end && r) {
        TypeDef *decl = t->kind == TY_UNRESOLVED ? ttAliasDefinition(tt, t->name) : NULL;
        if (!decl) decl = r->edef;
        if (!decl && !r->sdef) return r;
        Ctx *home = decl ? decl->ctx : r->sdef->ctx;
        SourceSpan span = decl ? decl->nameSpan : r->sdef->nameSpan;
        const char *full = decl ? decl->name : r->sdef->name;
        const char *base = strrchr(full, '$');
        const char *name = base ? base + 1 : full;
        ExtcLocation at = editorLocation(ctx, t->nameSpan, name);
        ExtcLocation def = editorLocation(home, span, name);
        if (at.path && def.path)
            ctx->editor->emit(ctx->editor->user, &(ExtcFact){.kind=EC_USE, .site=at,
                .definition=def, .name=name, .detail=name});
    }
    return r;
}

/** @brief Identify the compiler's private constructor, never a user record with similar fields. */
bool ttIsTuple(Type *t) {
    return t && t->kind == TY_GENERIC && t->sdef && t->sdef->type && t->sdef->type->tupleSyntax;
}

/** @brief Reuse ordinary record layout, substitution, transfer and GC handling.
 * Keep these definitions out of module lookup and method registration. */
static StructDef *tupleConstructor(TypeTable *tt, size_t count) {
    for (size_t i = 0; i < tt->tuples.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&tt->tuples, i);
        if (sd->fields.len == count) return sd;
    }
    Arena *a = tt->arena;
    StructDef *sd = arenaAllocZero(a, sizeof(*sd));
    sd->name = arenaPrintf(a, "__extc_tuple%zu", count);
    sd->reserved = true;
    sd->type = mkType(a, TY_STRUCT, sd->name);
    sd->type->sdef = sd;
    sd->type->tupleSyntax = true;
    vecInit(&sd->typeParams, a, sizeof(const char *));
    vecInit(&sd->fields, a, sizeof(FieldDef *));
    vecInit(&sd->methods, a, sizeof(FuncDef *));
    vecInit(&sd->conversions, a, sizeof(FuncDef *));
    for (size_t i = 0; i < count; i++) {
        const char *param = arenaPrintf(a, "__extc_slot%zu", i + 1);
        *(const char **)vecPush(&sd->typeParams) = param;
        FieldDef *field = arenaAllocZero(a, sizeof(*field));
        field->name = arenaPrintf(a, "_%zu", i + 1);
        field->type = typeParam(a, param, (int)i);
        *(FieldDef **)vecPush(&sd->fields) = field;
    }
    *(StructDef **)vecPush(&tt->tuples) = sd;
    return sd;
}

/** @brief One shared product family per type table. The empty value uses unit. */
Type *ttTuple(TypeTable *tt, Vec *args) {
    if (!args || !args->len) return tt->tError;
    for (size_t i = 0; i < args->len; i++) {
        Type *arg = *(Type **)vecAt(args, i);
        if (!arg || ttIsError(arg) || arg->kind == TY_VOID || arg->kind == TY_NEVER ||
            arg->kind == TY_VALUE) return tt->tError;
    }
    return ttGeneric(tt, tupleConstructor(tt, args->len), args);
}

/** @brief Resolve one type node, passing nested references through ttResolve. */
static Type *resolveType(TypeTable *tt, Ctx *ctx, Type *t, int line, Vec *params) {
    if (!t) return NULL;

    if (t->applicationLine) {
        Type *application = ttResolveArguments(tt, ctx, t, params);
        if (ttIsError(application)) return tt->tError;
        if (ttArgsHaveParam(&application->targs)) return application;
        if (tt->apply) return tt->apply(tt->applications, ctx, application);
        ctxErrorAt(ctx, t->applicationLine, t->nameSpan, NULL, "a type procedure is unavailable here");
        return tt->tError;
    }
    if (t->projection) {
        ctxError(ctx, line, 0, NULL, "type projection requires a selected descriptor or concrete type");
        return tt->tError;
    }
    if (t->kind == TY_VALUE && t->inner && t->inner->kind == TY_UNRESOLVED)
        return ttValueArg(tt, ttResolve(tt, ctx, t->inner, line, params), t->number);

    switch (t->kind) {
        case TY_UNRESOLVED: {
            if (t->tupleSyntax) {
                if (t->mut) {
                    ctxErrorAt(ctx, line, t->nameSpan, "Use a writable binding or `mut ref`.",
                               "`mut` cannot qualify a tuple");
                    return tt->tError;
                }
                Vec args;
                vecInit(&args, tt->arena, sizeof(Type *));
                for (size_t i = 0; i < t->targs.len; i++) {
                    Type *part = *(Type **)vecAt(&t->targs, i);
                    Type *arg = ttResolve(tt, ctx, part, line, params);
                    if (ttIsError(arg)) return tt->tError;
                    *(Type **)vecPush(&args) = arg;
                }
                Type *product = ttTuple(tt, &args);
                if (ttIsError(product))
                    ctxErrorAt(ctx, line, t->nameSpan, "Use `unit` for an empty value.",
                               "tuple elements must have a value type");
                return product;
            }
            if (ctx && t->name && !strcmp(t->name, "never")) {
                ctxErrorAt(ctx, line, t->nameSpan, NULL, "`never` is only supported as a function result");
                return tt->tError;
            }
            /* A type parameter in scope wins over every declaration. */
            if (params) {
                for (size_t i = 0; i < params->len; i++) {
                    if (strcmp(*(const char **)vecAt(params, i), t->name) == 0)
                        return typeParam(tt->arena, t->name, (int)i);
                }
            }

            /* A name mangled for a module is reachable through the alias table
             * (`pair` -> `liba$pair`), and only after the plain lookup failed, so the
             * precedence of this file, the built-ins, and the prelude is unchanged. */
            /* Inside a module body the entry file's declarations are not in scope: without
             * the scope test a program declaring `struct buf` would capture the `buf` that
             * `std::data::vector` imported, and the library's own body would not resolve. */
            TypeDef *alias = ttAliasDefinition(tt, t->name);
            if (alias) return applyAlias(tt, ctx, alias, t, line, params);
            const char *nm0 = t->name;
            if (!ttFromNameScoped(tt, nm0)) {
                int nHit;
                const char *hit = ttTypeAlias(tt, nm0, &nHit);
                if (nHit >= 2) {
                    ctxErrorAt(ctx, line, t->nameSpan,
                             "More than one imported module exports this name, so a bare name"
                             " cannot say which one you mean. Write `module::Name`.",
                             "ambiguous type `%s` -- %d modules export it, write `module::%s`",
                             t->name, nHit, t->name);
                    return tt->tError;
                }
                if (nHit == 1) nm0 = hit;
            }
            Type *base = ttFromNameScoped(tt, nm0);
            if (!base) {
                if (ttSetDefinition(tt, nm0)) {
                    ctxErrorAt(ctx, line, t->nameSpan, "Use the set as a bound on a type parameter.",
                               "type set %s has no value representation", t->name);
                    return tt->tError;
                }
                int before = ctx->diagCount;
                ctxErrorAt(ctx, line, t->nameSpan,
                         "built-in types: i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool str void",
                         "unknown type `%s`", t->name);
                suggestType(tt, ctx, before, t, params);
                return tt->tError;
            }

            /* A name with type arguments denotes a generic instance. */
            if (t->targs.len > 0) {
                /* Generic enum (`option<i64>`): payload types are substituted at
                 * each use site, so the declaration itself stays generic. */
                if (base->kind == TY_ENUM && base->edef) {
                    if (base->edef->typeParams.len != t->targs.len) {
                        ctxErrorAt(ctx, line, t->nameSpan, NULL,
                                 "`%s` expects %zu type argument(s), got %zu",
                                 t->name, base->edef->typeParams.len, t->targs.len);
                        return tt->tError;
                    }
                    Vec eargs;
                    vecInit(&eargs, tt->arena, sizeof(void *));
                    for (size_t i = 0; i < t->targs.len; i++)
                        *(Type **)vecPush(&eargs) =
                            ttResolve(tt, ctx, *(Type **)vecAt(&t->targs, i), line, params);
                    /* ?R where R aliases a reference has the same nullable
                     * pointer representation as ?ref T. option<R> stays explicit. */
                    if (t->optionalSyntax && eargs.len == 1) {
                        Type *inner = *(Type **)vecAt(&eargs, 0);
                        Type *syntax = *(Type **)vecAt(&t->targs, 0);
                        if (inner->kind == TY_REF && syntax->kind == TY_UNRESOLVED &&
                            ttAliasDefinition(tt, syntax->name)) {
                            Type *r = refLike(tt, inner, inner->inner);
                            r->nullable = true;
                            r->mut |= t->mut;
                            return r;
                        }
                    }
                    Type *sum = ttEnumGeneric(tt, base->edef, &eargs);
                    if (base->edef->bounds && tt->checkTypeBounds) tt->checkTypeBounds(tt, ctx, sum, line);
                    return sum;
                }
                if (base->kind != TY_STRUCT || !base->sdef) {
                    ctxErrorAt(ctx, line, t->nameSpan, NULL,
                             "`%s` is not a generic type, so it takes no type arguments",
                             t->name);
                    return tt->tError;
                }
                /* `coroutine<T>` is shorthand for "request and response are the same type";
                 * `coroutine<A, B>` is the general form, where `A` is sent to it and `B` is
                 * what it yields. The parameter is **not** padded to two here: an instance's C
                 * name is computed from the arguments as written, and padding would rename the
                 * product. The parameter reader takes "the last argument is the response
                 * type". */
                bool coroMarker = base->sdef->name && strcmp(base->sdef->name, "coroutine") == 0;
                if (base->sdef->typeParams.len != t->targs.len
                    && !(coroMarker && base->sdef->typeParams.len == 2 && t->targs.len == 1)) {
                    ctxErrorAt(ctx, line, t->nameSpan, NULL,
                             "`%s` expects %zu type argument(s), got %zu",
                             t->name, base->sdef->typeParams.len, t->targs.len);
                    return tt->tError;
                }
                Vec args;
                vecInit(&args, tt->arena, sizeof(void *));
                for (size_t i = 0; i < t->targs.len; i++)
                    *(Type **)vecPush(&args) =
                        ttResolve(tt, ctx, *(Type **)vecAt(&t->targs, i), line, params);
                Type *g = ttGeneric(tt, base->sdef, &args);
                if (base->sdef->bounds && tt->checkTypeBounds) tt->checkTypeBounds(tt, ctx, g, line);
                if (t->mut) {
                    /* `mut slice<T>`: only a view has a writable form. Elsewhere
                     * `mut` would mean deep mutability - a larger concept that is
                     * deliberately not implemented, so it is rejected outright. */
                    if (!ttIsViewType(g)) {
                        ctxErrorAt(ctx, line, t->nameSpan,
                                 "`mut` on a type means \"the references inside are writable\", "
                                 "which only makes sense for a view. Everything else is written "
                                 "through a `mut ref` or a `var` binding.",
                                 "`mut` cannot qualify `%s`", t->name);
                        return tt->tError;
                    }
                    return ttViewMut(tt, g, true);
                }
                return g;
            }

            if (base->kind == TY_STRUCT && base->sdef && base->sdef->typeParams.len > 0) {
                ctxErrorAt(ctx, line, t->nameSpan,
                         "a generic needs explicit type arguments, e.g. `Pair<i32, i32>`",
                         "`%s` is generic and needs type arguments", t->name);
                return tt->tError;
            }
            if (base->kind == TY_ENUM && base->edef && base->edef->typeParams.len > 0) {
                ctxErrorAt(ctx, line, t->nameSpan,
                         "a generic needs explicit type arguments, e.g. `Pair<i32, i32>`",
                         "`%s` is generic and needs type arguments", t->name);
                return tt->tError;
            }
            return base;
        }
        case TY_REF:
            return refLike(tt, t, ttResolve(tt, ctx, t->inner, line, params));
        case TY_ARRAY: {
            Type *e = ttResolve(tt, ctx, t->inner, line, params);
            if (t->bound) return ttResolveBound(tt, t, e, params, NULL);
            if (t->asize < 0 && t->param) return ttArraySym(tt, t->param, e);
            return ttDomainArray(tt, t->asize, e, ttArrayDomain(t));
        }
        /* `fn(A, B) -> R` as the parser wrote it: resolve both halves, then intern through
         * `ttFn`. A name in scope resolves to a type parameter exactly as it does anywhere else,
         * so a template's callback type is `fn(T) -> T` and stays uninterned until instantiation. */
        case TY_FN: {
            if (t->macroSignature) {
                if (ctx) ctxError(ctx, line, 0, NULL, "macro parameters have no runtime representation");
                return ttError(tt);
            }
            Vec np;
            vecInit(&np, tt->arena, sizeof(void *));
            for (size_t i = 0; i < t->params.len; i++)
                *(Type **)vecPush(&np) =
                    ttResolve(tt, ctx, *(Type **)vecAt(&t->params, i), line, params);
            Type *fr = ttFn(tt, &np, ttResolve(tt, ctx, t->ret, line, params));

            /* MIR builds a typed adapter for internal callback values.
             * Check foreign compatibility only when a value crosses that
             * boundary. */
            if (ctx) {
                if (fr->ret && fr->ret->kind == TY_NEVER)
                    ctxError(ctx, line, 0, NULL, "a function returning `never` requires a direct call");
                for (size_t i = 0; i < fr->params.len; ++i) {
                    Type *pt = *(Type **)vecAt(&fr->params, i);
                    if (pt && (pt->kind == TY_VOID || pt->kind == TY_NEVER))
                        ctxError(ctx, line, 0, NULL, "`fn` argument %zu requires a value type", i+1);
                }
            }
            return fr;
        }
                /* kind-default: a kind not listed above carries no unresolved name: the parser only ever builds UNRESOLVED / REF / ARRAY, and every other kind is already interned. A new *syntactic* shape must get a case here, not a default. */
default:
            return t;
    }
}

/* ------------------------------------------------------------------- generics */

/**
 * @brief Tell whether `t` is the type parameter named `name`.
 *
 * @param t     The type to inspect.
 * @param name  Type parameter name.
 * @return      `true` when it is.
 */
bool ttIsParam(Type *t, const char *name) {
    return t && t->kind == TY_PARAM && t->param && name && strcmp(t->param, name) == 0;
}

/**
 * @brief Name a type the way the user writes it (`io::reader`), not by its renamed C name
 * (`io$reader`).
 *
 * @param srcName  The source qualified name the module declaration recorded; NULL or empty for a
 *                 root file declaration.
 * @param name     The name to show when no source name was recorded.
 * @return         `srcName` when set, else `name`, else `"?"` -- never NULL.
 */
const char *ttDispName(const char *srcName, const char *name) {
    return (srcName && *srcName) ? srcName : (name ? name : "?");
}

/**
 * @brief Render a type recursively into a C identifier.
 *
 * @param tt  Type table, also used as the arena for the generated string.
 * @param t   The type to render; NULL renders as `void`.
 * @return    The C identifier: `Pair<i32, u8>` becomes `Pair_i32_u8`; references, arrays, and
 *            function types each get their own prefix, so different types cannot collide.
 */
const char *ttMangle(TypeTable *tt, Type *t) {
    if (!t) return "void";
    switch (t->kind) {
        case TY_REF:
            return arenaPrintf(tt->arena, "Ref_%s", ttMangle(tt, t->inner));
        case TY_ARRAY:
            if (ttArrayDomain(t)) {
                const char *index = ttMangle(tt, ttArrayDomain(t));
                return arenaPrintf(tt->arena, "array_E%zu_%s_%s", strlen(index), index, ttMangle(tt, t->inner));
            }
            if (t->asize < 0 && t->param)
                return arenaPrintf(tt->arena, "array_P%s_%s", t->param,
                                   ttMangle(tt, t->inner));
            return arenaPrintf(tt->arena, "array_%lld_%s",
                               (long long)t->asize, ttMangle(tt, t->inner));
        case TY_GENERIC: {
            Buf b;
            bufInit(&b, tt->arena);
            bufPuts(&b, t->sdef->name);
            for (size_t i = 0; i < t->targs.len; i++) {
                Type *arg = *(Type **)vecAt(&t->targs, i);
                const char *name = ttMangle(tt, arg);
                bufPutc(&b, '_');
                if (ttIsTuple(t))
                    bufPrintf(&b, "%c%c%zu_", arg->mut ? 'm' : 'r', arg->nullable ? 'q' : 'n', strlen(name));
                bufPuts(&b, name);
            }
            return bufCstr(&b);
        }
        case TY_PARAM: return t->param;
        case TY_VALUE:
            if (t->staticBytes) {
                Buf key;
                bufInit(&key, tt->arena);
                bufPuts(&key, "bytes_");
                for (int64_t j = 0; j < t->number; ++j)
                    bufPrintf(&key, "%02x", (unsigned)t->staticBytes[j]);
                return bufCstr(&key);
            }
            return arenaPrintf(tt->arena, "%s_%s%llu", t->inner->name,
                               t->number < 0 ? "neg" : "", (unsigned long long)
                               (t->number < 0 ? 0 - (uint64_t)t->number : (uint64_t)t->number));
        case TY_NEVER: return "never";
        case TY_VOID:  return "void";
        case TY_ANY: return "any";
        case TY_ERROR: return "Error";
        case TY_FN: {
            /* The name of the C **typedef** that stands for this signature (`extc_fn_i64__i64`).
             * A function type cannot be spelled as a prefix of a declaration the way every other
             * type here can: C wraps the declared name *inside* the pointer declarator
             * (`int64_t (*f)(int64_t)`), so the name has to be introduced by a typedef first and
             * the type text is then just that name.
             *
             * `__` separates the parts because a mangle already joins its own pieces with a single
             * `_` (`pair_i32_u8`), so one `_` would read as part of a name. Two signatures could
             * still collide if a type name itself contained `__`; codegen refuses that case by name
             * instead of emitting two different typedefs under one name. */
            Buf b;
            bufInit(&b, tt->arena);
            bufPuts(&b, "extc_fn_");
            bufPuts(&b, ttMangle(tt, t->ret));
            for (size_t i = 0; i < t->params.len; i++) {
                bufPuts(&b, "__");
                bufPuts(&b, ttMangle(tt, *(Type **)vecAt(&t->params, i)));
            }
            return bufCstr(&b);
        }
                /* kind-default: a kind not listed above has no structure to mangle -- it is an interned name (builtin, struct, payload-free enum), so its own name is already unique. A constructed kind must never land here: `Pair<i32>` and `Pair<u8>` would mangle alike. */
default:       return t->name ? t->name : "?";
    }
}

/**
 * @brief Tell whether a type mentions a type parameter at any depth.
 *
 * Rules that depend on a parameter cannot be decided inside a generic body and have to wait
 * until the function body is instantiated; missing one `true` here makes a template be checked
 * as a concrete type.
 *
 * @param t  The type to inspect.
 * @return   `true` when `t` is a type parameter, or contains one inside a reference, array,
 *           generic argument, function signature, or enum instance.
 */
bool ttHasParam(Type *t) {
    if (!t) return false;
    if (t->applicationLine) return ttArgsHaveParam(&t->targs);
    if (t->kind == TY_PARAM) return true;
    if (t->kind == TY_REF) return ttHasParam(t->inner);
    /* Arrays must be walked: an array of a type parameter (`[2]box<T>`) is interned
     * unconditionally, because arrays do not go through `ttGeneric`'s "concrete only" rule.
     * Missing this case lets a **provisional** type into `tt->instances`, and from there into
     * the unit list, whose struct definition names an undefined `box_T`. */
    if (t->kind == TY_ARRAY) return t->asize < 0 || ttHasParam(t->inner);
    /* A function type can carry a parameter through its signature (`fn(T) -> T` inside a
     * template), so both halves are inspected. Missing this would let a rule that depends on the
     * parameter be decided as if the signature were concrete. */
    if (t->kind == TY_FN) return ttHasParam(t->ret) || ttArgsHaveParam(&t->params);
    return (t->kind == TY_GENERIC || t->kind == TY_ENUM) && ttArgsHaveParam(&t->targs);
}

/**
 * @brief Check whether a type argument list still depends on a template parameter.
 *
 * @param args  Type arguments, including nested types.
 * @return      True for a provisional instance that must await substitution.
 */
bool ttArgsHaveParam(Vec *args) {
    for (size_t j = 0; j < args->len; j++)
        if (ttHasParam(*(Type **)vecAt(args, j))) return true;
    return false;
}

/**
 * @brief Build (or reuse) a generic struct instance `sd<args...>`.
 *
 * Only a **fully concrete** instance is interned, and only such an instance needs C emitted: the
 * `Pair<A, B>` built while checking a template holds type parameters, that instance only serves
 * type comparison, and interning it would make codegen emit C for `Box_T_set`.
 *
 * @param tt    Type table.
 * @param sd    Generic struct declaration.
 * @param args  Resolved type arguments, one per declared parameter.
 * @return      The interned instance: the same declaration plus equal arguments always yields
 *              the same pointer.
 */
Type *ttGeneric(TypeTable *tt, StructDef *sd, Vec *args) {
    bool concrete = !ttArgsHaveParam(args);
    if (concrete) {
        for (size_t i = 0; i < tt->instances.len; i++) {
            Type *c = *(Type **)vecAt(&tt->instances, i);
            if (c->sdef != sd || c->targs.len != args->len) continue;
            bool same = true;
            for (size_t j = 0; j < args->len; j++) {
                if (!ttEquals(*(Type **)vecAt(&c->targs, j), *(Type **)vecAt(args, j))) {
                    same = false;
                    break;
                }
            }
            if (same) return c;
        }
    }

    Type *t = (Type *)arenaAllocZero(tt->arena, sizeof(Type));
    t->kind = TY_GENERIC;
    t->sdef = sd;
    vecInit(&t->targs, tt->arena, sizeof(void *));
    for (size_t j = 0; j < args->len; j++)
        *(Type **)vecPush(&t->targs) = *(Type **)vecAt(args, j);
    t->name = ttMangle(tt, t);
    if (concrete) *(Type **)vecPush(&tt->instances) = t;
    return t;
}

/**
 * @brief Build (or reuse) a function type `fn(params...) -> ret`.
 *
 * It is interned only when every part is concrete, by the same rule as `ttGeneric`: checking a
 * template builds `fn(T) -> T`, which only serves type comparison and must not be emitted as C.
 *
 * A function type's C spelling is a **typedef name**, not a declarator: this compiler writes
 * types as declaration prefixes, while C function pointers wrap the name inside
 * (`int64_t (*)(int64_t)` is a type, `int64_t (*f)(int64_t)` is not "a type plus a name"). The
 * name comes from `ttMangle` and codegen emits the typedef.
 *
 * @param tt      Type table.
 * @param params  Resolved parameter types, in order (`Type *` elements); the vector is copied.
 * @param ret     Resolved return type; NULL reads as `void`.
 * @return        The interned function type: the same signature always yields the same pointer.
 */
Type *ttFn(TypeTable *tt, Vec *params, Type *ret) {
    if (!ret) ret = tt->tVoid;
    bool concrete = !ttHasParam(ret) && !ttArgsHaveParam(params);

    if (concrete) {
        for (size_t i = 0; i < tt->fnTypes.len; i++) {
            Type *c = *(Type **)vecAt(&tt->fnTypes, i);
            if (c->params.len != params->len) continue;
            if (!ttEquals(c->ret, ret)) continue;
            bool same = true;
            for (size_t j = 0; j < params->len && same; j++)
                same = ttEquals(*(Type **)vecAt(&c->params, j), *(Type **)vecAt(params, j));
            if (same) return c;
        }
    }

    Type *t = (Type *)arenaAllocZero(tt->arena, sizeof(Type));
    t->kind = TY_FN;
    t->ret  = ret;
    vecInit(&t->params, tt->arena, sizeof(void *));
    for (size_t i = 0; i < params->len; i++)
        *(Type **)vecPush(&t->params) = *(Type **)vecAt(params, i);
    t->name = ttMangle(tt, t);
    if (concrete) *(Type **)vecPush(&tt->fnTypes) = t;
    return t;
}

/**
 * @brief Build (or reuse) a generic enum instance `td<args...>` (`option<i64>`).
 *
 * Same shape as `ttGeneric`, with two differences:
 *   1. The owner is a `TypeDef` (`edef`) rather than a `StructDef`, so instances are interned in
 *      their own `enumInstances` table.
 *   2. Payload types are **not** substituted here. Variant payloads are written on the
 *      `TypeDef` (`some(T)`), and at each use site `t->targs` is substituted against
 *      `edef->typeParams`, so one `TypeDef` serves every instance and an instance is only "a
 *      name plus arguments". Codegen turns the instance into a substitution context, and the
 *      payload's C type falls out by itself.
 *
 * @param tt    Type table.
 * @param td    Generic enum declaration.
 * @param args  Resolved type arguments, one per declared parameter.
 * @return      The interned instance; when the arguments mention type parameters, an instance
 *              used only inside templates (that one is not interned).
 */
Type *ttEnumGeneric(TypeTable *tt, TypeDef *td, Vec *args) {
    bool concrete = !ttArgsHaveParam(args);
    if (concrete) {
        for (size_t i = 0; i < tt->enumInstances.len; i++) {
            Type *c = *(Type **)vecAt(&tt->enumInstances, i);
            if (c->edef != td || c->targs.len != args->len) continue;
            bool same = true;
            for (size_t j = 0; j < args->len; j++)
                if (!ttEquals(*(Type **)vecAt(&c->targs, j), *(Type **)vecAt(args, j))) { same = false; break; }
            if (same) return c;
        }
    }

    Type *t = (Type *)arenaAllocZero(tt->arena, sizeof(Type));
    t->kind = TY_ENUM;
    t->edef = td;
    vecInit(&t->targs, tt->arena, sizeof(void *));
    for (size_t j = 0; j < args->len; j++)
        *(Type **)vecPush(&t->targs) = *(Type **)vecAt(args, j);

    Buf b;
    bufInit(&b, tt->arena);
    bufPuts(&b, td->name);
    for (size_t j = 0; j < t->targs.len; j++) {
        bufPutc(&b, '_');
        bufPuts(&b, ttMangle(tt, *(Type **)vecAt(&t->targs, j)));
    }
    t->name = bufCstr(&b);

    if (concrete) *(Type **)vecPush(&tt->enumInstances) = t;
    return t;
}

/**
 * @brief Get a view instance's writable shadow (`mut slice<T>`).
 *
 * A shadow replaces a second instance because the writable view and the read-only view are
 * **the same C struct** -- same layout, same name, same method set, differing only in the
 * permission the checker sees. The shadow therefore shares `base`'s C name and does not enter
 * the instance table, and codegen emits one struct for both. That is how `mut` stays a
 * qualifier instead of becoming a second type.
 *
 * @param tt    Type table.
 * @param base  The read-only view instance.
 * @param mut   When false, `base` is returned unchanged.
 * @return      `base`'s shadow instance, built on first use and reused afterwards; a type that
 *              is not a generic instance (and therefore not a view) is returned unchanged.
 */
Type *ttViewMut(TypeTable *tt, Type *base, bool mut) {
    if (!mut || !base || base->kind != TY_GENERIC) return base;
    if (base->mut) return base;
    for (size_t i = 0; i < tt->viewShadows.len; i++) {
        Type *s = *(Type **)vecAt(&tt->viewShadows, i);
        if (s->inner == base) return s;          /* `inner` records which view this shadows */
    }
    Type *t = (Type *)arenaAllocZero(tt->arena, sizeof(Type));
    t->kind  = TY_GENERIC;
    t->sdef  = base->sdef;
    t->targs = base->targs;
    t->name  = base->name;                       /* deliberately the same C name */
    t->inner = base;
    t->mut   = true;
    *(Type **)vecPush(&tt->viewShadows) = t;
    return t;
}

/**
 * @brief Drop `mut` from a view type: writable view -> read-only view.
 *
 * The recursion is the point: the element type loses `mut` as well, so
 * `mut slice<mut slice<T>>` can be used wherever a read-only `slice<slice<T>>` is expected. The
 * recursion is safe because `mut` is a permission and not layout: `slice<mut slice<i32>>` and
 * `slice<slice<i32>>` are the same C struct (both called `slice_slice_i32`, `mut` never appears
 * in a C type), and moving bytes between them makes no difference.
 *
 * The other direction (read-only -> writable) is never allowed: no code can conjure a permission
 * out of nothing.
 *
 * @param tt  Type table.
 * @param t   The type to strip.
 * @return    The read-only form of `t`; `t` itself when nothing changed.
 */
Type *ttViewReadonly(TypeTable *tt, Type *t) {
    if (!t || t->kind != TY_GENERIC || !t->sdef) return t;

    /* Recurse into the arguments first: even a read-only outer view may hold a
     * writable element (`slice<mut slice<T>>`). */
    bool argChanged = false;
    Vec args;
    vecInit(&args, tt->arena, sizeof(void *));
    for (size_t i = 0; i < t->targs.len; i++) {
        Type *a  = *(Type **)vecAt(&t->targs, i);
        Type *na = ttViewReadonly(tt, a);
        if (na != a) argChanged = true;
        *(Type **)vecPush(&args) = na;
    }

    if (t->mut) return ttGeneric(tt, t->sdef, &args);     /* shadow -> plain instance */
    if (argChanged) return ttGeneric(tt, t->sdef, &args);
    return t;
}

/**
 * @brief Substitute concrete types for the type parameters in `t`.
 *
 * Used by monomorphization: every `params[i]` occurring in `t` becomes `args[i]`, recursing
 * through references, arrays, generic arguments, function signatures, and enum instances. The
 * references rebuilt this way keep their `mut` and `nullable` flags, because they are part of
 * the type.
 *
 * @param tt      Type table.
 * @param t       The type to substitute into.
 * @param params  Type parameter names, by position (`const char *` elements).
 * @param args    The concrete type for each name, positionally corresponding to `params`
 *                (`Type *` elements).
 * @return        `t` with the parameters replaced; when there is nothing to do (no parameters,
 *                no arguments, or `params` does not contain the name) `t` is returned unchanged.
 */
Type *ttSubstitute(TypeTable *tt, Type *t, Vec *params, Vec *args) {
    if (!t || !params || params->len == 0 || !args) return t;
    if (t->applicationLine) {
        Type *app = arenaAlloc(tt->arena, sizeof *app);
        *app = *t;
        vecInit(&app->targs, tt->arena, sizeof(Type *));
        for (size_t i = 0; i < t->targs.len; i++) {
            Type *arg = ttSubstitute(tt, *(Type **)vecAt(&t->targs, i), params, args);
            if (ttIsError(arg)) return tt->tError;
            *(Type **)vecPush(&app->targs) = arg;
        }
        if (ttArgsHaveParam(&app->targs)) return app;
        return tt->apply ? tt->apply(tt->applications, NULL, app) : tt->tError;
    }

    switch (t->kind) {
        case TY_PARAM:
            for (size_t i = 0; i < params->len && i < args->len; i++) {
                if (strcmp(*(const char **)vecAt(params, i), t->param) == 0)
                    return *(Type **)vecAt(args, i);
            }
            /* `coroutine<T>` is **shorthand** for "request and response are the same type": the
             * marker declares two type parameters and the instance supplies only one (the only
             * "too few arguments" case the count check lets through), so the response type B
             * falls back to A. Every other generic's argument count mismatch is rejected during
             * type resolution, so this does not paper over any other type. */
            if (params->len == 2 && args->len == 1) return *(Type **)vecAt(args, 0);
            return t;
        case TY_REF:
            return refLike(tt, t, ttSubstitute(tt, t->inner, params, args));
        case TY_ARRAY: {
            Type *inner = ttSubstitute(tt, t->inner, params, args);
            if (t->bound) return ttResolveBound(tt, t, inner, params, args);
            if (t->asize >= 0 || !t->param)
                return ttDomainArray(tt, t->asize, inner, ttArrayDomain(t));
            /* The length is a `const` parameter: its argument is the array type the caller passed
             * (`[3]f64`), so the concrete length comes from there while the element type comes from
             * this type. A missing or non-array binding leaves the type symbolic, and the checker
             * reports that the length could not be inferred. */
            for (size_t i = 0; i < params->len; i++) {
                if (strcmp(*(const char **)vecAt(params, i), t->param) != 0) continue;
                Type *b = (i < args->len) ? *(Type **)vecAt(args, i) : NULL;
                if (b && b->kind == TY_VALUE && b->number > 0) return ttArray(tt, b->number, inner);
                if (b && b->kind == TY_ARRAY && b->asize >= 0) return ttArray(tt, b->asize, inner);
                break;
            }
            return ttArraySym(tt, t->param, inner);
        }
        /* A function type is a constructor too, and it is the one whose parts are *both* walked:
         * a template holding a callback (`fn(T) -> T`) hands back a concrete signature only if the
         * parameter and the return type are substituted here. Falling into `default` would leave
         * `fn(T) -> T` unchanged, and the call site would then want `fn_T__T`. */
        case TY_FN: {
            Vec np;
            vecInit(&np, tt->arena, sizeof(void *));
            for (size_t i = 0; i < t->params.len; i++)
                *(Type **)vecPush(&np) =
                    ttSubstitute(tt, *(Type **)vecAt(&t->params, i), params, args);
            return ttFn(tt, &np, ttSubstitute(tt, t->ret, params, args));
        }
        case TY_GENERIC: {
            Vec na;
            vecInit(&na, tt->arena, sizeof(void *));
            for (size_t i = 0; i < t->targs.len; i++)
                *(Type **)vecPush(&na) =
                    ttSubstitute(tt, *(Type **)vecAt(&t->targs, i), params, args);
            /* Writability travels with the substitution: `mut` is part of the type. */
            if (ttIsTuple(t)) return ttTuple(tt, &na);
            return ttViewMut(tt, ttGeneric(tt, t->sdef, &na), t->mut);
        }
        /* An enum instance needs substituting too: it has kind `TY_ENUM` and not
         * `TY_GENERIC`, so falling into `default` returns it unchanged and a method that
         * returned `option<T>` produces `option_T` instead of `option_i32` ("expects
         * option_i32, found option_T").
         *
         * When a type constructor is added, every function that dispatches on the type kind
         * has to be revisited - `ttSubstitute`, `ttEquals` and `ttRender` at least. */
        case TY_ENUM: {
            if (!t->edef || t->targs.len == 0) return t;
            Vec na;
            vecInit(&na, tt->arena, sizeof(void *));
            for (size_t i = 0; i < t->targs.len; i++)
                *(Type **)vecPush(&na) =
                    ttSubstitute(tt, *(Type **)vecAt(&t->targs, i), params, args);
            return ttEnumGeneric(tt, t->edef, &na);
        }
                /* kind-default: only a kind that **cannot contain a type parameter** may fall here. Parameters are reachable through the targs of REF / ARRAY / GENERIC and through an enum instance -- TY_ENUM is handled above. A new constructor with targs needs its own case, not this default. */
default:
            return t;
    }
}

/* ------------------------------------------------------------------ equality */

/**
 * @brief Tell whether two types are the same type.
 *
 * Interned kinds settle by pointer comparison; only the kinds built on demand compare field by
 * field. A generic instance's `mut` is part of its identity: a writable view is not the
 * read-only view. "May it be used as that" is a different question, answered by
 * `ttViewDowngradable`.
 *
 * @param a  One type; NULL is equal to no type.
 * @param b  The other type.
 * @return   `true` when the two describe the same type.
 */
bool ttEquals(Type *a, Type *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;
    if (a->kind == TY_VALUE) {
        if (a->number != b->number || !ttEquals(a->inner, b->inner)) return false;
        if (!a->staticBytes || !b->staticBytes) return a->staticBytes == b->staticBytes;
        return !memcmp(a->staticBytes, b->staticBytes, (size_t)a->number);
    }

    /* `dyn Trait` has no declaration site -- the parser builds it wherever it is written -- so it
     * belongs with the kinds below that are compared structurally rather than by interning. */
    if (a->kind == TY_DYN)
        return a->name && b->name && strcmp(a->name, b->name) == 0;

    /* Every kind except references, type parameters, and generic instances is
     * interned, so differing pointers already mean differing types. */
    if (a->kind == TY_REF)
        return a->mut == b->mut && a->nullable == b->nullable &&
               ttEquals(a->inner, b->inner);

    if (a->kind == TY_ARRAY) {
        if (a->asize != b->asize || !ttEquals(ttArrayDomain(a), ttArrayDomain(b))) return false;
        if (a->asize < 0) {
            if (!a->param || !b->param || strcmp(a->param, b->param) != 0) return false;
        }
        return ttEquals(a->inner, b->inner);
    }

    if (a->kind == TY_PARAM)
        return a->tpIndex == b->tpIndex && strcmp(a->param, b->param) == 0;

    /* A function type is interned when it is concrete and built fresh when it is not
     * (`ttFn`), so like a generic instance it needs the structural comparison: the parser's
     * `fn(T) -> T` inside a template and the one `ttSubstitute` builds are two pointers. */
    if (a->kind == TY_FN) {
        if (!ttEquals(a->ret, b->ret) || a->params.len != b->params.len) return false;
        for (size_t i = 0; i < a->params.len; i++)
            if (!ttEquals(*(Type **)vecAt(&a->params, i), *(Type **)vecAt(&b->params, i)))
                return false;
        return true;
    }

    if (a->kind == TY_GENERIC) {
        if (a->mut != b->mut) return false;   /* a writable view is not the read-only view */
        if (a->sdef != b->sdef || a->targs.len != b->targs.len) return false;
        for (size_t i = 0; i < a->targs.len; i++)
            if (!ttEquals(*(Type **)vecAt(&a->targs, i), *(Type **)vecAt(&b->targs, i)))
                return false;
        return true;
    }

    /* A generic enum instance (`option<i64>`, `result<T, E>`) is an enum kind carrying
     * type arguments, and unlike the kinds above it is *not* interned: the parser builds
     * one object and `ttSubstitute` builds another, so two structurally identical
     * instances can be two different pointers. Comparing the definition and the arguments
     * is what "the same type" means here; falling through to the pointer comparison below
     * would make them unequal and reject a `return` of `?T` that another generic instance
     * handed back ("expects `option<T>`, found `option<T>`"). */
    if (a->kind == TY_ENUM) {
        if (a->edef != b->edef || a->targs.len != b->targs.len) return false;
        for (size_t i = 0; i < a->targs.len; i++)
            if (!ttEquals(*(Type **)vecAt(&a->targs, i), *(Type **)vecAt(&b->targs, i)))
                return false;
        return true;
    }
    return false;
}

/**
 * @brief Tell whether `t` is the builtin type `builtinName`, ignoring references.
 *
 * @param t            The type to inspect.
 * @param builtinName  Builtin type name.
 * @return             `true` when it is that builtin type after stripping references.
 */
bool ttIs(Type *t, const char *builtinName) {
    Type *b = ttBase(t);
    return b && b->kind == TY_BUILTIN && strcmp(b->name, builtinName) == 0;
}

/**
 * @brief Tell whether `t` is the error type produced by a failed parse.
 *
 * @param t  The type to inspect.
 * @return   `true` when it is the error type.
 */
bool ttIsError(Type *t) {
    return t && t->kind == TY_ERROR;
}

/**
 * @brief Strip all references: `ref ref T` -> `T`.
 *
 * @param t  The type to strip.
 * @return   The innermost non-reference type; NULL when `t` is NULL.
 */
Type *ttBase(Type *t) {
    while (t && t->kind == TY_REF) t = t->inner;
    return t;
}

/* ------------------------------------------------------- numeric categories */

/* Width and signedness of one built-in integer type. */
typedef struct { const char *name; int bits; bool sgn; } IntInfo;

static const IntInfo INTS[] = {
    { "i8",  8, true  }, { "i16", 16, true  }, { "i32", 32, true  }, { "i64", 64, true  },
    { "u8",  8, false }, { "u16", 16, false }, { "u32", 32, false }, { "u64", 64, false },
    { NULL, 0, false }
};

/**
 * @brief Look up a type's integer descriptor, stripping references first.
 *
 * @param t  The type to classify.
 * @return   The builtin integer type's descriptor; NULL in every other case (references are
 *           stripped first, so `ref i32` classifies as `i32`).
 */
static const IntInfo *intInfo(Type *t) {
    Type *b = ttBase(t);
    if (!b || b->kind != TY_BUILTIN) return NULL;
    for (size_t i = 0; INTS[i].name; i++)
        if (strcmp(INTS[i].name, b->name) == 0) return &INTS[i];
    return NULL;
}

/**
 * @brief Tell whether `t` is some builtin integer type.
 *
 * @param t  The type to inspect.
 * @return   `true` when it is an integer after stripping references.
 */
bool ttIsInteger(Type *t) { return intInfo(t) != NULL; }

/**
 * @brief Tell whether `t` is `f32` or `f64`.
 *
 * @param t  The type to inspect.
 * @return   `true` when it is a float after stripping references.
 */
bool ttIsFloat(Type *t) {
    Type *b = ttBase(t);
    return b && b->kind == TY_BUILTIN &&
           (strcmp(b->name, "f32") == 0 || strcmp(b->name, "f64") == 0);
}

/**
 * @brief Tell whether `t` is an integer or a float.
 *
 * @param t  The type to inspect.
 * @return   `true` when it is a numeric type after stripping references.
 */
bool ttIsNumeric(Type *t) { return ttIsInteger(t) || ttIsFloat(t); }

/**
 * @brief The bit width of an integer type.
 *
 * @param t  The type to inspect.
 * @return   The bit width; 0 when it is not an integer after stripping references.
 */
int ttIntBits(Type *t) {
    const IntInfo *i = intInfo(t);
    return i ? i->bits : 0;
}

/**
 * @brief Tell whether an integer type is signed.
 *
 * @param t  The type to inspect.
 * @return   `true` when it is signed; `false` for a non-integer type.
 */
bool ttIntSigned(Type *t) {
    const IntInfo *i = intInfo(t);
    return i ? i->sgn : false;
}

/* ------------------------------------------------------------- widening rules
 *
 * Only lossless implicit conversions are allowed; narrowing never is. This is what
 * "every conversion must state its intent" means in practice: a lossy conversion has
 * to name a method (`.truncate()`, `.round()`, ...), so the loss is visible in the
 * source.
 *
 * `i32 -> f32` counts as lossy too - an `f32` mantissa holds only 24 bits - so it is
 * not allowed implicitly either. Literals are exempt from this rule: a literal's type
 * adapts to its value, which the checker handles at the literal itself.
 */

/**
 * @brief Tell whether a value of type `from` may be used where `to` is expected (implicit
 * widening).
 *
 * Only lossless conversions may happen implicitly. References never widen: `ref T` and
 * `mut ref T` are two permissions that only downgrade in one direction, and that is handled at
 * the assignment check. The reference test must come before the integer helpers, because those
 * helpers strip references: without it, `ref i32` to `mut ref i32` would look like "i32 widens to
 * i32" and be accepted.
 *
 * The error type widens to and from everything, so one failed type does not produce cascading
 * diagnostics.
 *
 * @param from  The value's type.
 * @param to    The type it will be converted to.
 * @return      `true` when the conversion is lossless and may therefore happen implicitly.
 */
bool ttCanWiden(Type *from, Type *to) {
    if (!from || !to) return false;
    if (ttIsError(from) || ttIsError(to)) return true;
    if (ttEquals(from, to)) return true;

    if (from->kind == TY_REF || to->kind == TY_REF) return false;

    const IntInfo *fi = intInfo(from);
    const IntInfo *ti = intInfo(to);

    /* Integer to integer: keep the sign and do not grow past the target width. */
    if (fi && ti) {
        if (fi->sgn == ti->sgn) return fi->bits <= ti->bits;
        /* Unsigned fits a wider signed target: u32 -> i64 is fine, u64 -> i64 is not. */
        if (!fi->sgn && ti->sgn) return fi->bits < ti->bits;
        return false;                                   /* signed -> unsigned is never safe */
    }

    /* Integer to float: only when every bit of the integer fits the mantissa. */
    if (fi && ttIsFloat(to)) {
        int mantissa = ttIs(to, "f32") ? 24 : 53;
        return fi->bits <= mantissa;
    }

    /* Float to float: only the wider target can hold every `f32` exactly. */
    if (ttIsFloat(from) && ttIsFloat(to))
        return ttIs(from, "f32") && ttIs(to, "f64");

    return false;
}

/* ----------------------------------------------------------------- rendering */

/**
 * @brief Append the user-facing spelling of `t` to `out`, recursing into its parts.
 *
 * A writable view must print its leading `mut`, otherwise the message reads "expects
 * `slice<i32>`, found `slice<i32>`" and tells the user nothing. Declaration names go through
 * `ttDispName`, so a module type prints as `io::reader`, never as the renamed `io$reader`;
 * exposing the internal encoding means naming a word the user never wrote.
 *
 * @param t    The type to render; NULL renders as `void`.
 * @param out  Buffer that receives the text.
 */
void ttRender(Type *t, Buf *out) {
    if (!t) { bufPuts(out, "void"); return; }
    if (ttIsTuple(t) || (t->kind == TY_UNRESOLVED && t->tupleSyntax)) {
        bufPutc(out, '(');
        for (size_t i = 0; i < t->targs.len; i++) {
            if (i) bufPuts(out, ", ");
            ttRender(*(Type **)vecAt(&t->targs, i), out);
        }
        if (t->targs.len == 1) bufPutc(out, ',');
        bufPutc(out, ')');
        return;
    }
    switch (t->kind) {
        case TY_DYN:
            bufPuts(out, "dyn ");
            for (const char *p = t->name; p && *p; ++p) {
                if (*p == '$') bufPuts(out, "::");
                else bufPutc(out, *p);
            }
            return;
        case TY_REF:
            if (t->nullable) bufPuts(out, "?");
            bufPuts(out, t->mut ? "mut ref " : "ref ");
            ttRender(t->inner, out);
            return;
        case TY_GENERIC:
            /* Print `mut` for a writable view, or the message reads "expects `slice<i32>`,
             * found `slice<i32>`" and tells the user nothing. */
            if (t->mut) bufPuts(out, "mut ");
            bufPuts(out, ttDispName(t->sdef->srcName, t->sdef->name));
            bufPutc(out, '<');
            for (size_t i = 0; i < t->targs.len; i++) {
                if (i) bufPuts(out, ", ");
                ttRender(*(Type **)vecAt(&t->targs, i), out);
            }
            bufPutc(out, '>');
            return;
        case TY_ARRAY:
            bufPutc(out, '[');
            if (ttArrayDomain(t)) ttRender(ttArrayDomain(t), out);
            else if (t->asize < 0 && t->param) bufPuts(out, t->param);
            else bufPrintf(out, "%lld", (long long)t->asize);
            bufPutc(out, ']');
            ttRender(t->inner, out);
            return;
        case TY_PARAM: bufPuts(out, t->param); return;
        case TY_VALUE:
            if (t->staticBytes) bufPrintf(out, "<%lld bytes>", (long long)t->number);
            else bufPrintf(out, "%lld", (long long)t->number);
            return;
        case TY_NEVER: bufPuts(out, "never"); return;
        case TY_VOID:  bufPuts(out, "void"); return;
        case TY_ANY: bufPuts(out, "any"); return;
        case TY_ERROR: bufPuts(out, "<error>"); return;
        case TY_FN:
            /* The user-facing spelling is the one they wrote: `fn(i64) -> i64`. Printing the C
             * typedef name here would show a word the author never wrote (`extc_fn_i64__i64`), which
             * is the same mistake `ttDispName` exists to prevent for module types. */
            bufPuts(out, "fn(");
            for (size_t i = 0; i < t->params.len; i++) {
                if (i) bufPuts(out, ", ");
                ttRender(*(Type **)vecAt(&t->params, i), out);
            }
            bufPuts(out, ") -> ");
            ttRender(t->ret, out);
            return;
        case TY_ENUM:
            /* A generic enum instance carries type arguments (`option<i64>`), so the
             * arguments have to be printed too: otherwise two *different* instances render
             * as "expects `option`, found `option`", which says nothing about which two
             * types are meant. */
            if (t->edef) bufPuts(out, ttDispName(t->edef->srcName, t->edef->name));
            else         bufPuts(out, t->name ? t->name : "?");
            if (t->targs.len > 0) {
                bufPutc(out, '<');
                for (size_t i = 0; i < t->targs.len; i++) {
                    if (i) bufPuts(out, ", ");
                    ttRender(*(Type **)vecAt(&t->targs, i), out);
                }
                bufPutc(out, '>');
            }
            return;
                /* kind-default: every kind not special-cased above prints by its own name, which is what the reader wrote or what mangling produced; a new kind is expected to be name-printable unless it is given a case here. */
default: {
            if (t->sdef)      { bufPuts(out, ttDispName(t->sdef->srcName, t->sdef->name)); return; }
            if (t->edef)      { bufPuts(out, ttDispName(t->edef->srcName, t->edef->name)); return; }
            bufPuts(out, t->name ? t->name : "?");
            return;
        }
    }
}

/** @brief Check callback signatures transitively even when nested inside a
 * record passed by value. A pointer to an opaque object is still one C
 * argument. Re-entering a record through a function pointer is finite. */
static bool cSlot(TypeTable *tt, Ctx *ctx, Vec *seen, Type *t, bool ret, bool member) {
    if (!t) return false;
    if (t->kind == TY_REF) {
        while (t && t->kind == TY_REF) t = t->inner;
        if (!t || t->kind != TY_FN) return true;
    }
    if (t->kind == TY_VOID) return ret;
    if (t->kind == TY_BUILTIN) return true;
    if (member && t->kind == TY_ARRAY) return cSlot(tt, ctx, seen, t->inner, false, true);
    bool record = (t->kind == TY_STRUCT || t->kind == TY_GENERIC) && t->sdef;
    if (record && !member && !t->sdef->frozen) return false;
    if (!record && t->kind != TY_FN) return member;
    if (record && (!ctx || ttIsViewType(t))) return true;
    for (size_t i = 0; i < seen->len; ++i)
        if (*(Type **)vecAt(seen, i) == t) return true;
    *(Type **)vecPush(seen) = t;
    if (record) {
        for (size_t i = 0; i < t->sdef->fields.len; i++) {
            FieldDef *f = *(FieldDef **)vecAt(&t->sdef->fields, i);
            Type *item = t->targs.len ? ttQueryMember(tt, ctx, t, f->type, f->line) : f->type;
            if (!cSlot(tt, ctx, seen, item, false, true)) return false;
        }
        return true;
    }
    if (!cSlot(tt, ctx, seen, t->ret, true, false)) return false;
    for (size_t i = 0; i < t->params.len; i++)
        if (!cSlot(tt, ctx, seen, *(Type **)vecAt(&t->params, i), false, false)) return false;
    return true;
}

/** @brief Verify a foreign parameter or result, including callbacks in nested aggregates. */
bool ttCrossesC(TypeTable *tt, Ctx *ctx, Type *t, bool isReturn) {
    if (ttTupleCPath(tt, ctx, t)) return false;
    Vec seen;
    vecInit(&seen, tt->arena, sizeof(Type *));
    return cSlot(tt, ctx, &seen, t, isReturn, false);
}

/**
 * @brief Tell whether `t` is a view type.
 *
 * A view is recognised by shape: its name is `slice` and it carries exactly one type argument --
 * the same approach as the compiler recognising the `data` + `len` shape (where `s[i]` is
 * defined).
 *
 * @param t  The type to inspect.
 * @return   `true` when it is a view.
 */
bool ttIsViewType(Type *t) {
    return t && t->kind == TY_GENERIC && t->sdef && t->targs.len == 1 &&
           strcmp(t->sdef->name, "slice") == 0;
}

/**
 * @brief Tell whether a type is one of the concurrency handles whose C name is a bare struct.
 *
 * A `chan<T>`, `shared<T>` and `snapshot<T>` value is one pointer whatever `T` is: the generator
 * spells it `ExtcChan *`, `ExtcCell *` and `ExtcSnap *` and the struct comes from the runtime. That
 * makes them the one aggregate a C body may name: the declaration goes out before the generated
 * typedefs, and these three need no typedef of their own. The element type is not part of the C
 * name, so the signature writes a placeholder (`chan<u8>`) it never reads.
 *
 * @param t  The type to inspect; a handle of any element type qualifies.
 * @return   True for a channel, cell or snapshot handle.
 */
static bool cBodyHandleType(Type *t) {
    if (!t || !t->sdef || !t->sdef->name) return false;
    const char *n = t->sdef->name;
    return strcmp(n, "chan") == 0 || strcmp(n, "shared") == 0 || strcmp(n, "snapshot") == 0;
}

/**
 * @brief Tell whether one type can be written in an `inline_c` body declaration.
 *
 * The body is C the compiler does not read, so its signature may only use words C itself has.
 * The fixed-width scalars are those words; `bool` is one too, because the preamble includes
 * `<stdbool.h>`. `ref T` is one `T *`. A view is allowed in a parameter, where the generator
 * writes the pair the C side expects. The concurrency handles are already one pointer in C, so they
 * may be named directly. `void` says a body returns nothing. Nothing else: an aggregate by value
 * would need its generated typedef, and a C body declaration is read before those exist.
 *
 * @param t        The parameter or return type to inspect.
 * @param isParam  True for a parameter, where a view is allowed.
 * @return         True when the type is one C word (or the two words of a view).
 */
bool ttCBodySigType(Type *t, bool isParam) {
    if (!t) return false;
    /* A reference is one pointer, and the declaration is read before the generated types exist,
     * so only a pointer to a word C already has can be spelled there. A handle is such a word
     * after one more `*`; the generator spells `ref snapshot<T>` as `ExtcSnap * *`. */
    if (t->kind == TY_REF) {
        Type *bi = t->inner ? ttBase(t->inner) : NULL;
        return bi && (bi->kind == TY_BUILTIN || cBodyHandleType(bi));
    }
    /* A view in a parameter is two words. Its element follows the same rule: a word C has. */
    if (isParam && ttIsViewType(t)) {
        Type *el = t->targs.len > 0 ? ttBase(*(Type **)vecAt(&t->targs, 0)) : NULL;
        return el && el->kind == TY_BUILTIN;
    }
    if (t->kind == TY_VOID) return true;
    if (cBodyHandleType(t)) return true;
    if (t->kind != TY_BUILTIN || !t->name) return false;
    static const char *const words[] = {"bool", "i8",  "i16", "i32", "i64", "u8",
                                        "u16",  "u32", "u64", "f32", "f64",  NULL};
    for (int i = 0; words[i]; i++)
        if (strcmp(t->name, words[i]) == 0) return true;
    return false;
}

/**
 * @brief Tell whether a value of type `got` may be used where `want` is expected, allowing `mut`
 * to be dropped at any depth.
 *
 * `mut` can only be dropped, never added: it is a **permission** and not layout --
 * `slice<mut slice<i32>>` and `slice<slice<i32>>` are the same C struct (both called
 * `slice_slice_i32`), and losing one permission changes no byte; the other direction is **asking
 * for** a permission, so the source has to write the `mut` itself.
 *
 * This is not `ttEquals`: equality asks "is it the same type" (there `mut` is part of identity),
 * this asks "may it be used as that" (`mut` is only a permission).
 *
 * @param want  The type the context expects.
 * @param got   The value's type.
 * @return      `true` when `got` may be used as `want`.
 */
bool ttViewDowngradable(Type *want, Type *got) {
    if (!want || !got) return false;
    /* Identical types pass. Element types usually land here: `i32` is not a view
     * and has no `mut` to drop. */
    if (ttEquals(want, got)) return true;
    if (want->kind != got->kind) return false;
    if (want->kind != TY_GENERIC) return false;
    if (want->sdef != got->sdef || want->targs.len != got->targs.len) return false;
    /* At the top level `mut` may be dropped but not added. */
    if (got->mut != want->mut && want->mut) return false;
    for (size_t i = 0; i < want->targs.len; i++)
        if (!ttViewDowngradable(*(Type **)vecAt(&want->targs, i),
                                *(Type **)vecAt(&got->targs, i))) return false;
    return true;
}

/** @brief Make a typed specialization argument. This can never be a run-time type. */
Type *ttValueArg(TypeTable *tt, Type *base, int64_t value) {
    Type *arg = mkType(tt->arena, TY_VALUE, NULL);
    arg->inner = base;
    arg->number = value;
    return arg;
}

/** @brief Receiver types are interned. Names alone do not identify a declaration. */
FuncDef *ttStagedMethod(TypeTable *tt, FuncDef *method, Type *receiver) {
    for (size_t k = 0; k < tt->stagedMethods.len; k++) {
        MethodInstance *inst = vecAt(&tt->stagedMethods, k);
        if (inst->method == method && inst->receiver == receiver) return inst->body;
    }
    return NULL;
}

/** @brief Resolve in the defining module, then apply the concrete owner.
 * Names and arity are available sooner and do not force this dependency. */
Type *ttQueryMember(TypeTable *tt, Ctx *ctx, Type *owner, Type *field, int line) {
    StructDef *sd = owner->sdef;
    TypeDef *ed = owner->edef;
    if (!sd && !ed) return field;
    Vec *params = sd ? &sd->typeParams : &ed->typeParams;
    const char *saved = tt->curModName;
    tt->curModName = sd ? sd->modName : ed->modName;
    Ctx *origin = sd ? sd->ctx : ed->ctx;
    Type *t = ttResolve(tt, origin ? origin : ctx, field, line, params);
    if (owner->targs.len && ttHasParam(t))
        t = ttSubstitute(tt, t, params, &owner->targs);
    tt->curModName = saved;
    return t;
}
