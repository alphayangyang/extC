/** @file check_value_domain.c
 * @brief Integer refinements. Compile a predicate once into a set of
 * legal bit patterns and a small typed recipe for dynamic construction.
 *
 * The checker proves inclusion over the concrete representation, never
 * over unbounded integers. No optimization pass influences acceptance.
 */
#include "check_internal.h"
#include "constfold.h"
#include "plan.h"
#include <string.h>

typedef struct {
    Checker *c;
    Type *base;
    const char *binder;
    const ValueDomain *space;
    Sym *subject; /* non-null for facts about a checked binding */
} Formula;

/** @brief Match a plain identifier against the variable of a value constraint. */
static bool isName(const Expr *e, const char *name) {
    return e && e->kind == EX_IDENT && !strcmp(e->u.ident.name, name);
}

/** @brief Only the primitive operations implemented by the integer folder are
 * constant evidence. A user operator may have effects or different laws. */
static bool primitiveTree(Expr *e, unsigned depth) {
    if (!e || depth > 1024) return false;
    switch (e->kind) {
    case EX_INT: return true;
    case EX_BIN:
        return !planCallee(e) && !planNeedOp(e) &&
               primitiveTree(e->u.bin.left, depth + 1) && primitiveTree(e->u.bin.right, depth + 1);
    case EX_CONV: return primitiveTree(e->u.conv.operand, depth + 1);
    case EX_UN: return e->prefix == PREFIX_NONE && primitiveTree(e->u.un.operand, depth + 1);
    default: return false;
    }
}

/** @brief An endpoint denotes a mathematical integer until checked against the
 * target. In particular -2^63 must not be negated in signed arithmetic. */
static bool constantKey(Formula *f, Expr *e, uint64_t *out) {
    Checker *c = f->c;
    const ValueDomain *d = f->space;
    if (e->kind == EX_BOOL) {
        *out = e->u.bval;
        return ttIs(f->base, "bool");
    }
    if (ttIs(f->base, "bool")) return false;
    bool neg = e->kind == EX_UN && e->prefix == PREFIX_NONE &&
               !strcmp(e->u.un.op, "-") && e->u.un.operand->kind == EX_INT;
    uint64_t mag;
    if (neg || e->kind == EX_INT)
        mag = (uint64_t)(neg ? e->u.un.operand : e)->u.ival;
    else {
        Type *actual = e->type;
        if (e->kind == EX_IDENT) {
            if (f->binder && isName(e, f->binder)) return false;
            GlobalDef *g = NULL;
            if (f->binder && !f->subject) {
                /* Declarations are checked before bodies and global initializers. */
                for (size_t j = 0; j < c->m->globals.len; ++j) {
                    GlobalDef *v = *(GlobalDef **)vecAt(&c->m->globals, j);
                    if (!strcmp(v->name, e->u.ident.name)) { g = v; break; }
                }
            } else {
                Sym *s = lookup(c, e->u.ident.name);
                if (s) g = s->moduleSlot;
            }
            if (!g || !g->isConst || !g->init) return false;
            e = g->init;
            actual = g->ann;
            if (actual && actual->kind == TY_UNRESOLVED)
                actual = ttFromName(c->tt, actual->name);
        }
        if ((actual && !ttIsInteger(actual)) || !primitiveTree(e, 0)) return false;
        CxFold folded = cxFoldExpr(&(CxFoldEnv){.arena = c->arena}, e);
        if (folded.status != CXF_OK) return false;
        uint64_t n = folded.value.v;
        bool sign = folded.value.isSigned;
        if (actual) {
            sign = ttIntSigned(actual);
            n = cxNormalizeValue(n, ttIntBits(actual), sign);
        }
        neg = sign && (int64_t)n < 0;
        mag = neg ? 0 - n : n;
    }
    if (mag > (neg ? d->bias - d->first : d->last - d->bias)) return false;
    *out = neg ? d->bias - mag : d->bias + mag;
    return true;
}

/** @brief Swap the operands of a comparison while preserving its truth value. */
static const char *reverseOp(const char *op) {
    if (!strcmp(op, "<")) return ">";
    if (!strcmp(op, ">")) return "<";
    if (!strcmp(op, "<=")) return ">=";
    if (!strcmp(op, ">=")) return "<=";
    return op;
}

/** @brief Select the comparison for the opposite branch. */
static const char *invertOp(const char *op) {
    if (!strcmp(op, "<")) return ">=";
    if (!strcmp(op, ">")) return "<=";
    if (!strcmp(op, "<=")) return ">";
    if (!strcmp(op, ">=")) return "<";
    return !strcmp(op, "==") ? "!=" : "==";
}

/** @brief Check binding identity when interpreting the subject of a guard. */
static bool variable(Formula *f, Expr *e) {
    if (!isName(e, f->binder)) return false;
    if (!f->subject) return true;
    return e->type == f->base && lookup(f->c, e->u.ident.name) == f->subject;
}

/** @brief Comparison keys are ordered. Bit tests use the unmodified underlying bits. */
static const ValueTest *atom(Formula *f, Expr *lhs, const char *op, Expr *rhs) {
    KeyTable *keys = f->c->tt->keys;
    const ValueDomain *d = f->space;
    uint64_t mask = UINT64_MAX, k;
    bool eq = isEqualityOp(op);
    if (!variable(f, lhs)) {
        if (!eq || lhs->kind != EX_BIN || strcmp(lhs->u.bin.op, "&") || ttIs(f->base, "bool"))
            return NULL;
        Expr *x = lhs->u.bin.left, *y = lhs->u.bin.right;
        if (!variable(f, x)) { x = lhs->u.bin.right; y = lhs->u.bin.left; }
        if (!variable(f, x) || !constantKey(f, y, &mask)) return NULL;
        mask ^= d->bias;
    }
    if (!constantKey(f, rhs, &k) || (!eq && ttIs(f->base, "bool"))) return NULL;
    KeySet hit = NULL;
    if (eq) {
        hit = keysMask(keys, mask, (k ^ d->bias) ^ (mask & d->bias));
        hit = keysAnd(keys, d->full, hit);
        if (!strcmp(op, "!=")) hit = keysMinus(keys, d->full, hit);
    } else if (*op == '<') {
        if (op[1] || k > d->first) hit = keysRange(keys, d->first, op[1] ? k : k-1);
    } else if (op[1] || k < d->last)
        hit = keysRange(keys, op[1] ? k : k+1, d->last);
    ValueTest *test = arenaAllocZero(f->c->arena, sizeof *test);
    *test = (ValueTest){.op = op, .mask = mask, .bits = k ^ d->bias, .values = hit};
    return test;
}

/** @brief Build in negation-normal form. An unknown guard proves no fact.
 * An unknown operation in a declaration is a type error. */
static const ValueTest *formula(Formula *f, Expr *e, bool truth, unsigned depth) {
    if (!e || depth > 1024) return NULL;
    const ValueDomain *d = f->space;
    if (e->kind == EX_UN && e->prefix == PREFIX_NONE && !strcmp(e->u.un.op, "!"))
        return formula(f, e->u.un.operand, !truth, depth + 1);
    if (e->kind == EX_BIN && isLogicOp(e->u.bin.op)) {
        bool both = truth == !strcmp(e->u.bin.op, "&&");
        const ValueTest *x = formula(f, e->u.bin.left, truth, depth + 1);
        const ValueTest *y = formula(f, e->u.bin.right, truth, depth + 1);
        if (!x || !y) return f->subject && both ? (x ? x : y) : NULL;
        KeyTable *keys = f->c->tt->keys;
        KeySet hit = both ? keysAnd(keys, x->values, y->values) : keysOr(keys, x->values, y->values);
        if (hit == x->values) return x;
        if (hit == y->values) return y;
        ValueTest *test = arenaAllocZero(f->c->arena, sizeof *test);
        *test = (ValueTest){.op = both ? "&&" : "||", .lhs = x, .rhs = y, .values = hit};
        return test;
    }
    if (e->kind == EX_BIN && isCmpOp(e->u.bin.op)) {
        if (f->subject && (planCallee(e) || planNeedOp(e))) return NULL;
        const char *op = truth ? e->u.bin.op : invertOp(e->u.bin.op);
        const ValueTest *test = atom(f, e->u.bin.left, op, e->u.bin.right);
        return test ? test : atom(f, e->u.bin.right, reverseOp(op), e->u.bin.left);
    }
    if (e->kind == EX_BOOL) {
        ValueTest *test = arenaAllocZero(f->c->arena, sizeof *test);
        test->values = e->u.bval == truth ? d->full : NULL;
        return test;
    }
    if (ttIs(f->base, "bool") && variable(f, e)) {
        return atom(f, e, "==", exprBoolNew(f->c->arena, truth, e->line));
    }
    return NULL;
}

/** @brief Build the full key set for one physical scalar type. */
static ValueDomain integerSpace(Checker *c, Type *base) {
    int width = ttIntBits(base);
    unsigned slot = width == 8 ? 0 : width == 16 ? 2 : width == 32 ? 4 : width == 64 ? 6 : 8;
    if (slot < 8 && ttIntSigned(base)) ++slot;
    if (c->tt->integerSpaces[slot]) return *c->tt->integerSpaces[slot];
    ValueDomain *d = arenaAlloc(c->arena, sizeof *d);
    *d = ttIntegerSpace(base);
    d->full = d->allowed = keysRange(c->tt->keys, d->first, d->last);
    c->tt->integerSpaces[slot] = d;
    return *d;
}

/** @brief Intersect each declared predicate with its parent domain in derivation order. */
void ckValueDomains(Checker *c) {
    Ctx *entry = c->ctx;
    if (!c->tt->keys) c->tt->keys = keysNew(c->arena);
    for (size_t i = 0; i < c->m->types.len; ++i) {
        TypeDef *td = *(TypeDef **)vecAt(&c->m->types, i);
        if (!td->predicate) continue;
        c->ctx = td->ctx ? td->ctx : entry;
        Type *base = ttFromName(c->tt, td->scalarName);
        if (!base || !(ttIsInteger(base) || ttIs(base, "bool"))) {
            ckError(c, td->line, "Use an explicit validating factory for other representations.",
                    "a value constraint requires an integer or bool representation");
            continue;
        }
        ValueDomain *d = arenaAlloc(c->arena, sizeof *d);
        *d = integerSpace(c, base);
        Formula f = {c, base, td->binder, d, NULL};
        d->test = formula(&f, td->predicate, true, 0);
        if (!d->test) {
            ckErrorAt(c, td->predicate->line, td->predicate->span,
                      "Compare the bound value with representable constants. Use &&, ||, ! or (x & mask) == bits.",
                      "invalid value constraint for '%s'", DN(td));
            continue;
        }
        d->allowed = d->test->values;
        if (!d->allowed)
            ckErrorAt(c, td->predicate->line, td->predicate->span, NULL,
                      "the value domain of '%s' is empty", DN(td));
        Type *scalar = ttFromName(c->tt, td->name);
        if (scalar && scalar->scalarBase) scalar->valueDomain = d;
    }

    /* Inheritance is intersection. An unconstrained child shares its
     * parent's graph, including the predicate used at dynamic boundaries. */
    unsigned levels = 1;
    for (size_t i = 0; i < c->m->types.len; ++i) {
        TypeDef *td = *(TypeDef **)vecAt(&c->m->types, i);
        if (levels < td->derivationDepth) levels = td->derivationDepth;
    }
    for (unsigned depth = 2; depth <= levels; ++depth) {
        for (size_t i = 0; i < c->m->types.len; ++i) {
            TypeDef *td = *(TypeDef **)vecAt(&c->m->types, i);
            if (td->derivationDepth != depth) continue;
            c->ctx = td->ctx ? td->ctx : entry;
            Type *t = ttFromName(c->tt, td->name);
            Type *parent = t ? t->scalarParent : NULL;
            if (!parent || !parent->edef) continue;
            if (td->predicate && ttRestricted(c->tt, parent, td->modName, DERIVE_LITERAL))
                ckError(c, td->line, NULL, "cannot constrain a private representation in '%s'", DN(td));
            const ValueDomain *inherited = parent->valueDomain;
            if (!t->valueDomain) t->valueDomain = inherited;
            else if (inherited) {
                ValueDomain *d = arenaAlloc(c->arena, sizeof *d);
                *d = *t->valueDomain;
                d->allowed = keysAnd(c->tt->keys, d->allowed, inherited->allowed);
                ValueTest *both = arenaAlloc(c->arena, sizeof *both);
                *both = (ValueTest){.op = "&&", .lhs = inherited->test, .rhs = d->test, .values = d->allowed};
                d->test = both;
                t->valueDomain = d;
                if (!d->allowed) ckError(c, td->line, NULL, "inherited domain of '%s' is empty", DN(td));
            }
        }
    }
    c->ctx = entry;
}

/** Each refinement mentions a lexical binding, its write epoch and the
 * checked body. Aliases of mutable storage never carry value facts. */
typedef struct IntegerFact {
    struct IntegerFact *next;
    Sym *binding;
    FuncDef *body;
    size_t version, loop;
    KeySet values;
} IntegerFact;

/** @brief Strip nominal scalar identity when reasoning about underlying bits. */
static Type *physical(Type *t) {
    return t && t->scalarBase ? t->scalarBase : t;
}

/** @brief Exclude shared storage, pattern aliases and mutable bindings reachable through other paths. */
static bool stable(Sym *s) {
    return s && s->type && (ttIsInteger(physical(s->type)) || ttIs(physical(s->type), "bool")) &&
           !s->moduleSlot && !s->blockSlot && !s->patternBinding &&
           !(s->mut && (s->addressed || s->projectedBorrow));
}

/** @brief Find the newest valid binding fact within this function, version and loop context. */
static KeySet known(Checker *c, Sym *s, KeySet otherwise) {
    if (!stable(s)) return otherwise;
    for (IntegerFact *p = c->integerFacts; p; p = p->next)
        if (p->binding == s && p->body == c->curFunc && p->version == s->integerVersion &&
            (!s->mut || p->loop == c->integerLoop)) return p->values;
    return otherwise;
}

/** @brief Push a path-local fact with the binding's current write version. */
static void remember(Checker *c, Sym *s, KeySet facts) {
    IntegerFact *p = arenaAlloc(c->arena, sizeof *p);
    *p = (IntegerFact){c->integerFacts, s, c->curFunc, s->integerVersion, c->integerLoop, facts};
    c->integerFacts = p;
}

/** @brief Advance the written binding's version so earlier evidence cannot be reused. */
void ckInvalidateInteger(Checker *c, Expr *place) {
    if (!c->tt->hasValueDomains || !place || place->kind != EX_IDENT) return;
    Sym *s = lookup(c, place->u.ident.name);
    if (s) ++s->integerVersion;
}

/** @brief Guard expressions that might mutate a local cannot prove its value
 * at the end of the test. Immutable bindings can still use partial facts. */
static bool guardBindings(Checker *c, Expr *e, Vec *bindings) {
    if (!e) return false;
    switch (e->kind) {
    case EX_IDENT: {
        Sym *s = lookup(c, e->u.ident.name);
        if (stable(s)) {
            for (size_t k = 0; k < bindings->len; ++k)
                if (*(Sym **)vecAt(bindings, k) == s) return true;
            *(Sym **)vecPush(bindings) = s;
        }
        return true;
    }
    case EX_INT: case EX_BOOL: return true;
    case EX_BIN: {
        bool x = guardBindings(c, e->u.bin.left, bindings);
        bool y = guardBindings(c, e->u.bin.right, bindings);
        return x && y && !planCallee(e) && !planNeedOp(e);
    }
    case EX_UN: return e->prefix == PREFIX_NONE && guardBindings(c, e->u.un.operand, bindings);
    case EX_CONV: return guardBindings(c, e->u.conv.operand, bindings);
    default: return false;
    }
}

/** @brief Narrow eligible locals on the selected edge of a boolean guard. */
void ckAssumeCondition(Checker *c, Expr *condition, bool positive) {
    if (!c->tt->hasValueDomains) return;
    Vec bindings;
    vecInit(&bindings, c->arena, sizeof(Sym *));
    bool pure = guardBindings(c, condition, &bindings);
    for (size_t k = 0; k < bindings.len; ++k) {
        Sym *s = *(Sym **)vecAt(&bindings, k);
        if ((s->mut && !pure) || s->type->scalarBase) continue;
        ValueDomain d = integerSpace(c, s->type);
        Formula f = {c, s->type, s->name, &d, s};
        const ValueTest *test = formula(&f, condition, positive, 0);
        if (!test || test->values == d.full) continue;
        remember(c, s, keysAnd(c->tt->keys, test->values, known(c, s, d.full)));
    }
}

/** @brief A representation projection preserves the value. Arithmetic deliberately
 * discards the input range unless the entire expression is a constant. */
static KeySet possible(Checker *c, Type *base, const ValueDomain *space, Expr *value) {
    uint64_t key;
    Formula f = {c, base, NULL, space, NULL};
    if (constantKey(&f, value, &key)) return keysRange(c->tt->keys, key, key);
    if (value->kind == EX_IDENT) {
        Sym *s = lookup(c, value->u.ident.name);
        if (s && physical(s->type) == base) {
            const ValueDomain *d = s->type->scalarBase ? s->type->valueDomain : NULL;
            return known(c, s, d ? d->allowed : space->full);
        }
    }
    if (value->kind == EX_CONV && !planCallee(value)) {
        Expr *v = value->u.conv.operand;
        if (v->type && value->type && physical(value->type) == base &&
            (physical(v->type) == base || literalFits(v, base)))
            return possible(c, base, space, v);
    }
    if (value->type && value->type->scalarBase == base && value->type->valueDomain)
        return value->type->valueDomain->allowed;
    return space->full;
}

/** @brief Snapshot the initializer's range on a new local binding. */
void ckRememberInteger(Checker *c, Sym *binding, Expr *value) {
    if (!c->tt->hasValueDomains || !stable(binding) || !value) return;
    Type *base = physical(binding->type);
    ValueDomain d = integerSpace(c, base);
    KeySet values = possible(c, base, &d, value);
    if (values != d.full) remember(c, binding, values);
}

/** @brief Condition a dynamic recipe on the exact known set. No branch remains
 * when its truth value is fixed in this context. */
static const ValueTest *simplify(Checker *c, const ValueTest *t, KeySet possible) {
    if (!t || !t->lhs) return t;
    KeyTable *keys = c->tt->keys;
    bool both = !strcmp(t->op, "&&");
    KeySet target = keysAnd(keys, t->values, possible);
    if (target == keysAnd(keys, t->lhs->values, possible))
        return simplify(c, t->lhs, possible);
    if (target == keysAnd(keys, t->rhs->values, possible))
        return simplify(c, t->rhs, possible);
    const ValueTest *left = simplify(c, t->lhs, possible);
    KeySet remaining = both ? keysAnd(keys, possible, t->lhs->values)
                            : keysMinus(keys, possible, t->lhs->values);
    const ValueTest *right = simplify(c, t->rhs, remaining);
    if (left == t->lhs && right == t->rhs) return t;
    ValueTest *r = arenaAlloc(c->arena, sizeof *r);
    *r = *t;
    r->lhs = left;
    r->rhs = right;
    return r;
}

/** @brief Classify a construction as guaranteed, impossible or requiring a residual predicate. */
static Construction decide(Checker *c, Type *to, Expr *value) {
    const ValueDomain *d = to->valueDomain;
    Construction result = {.scalar = to, .success = true};
    if (!d) return result;
    KeySet facts = possible(c, to->scalarBase, d, value);
    if (value->type == to->scalarParent && value->type->scalarBase && value->type->valueDomain)
        facts = keysAnd(c->tt->keys, facts, value->type->valueDomain->allowed);
    KeySet valid = keysAnd(c->tt->keys, facts, d->allowed);
    if (valid != facts) {
        result.success = false;
        if (valid) result.test = simplify(c, d->test, facts);
    }
    return result;
}

/** @brief Require lexical permission and discharge the predicate now or at value freezing. */
bool ckProveConstruction(Checker *c, Type *to, Expr *value, Expr *site) {
    if (!ckDerivedUse(c, to, site, site->line, DERIVE_PACK)) return false;
    if (value->type != to->scalarParent && to->scalarParent->scalarBase &&
        !ckDerivedUse(c, to->scalarParent, site, site->line, DERIVE_LITERAL)) return false;
    Construction result = decide(c, to, value);
    if (result.success) return true;
    if (result.test && !c->inComptime) {
        int id = planCtSite(value);
        if (value->kind == EX_IDENT) {
            Sym *sym = lookup(c, value->u.ident.name);
            if (sym && sym->moduleSlot && sym->comptimeBind && !sym->mut) id = planCtBinding(sym->moduleSlot);
        }
        if (id >= 0) {
            planCtRequire(c->arena, id, to, site->line);
            return true;
        }
    }
    const char *name = typeStr(c, to);
    const char *note = arenaPrintf(c->arena, "Use %s::tryFrom(value) to return an option, or prove the constraint before construction.", name);
    ckErrorAt(c, site->line, site->span, note, result.test
              ? "cannot prove that the value satisfies '%s'" : "value is outside the domain of '%s'", name);
    return false;
}

/** @brief Check the direct parent argument and plan an optional result with one evaluation. */
Type *ckTryConstruction(Checker *c, Type *to, Expr *site) {
    if (!ckDerivedUse(c, to, site, site->line, DERIVE_PACK)) return ttError(c->tt);
    if (site->u.assoc.args.len != 1) {
        ckError(c, site->line, NULL, "tryFrom requires a single representation value");
        return ttError(c->tt);
    }
    Expr *v = *(Expr **)vecAt(&site->u.assoc.args, 0);
    Type *src = checkExpr(c, v);
    if (!src || ttIsError(src)) return ttError(c->tt);
    Type *base = to->scalarParent;
    bool literal = v->kind == EX_INT || v->kind == EX_BOOL || v->kind == EX_FLOAT ||
                   (v->kind == EX_UN && v->prefix == PREFIX_NONE && !strcmp(v->u.un.op, "-") &&
                    (v->u.un.operand->kind == EX_INT || v->u.un.operand->kind == EX_FLOAT));
    if (literal ? !literalFits(v, to->scalarBase) : src != base) {
        ckErrorAt(c, v->line, v->span, NULL, "tryFrom requires a value of type '%s'", typeStr(c, base));
        return ttError(c->tt);
    }
    if (literal) {
        if (base->scalarBase && !ckProveConstruction(c, base, v, site)) return ttError(c->tt);
        exprLiteralAs(v, base);
    }
    Construction *p = arenaAlloc(c->arena, sizeof *p);
    *p = decide(c, to, v);
    planSetConstruction(site, p);
    Type *option = ckOptionOf(c, to);
    /* A fallible literal also has a build slot. Follow its checked result
     * even though its outer node is an assertion rather than a direct call. */
    if (!c->inComptime && planCtSite(v) >= 0)
        ckCtRecord(c, site, NULL, option);
    return option;
}
