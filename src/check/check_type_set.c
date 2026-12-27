/** @file check_type_set.c
 * @brief Static membership, declaration binding and monomorphic bounds.
 *
 * The same membership computation is used for a generic contract and a
 * staged branch. A negative answer requires actual negative evidence.
 */
#include "check_internal.h"
#include "plan.h"
#include <string.h>

/** @brief Recognize a named set application without interpreting the name as a value type. */
static TypeDef *setDefinition(TypeTable *tt, Type *t) {
    if (!t || t->kind != TY_UNRESOLVED || t->applicationLine) return NULL;
    TypeDef *set = ttSetDefinition(tt, t->name);
    if (set || ttFromNameScoped(tt, t->name)) return set;
    const char *name = ttTypeAlias(tt, t->name, NULL);
    return ttSetDefinition(tt, name);
}

/* Keep resolution local to this type table. In particular, the type
 * arguments of a source atom must survive reuse by other specializations. */
typedef struct BoundSet {
    struct BoundSet *lhs, *rhs;
    Type *atom;
    TypeDef *set;
    TraitDef *trait;
    Vec parameters;
    const char *capability;
    char op;
} BoundSet;

typedef struct SetBinding {
    const TypeSetExpr *syntax;
    enum { BINDING, BOUND, INVALID } status;
    BoundSet root;
    struct SetBinding *next;
} SetBinding;

enum { SET_BUCKETS = 127 };

/** @brief Find or allocate a compilation-local entry keyed by the original set syntax. */
static SetBinding *binding(TypeTable *tt, const TypeSetExpr *syntax, bool create) {
    if (!tt->setBindings) {
        if (!create) return NULL;
        tt->setBindings = arenaAllocZero(tt->arena, SET_BUCKETS * sizeof *tt->setBindings);
    }
    size_t i = ((uintptr_t)syntax >> 3) % SET_BUCKETS;
    SetBinding **bucket = &tt->setBindings[i];
    for (SetBinding *b = *bucket; b; b = b->next)
        if (b->syntax == syntax) return b;
    if (!create) return NULL;
    SetBinding *b = arenaAllocZero(tt->arena, sizeof *b);
    b->syntax = syntax;
    b->next = *bucket;
    return *bucket = b;
}

static bool bindSet(TypeTable *, Ctx *, BoundSet *, const TypeSetExpr *, Vec *, unsigned);

/** @brief Cache a type set by its syntax node and detect cycles during recursive binding. */
static bool bindRoot(TypeTable *tt, Ctx *ctx, const TypeSetExpr *syntax, Vec *params,
                     TypeDef *named, unsigned depth) {
    SetBinding *b = binding(tt, syntax, false);
    if (b) {
        if (b->status == BINDING)
            ctxError(ctx, syntax->line, 1, NULL, "cyclic type set %s", named ? DN(named) : "bound");
        return b->status == BOUND;
    }
    b = binding(tt, syntax, true);
    bool ok = bindSet(tt, ctx, &b->root, syntax, params, depth);
    b->status = ok ? BOUND : INVALID;
    return ok;
}

/** @brief Get the bound set for this syntax without allocating an entry. */
static BoundSet *bound(TypeTable *tt, const TypeSetExpr *syntax) {
    SetBinding *b = binding(tt, syntax, false);
    return b && b->status == BOUND ? &b->root : NULL;
}

/** @brief Bind a named set in its own module and diagnose a cycle before expanding it. */
static bool bindNamed(TypeTable *tt, Ctx *where, TypeDef *td, unsigned depth) {
    const char *saved = tt->curModName;
    tt->curModName = td->modName;
    bool ok = bindRoot(tt, td->ctx ? td->ctx : where, td->members, &td->typeParams, td, depth + 1);
    tt->curModName = saved;
    return ok;
}

/** @brief Bind a bounded-depth set expression with local type parameters shadowing sets and traits. */
static bool bindSet(TypeTable *tt, Ctx *ctx, BoundSet *out, const TypeSetExpr *e,
                    Vec *params, unsigned depth) {
    if (depth > 256) {
        ctxErrorAt(ctx, e->line, e->span, NULL, "excessive type set depth");
        return false;
    }
    out->op = e->op;
    if (e->op == '*') return true;
    if (e->op) {
        out->lhs = arenaAllocZero(tt->arena, sizeof *out);
        out->rhs = arenaAllocZero(tt->arena, sizeof *out);
        return bindSet(tt, ctx, out->lhs, e->lhs, params, depth + 1) &&
               bindSet(tt, ctx, out->rhs, e->rhs, params, depth + 1);
    }
    if (e->capability) {
        out->capability = e->capability;
        void *cache = NULL;
        if (ckTypeCapability(tt, ctx, &cache, ttFromName(tt, "i32"), e->capability) != CAP_UNKNOWN) return true;
        ctxErrorAt(ctx, e->line, e->span, NULL, "unknown type capability %s", e->capability);
        return false;
    }
    /* A type parameter shadows both a named set and an interface. */
    bool local = false;
    Type *t = e->atom;
    if (t->kind == TY_UNRESOLVED && !t->applicationLine)
        for (size_t i = 0; params && i < params->len; ++i)
            if (!strcmp(t->name, *(const char **)vecAt(params, i))) local = true;
    TypeDef *set = local ? NULL : setDefinition(tt, t);
    if (!set && !local && t->kind == TY_UNRESOLVED && !t->applicationLine && tt->contracts) {
        if (t->traitChoice) {
            TraitChoice *choice = t->traitChoice;
            if (choice->other) {
                ctxErrorAt(ctx, e->line, e->span, "Qualify the trait with its module.",
                           "ambiguous trait `%s`, both `%s` and `%s` are visible",
                           t->name, DN(choice->first), DN(choice->other));
                return false;
            }
            out->trait = choice->first;
        } else for (size_t i = 0; i < tt->contracts->traits.len; ++i) {
            TraitDef *tr = *(TraitDef **)vecAt(&tt->contracts->traits, i);
            if (!strcmp(t->name, tr->name)) { out->trait = tr; break; }
        }
    }
    if (!set && !out->trait) {
        out->atom = ttResolve(tt, ctx, t, e->line, params);
        if (ttIsError(out->atom)) return false;
        if (out->atom && out->atom->kind != TY_VOID && out->atom->kind != TY_VALUE &&
            out->atom->kind != TY_NEVER) return true;
        ctxErrorAt(ctx, e->line, e->span, NULL, "a type set atom must be a value type");
        return false;
    }
    size_t arity = set ? set->typeParams.len : out->trait->typeParams.len;
    if (t->targs.len != arity || t->mut) {
        ctxErrorAt(ctx, e->line, e->span, NULL, "%s %s expects %zu type argument(s)",
                   set ? "type set" : "trait", set ? DN(set) : DN(out->trait), arity);
        return false;
    }
    out->set = set;
    vecInit(&out->parameters, tt->arena, sizeof(Type *));
    for (size_t i = 0; i < t->targs.len; ++i) {
        Type *arg = ttResolve(tt, ctx, *(Type **)vecAt(&t->targs, i), e->line, params);
        if (ttIsError(arg)) return false;
        *(Type **)vecPush(&out->parameters) = arg;
    }
    return !set || bindNamed(tt, ctx, set, depth);
}

typedef struct SetResult {
    TypeDef *declaration;
    Vec arguments; /* Type* */
    CapabilityAnswer answer;
    struct SetResult *next;
} SetResult;

typedef struct {
    TypeTable *tt;
    Ctx *ctx;
    Type *candidate;
    void *queries;
    SetResult *memo;
} Membership;

/** @brief Substitute actual arguments into an atom of a generic type set. */
static Type *apply(TypeTable *tt, Type *t, Vec *params, Vec *args) {
    return params && params->len && ttHasParam(t) ? ttSubstitute(tt, t, params, args) : t;
}

/** @brief An explicit implementation is evidence for its own target and arguments.
 * Conformance is still checked by the declaration pass. This lookup never
 * turns on dynamic dispatch, builds a witness table or boxes a value. */
static CapabilityAnswer implements(Membership *s, TraitDef *tr, Vec *wanted) {
    TypeTable *tt = s->tt;
    for (size_t i = 0; i < tt->declaredImpls; ++i) {
        ImplDef *im = *(ImplDef **)vecAt(&tt->contracts->impls, i);
        Type *target = planImplTarget(im);
        if (planImplTrait(im) != tr || !target || im->traitArgs.len != wanted->len) continue;
        Vec bindings;
        vecInit(&bindings, tt->arena, sizeof(Type *));
        if (im->typeParams.len) {
            for (size_t j = 0; j < im->typeParams.len; ++j) *(Type **)vecPush(&bindings) = NULL;
            if (!unifyTParams(tt, &im->typeParams, &bindings, target, s->candidate)) continue;
            for (size_t j = 0; j < bindings.len; ++j)
                if (!*(Type **)vecAt(&bindings, j)) return CAP_UNRESOLVED;
            target = apply(tt, target, &im->typeParams, &bindings);
        }
        if (!ttEquals(target, s->candidate)) continue;
        size_t j = 0;
        for (; j < wanted->len; ++j) {
            Type *arg = *(Type **)vecAt(&im->traitArgs, j);
            arg = apply(tt, arg, &im->typeParams, &bindings);
            if (ttIsError(arg) || ttHasParam(arg)) return CAP_UNRESOLVED;
            if (!ttEquals(arg, *(Type **)vecAt(wanted, j))) break;
        }
        if (j == wanted->len) return CAP_YES;
    }
    return CAP_NO;
}

/** @brief Combine membership answers while preserving the distinction between false and unresolved. */
static CapabilityAnswer contains(Membership *s, BoundSet *e, Vec *params, Vec *args, unsigned depth) {
    TypeTable *tt = s->tt;
    if (!e || depth > 256 || !s->candidate || s->candidate->forming || ttHasParam(s->candidate))
        return CAP_UNRESOLVED;
    if (e->op == '*') return CAP_YES;
    if (e->op) {
        CapabilityAnswer a = contains(s, e->lhs, params, args, depth + 1);
        if ((e->op == '|' && a == CAP_YES) || (e->op != '|' && a == CAP_NO)) return a;
        CapabilityAnswer b = contains(s, e->rhs, params, args, depth + 1);
        if (e->op == '-') b = b == CAP_YES ? CAP_NO : b == CAP_NO ? CAP_YES : CAP_UNRESOLVED;
        if ((e->op == '|' && b == CAP_YES) || (e->op != '|' && b == CAP_NO)) return b;
        return a == b ? a : CAP_UNRESOLVED;
    }
    if (e->capability) return ckTypeCapability(tt, s->ctx, &s->queries, s->candidate, e->capability);
    if (e->set || e->trait) {
        Vec actual;
        vecInit(&actual, tt->arena, sizeof(Type *));
        for (size_t i = 0; i < e->parameters.len; ++i) {
            Type *t = apply(tt, *(Type **)vecAt(&e->parameters, i), params, args);
            if (ttIsError(t)) return CAP_UNRESOLVED;
            *(Type **)vecPush(&actual) = t;
        }
        if (e->trait) return implements(s, e->trait, &actual);
        /* A named set can occur on both sides of a nested expression.
         * Evaluate the graph once per candidate and typed argument list. */
        for (SetResult *r = s->memo; r; r = r->next) {
            if (r->declaration != e->set) continue;
            size_t i = 0;
            while (i < actual.len && ttEquals(*(Type **)vecAt(&actual, i), *(Type **)vecAt(&r->arguments, i))) ++i;
            if (i == actual.len) return r->answer;
        }
        CapabilityAnswer a = contains(s, bound(tt, e->set->members), &e->set->typeParams, &actual, depth + 1);
        SetResult *r = arenaAlloc(tt->arena, sizeof *r);
        *r = (SetResult){.declaration = e->set, .arguments = actual, .answer = a, .next = s->memo};
        s->memo = r;
        return a;
    }
    Type *member = apply(tt, e->atom, params, args);
    if (ttIsError(member) || ttHasParam(member)) return CAP_UNRESOLVED;
    return ttEquals(member, s->candidate) ? CAP_YES : CAP_NO;
}

/** @brief Render a bound type set for a failed constraint diagnostic. */
static void describe(Buf *b, BoundSet *e) {
    if (e->op == '*') bufPutc(b, '*');
    else if (e->op) {
        bufPutc(b, '(');
        describe(b, e->lhs);
        bufPrintf(b, " %c ", e->op);
        describe(b, e->rhs);
        bufPutc(b, ')');
    } else if (e->capability) bufPrintf(b, "caps.%s", e->capability);
    else if (e->set || e->trait) {
        bufPuts(b, e->set ? DN(e->set) : DN(e->trait));
        for (size_t i = 0; i < e->parameters.len; ++i) {
            bufPuts(b, i ? ", " : "<");
            ttRender(*(Type **)vecAt(&e->parameters, i), b);
        }
        if (e->parameters.len) bufPutc(b, '>');
    } else ttRender(e->atom, b);
}

/** @brief Defer open arguments and require positive membership evidence for every concrete bound. */
bool ckCheckBounds(TypeTable *tt, Ctx *ctx, TypeBound *bounds, Vec *params, Vec *args,
                   const char *decl, int line) {
    if (!bounds || !args || ttArgsHaveParam(args)) return true;
    for (TypeBound *b = bounds; b; b = b->next) {
        if (b->position >= args->len) return false;
        Type *arg = *(Type **)vecAt(args, b->position);
        if (!arg || ttIsError(arg)) return false;
        Membership s = {.tt = tt, .ctx = ctx, .candidate = arg};
        BoundSet *root = bound(tt, b->expression);
        if (!root) {
            ctxError(ctx, line, 1, NULL, "unresolved type constraint in %s", decl);
            return false;
        }
        CapabilityAnswer answer = contains(&s, root, params, args, 0);
        if (answer == CAP_YES) continue;
        Buf name, domain;
        bufInit(&name, tt->arena);
        bufInit(&domain, tt->arena);
        ttRender(arg, &name);
        describe(&domain, root);
        const char *param = *(const char **)vecAt(params, b->position);
        ctxError(ctx, line, 1, NULL, "%s requires %s in %s, %s %s", decl, param, bufCstr(&domain),
                 bufCstr(&name), answer == CAP_NO ? "is outside this set" : "has insufficient type evidence");
        return false;
    }
    return true;
}

/** @brief Source applications have a precise location. Specializations synthesized
 * during substitution are checked once with their owning declaration. */
static bool checkType(TypeTable *tt, Ctx *ctx, Type *t, int line) {
    if (!t || !ctx || t->boundsChecked || ttHasParam(t)) return true;
    StructDef *sd = t->sdef;
    TypeDef *td = t->edef;
    if (!sd && !td) return true;
    t->boundsChecked = true;
    return ckCheckBounds(tt, ctx, sd ? sd->bounds : td->bounds, sd ? &sd->typeParams : &td->typeParams,
                         &t->targs, sd ? DN(sd) : DN(td), line);
}

/** @brief Resolve parameter constraints in the caller-supplied declaration scope. */
static bool bindBounds(Checker *c, Ctx *ctx, const char *scope, TypeBound *b, Vec *params) {
    if (!b) return true;
    const char *saved = c->tt->curModName;
    c->tt->curModName = scope;
    bool ok = true;
    for (; b && ok; b = b->next)
        ok = bindRoot(c->tt, ctx ? ctx : c->ctx, b->expression, params, NULL, 0);
    c->tt->curModName = saved;
    return ok;
}

/** @brief Bind the constraints of one generic function against its declared parameters. */
bool ckBindFunctionBounds(Checker *c, FuncDef *fn) {
    return bindBounds(c, fn->ctx, fn->modName, fn->bounds, &fn->typeParams);
}

/** @brief Bind named sets and install the storage constraint check when declarations need it. */
bool ckBindTypeSets(Checker *c) {
    TypeTable *tt = c->tt;
    bool storage = false;
    tt->contracts = c->m;
    tt->declaredImpls = c->m->impls.len;
    for (size_t i = 0; i < tt->sets.len; ++i) {
        TypeDef *td = *(TypeDef **)vecAt(&tt->sets, i);
        if (td->bounds) {
            ctxError(td->ctx ? td->ctx : c->ctx, td->line, 1, NULL,
                     "type set parameters are unconstrained, use intersection in the set");
            return false;
        }
        if (!bindNamed(tt, c->ctx, td, 0)) return false;
    }
    for (size_t i = 0; i < c->m->types.len; ++i) {
        TypeDef *td = *(TypeDef **)vecAt(&c->m->types, i);
        storage |= td->bounds != NULL;
        if (!bindBounds(c, td->ctx, td->modName, td->bounds, &td->typeParams)) return false;
    }
    for (size_t i = 0; i < c->m->structs.len; ++i) {
        StructDef *sd = *(StructDef **)vecAt(&c->m->structs, i);
        storage |= sd->bounds != NULL;
        if (!bindBounds(c, sd->ctx, sd->modName, sd->bounds, &sd->typeParams)) return false;
    }
    for (size_t i = 0; i < c->m->funcs.len; ++i) {
        FuncDef *fn = *(FuncDef **)vecAt(&c->m->funcs, i);
        if (!ckBindFunctionBounds(c, fn)) return false;
    }
    if (!ckBindProcedureBounds(c)) return false;
    if (storage) tt->checkTypeBounds = checkType;
    return true;
}

/** @brief Check concrete record and sum applications interned before constraints were bound. */
void ckCheckTypeInstances(Checker *c) {
    TypeTable *tt = c->tt;
    if (!tt->checkTypeBounds) return;
    for (size_t i = 0; i < tt->instances.len; ++i) {
        Type *t = *(Type **)vecAt(&tt->instances, i);
        if (t->sdef && t->sdef->bounds)
            checkType(tt, t->sdef->ctx ? t->sdef->ctx : c->ctx, t, t->sdef->line);
    }
    for (size_t i = 0; i < tt->enumInstances.len; ++i) {
        Type *t = *(Type **)vecAt(&tt->enumInstances, i);
        if (t->edef && t->edef->bounds)
            checkType(tt, t->edef->ctx ? t->edef->ctx : c->ctx, t, t->edef->line);
    }
}

/** @brief Resolve and test a membership expression without changing the caller's module scope. */
bool ckTypeInSet(Checker *c, const char *scope, Type *type, Type *syntax, int line) {
    const char *saved = c->tt->curModName;
    c->tt->curModName = scope;
    TypeSetExpr e = {.line = line, .atom = syntax, .span = syntax->nameSpan};
    BoundSet set = {0};
    bool ok = bindSet(c->tt, c->ctx, &set, &e, NULL, 0);
    Membership s = {.tt = c->tt, .ctx = c->ctx, .candidate = type};
    CapabilityAnswer a = ok ? contains(&s, &set, NULL, NULL, 0) : CAP_NO;
    c->tt->curModName = saved;
    if (a != CAP_NO && a != CAP_YES)
        ckError(c, line, NULL, "membership requires a fully resolved type");
    return a == CAP_YES;
}
