#include "legacy_analysis.h"
/* Complete the legacy place-level replay with constraints on checked AST
 * bindings. Never shorten a lifetime or synthesize a missing home argument. */
#include "check_placement.h"
#include "plan.h"

typedef struct {
    FuncDef *fn;
    TypeTable *typeTable;
    Vec returned; /* bindings supplying storage for a returned value */
    Vec writes;
    bool aggregateResult;
    bool forwarded;
    Vec copies; /* source symbol and the receiving storage depth */
    int condition;
} LifetimeWalk;

typedef struct { Sym *src; int depth; } Copy;
typedef struct { Sym *binding; bool forwarded; } ReturnUse;
typedef struct { Sym *binding; Expr *value; } Write;

/** @brief Resolve the binding behind a projected storage location. */
static Sym *root(Expr *e) {
    Expr *leaf = extcRootLeaf(e, EXTC_ROOT_FIELD | EXTC_ROOT_INDEX | EXTC_ROOT_DEREF | EXTC_ROOT_SLICE, 0);
    return leaf ? identBindOf(leaf) : NULL;
}

/** @brief Move a producer to a longer-lived destination when required. */
static void extend(Expr *site, int depth) {
    if (!site || depth < 0) return;
    if (site->kind == EX_NEW) {
        int old = anMinAt(site);
        if (old < 0) old = anLexicalLevel(site);
        if (old > depth) anSetMinAt(site, depth);
    } else if ((site->kind == EX_CALL || site->kind == EX_ASSOC || site->kind == EX_METHOD) &&
               planCallee(site) && anNeedsHome(planCallee(site))) {
        if (depth == 0 || (planArenaArg(site) > depth && anHomeDepth(site) > depth)) {
            int level = depth ? depth : ARENA_HOME;
            planSetArenaArg(site, level);
            anSetHomeDepth(site, level);
        }
    }
}

/** @brief Record copies and allocations that need a wider lifetime. */
static bool expression(void *ctx, Expr *e) {
    LifetimeWalk *w = ctx;
    if (!e) return true;
    if (e->kind == EX_NEW) {
        /* The reusable cell already belongs to the frame. Only a body
         * with a result can export such a slot beyond its local scope. */
        if (anReuse(e) && w->fn->ret) extend(e, 1);
        if (w->condition && anLexicalLevel(e) > 1) extend(e, anLexicalLevel(e) - 1);
    } else if (e->kind == EX_GENCALL && !strcmp(e->u.gencall.name, "copyInto") &&
               e->u.gencall.args.len == 3) {
        Sym *dst = root(*(Expr **)e->u.gencall.args.data);
        Sym *src = root(*(Expr **)vecAt(&e->u.gencall.args, 1));
        if (src && dst) *(Copy *)vecPush(&w->copies) = (Copy){src, dst->depth};
    }
    return astWalkExprChildren(e, &(AstVisit){.expr = expression, .ctx = w});
}

/** @brief Distinguish loop conditions from statements in the loop body. */
static bool statement(void *ctx, Stmt *s) {
    LifetimeWalk *w = ctx;
    if (!s) return true;
    if (s->kind == ST_ASSIGN && w->aggregateResult) {
        Sym *dst = root(s->u.assign.target);
        if (dst && dst->type && typeContainsRef(w->typeTable, dst->type))
            *(Write *)vecPush(&w->writes) = (Write){dst, s->u.assign.value};
    }
    if (s->kind == ST_WHILE) {
        ++w->condition;
        expression(w, s->u.whiles.cond);
        --w->condition;
        return statement(w, s->u.whiles.body);
    }
    return astWalkStmtChildren(s, &(AstVisit){expression, statement, w});
}

/** @brief Propagate the caller lifetime through factories returning records and sums.
 *
 * A factory can simply wrap its slice parameter in a record. It needs no
 * Arena argument of its own, but the allocation in wrap(new T[n]) still
 * backs the returned record. Only extend producers, never change the depth
 * or validity of a borrowed place. Scalar operands cannot carry storage.
 */
static bool returnedStorage(void *ctx, Expr *e) {
    LifetimeWalk *w = ctx;
    if (!e || !e->type || !typeContainsRef(w->typeTable, e->type)) return true;
    if (e->kind == EX_IDENT) {
        Sym *sy = identBindOf(e);
        if (!sy) return true;
        for (size_t i = 0; i < w->returned.len; ++i) {
            ReturnUse *u = vecAt(&w->returned, i);
            if (u->binding == sy && (u->forwarded || !w->forwarded)) return true;
        }
        *(ReturnUse *)vecPush(&w->returned) = (ReturnUse){sy, w->forwarded};
        return true;
    }
    if (e->kind == EX_NEW) {
        /* Direct returns already have field-sensitive placement. A copied
         * record need not export the allocation holding the record itself. */
        if (w->forwarded) extend(e, 0);
        return true;
    }
    bool before = w->forwarded;
    if (e->kind == EX_ASSOC || e->kind == EX_CALL || e->kind == EX_METHOD) {
        if (w->forwarded) extend(e, 0);
        if (planCallee(e) && planCallee(e)->extRetFresh) return true;
        w->forwarded = true;
    }
    bool ok = astWalkExprChildren(e, &(AstVisit){.expr = returnedStorage, .ctx = w});
    w->forwarded = before;
    return ok;
}

/** @brief Propagate return and projected-store obligations to their producers. */
static bool sinks(void *ctx, Stmt *s) {
    LifetimeWalk *w = ctx;
    if (s->kind == ST_RETURN && anNeedsHome(w->fn)) {
        Expr *v = s->u.ret.value;
        Sym *sy = v && v->kind == EX_IDENT ? identBindOf(v) : NULL;
        if (sy) {
            extend(sy->poolSite, 0);
            extend(sy->origin, 0);
        }
        if (v && (v->kind == EX_ASSOC || v->kind == EX_CALL || v->kind == EX_METHOD))
            extend(v, 0);
        if (w->aggregateResult) returnedStorage(w, v);
    } else if (s->kind == ST_ASSIGN && s->u.assign.target->kind != EX_IDENT) {
        Sym *dst = root(s->u.assign.target);
        if (dst) {
            for (size_t i = 0; i < w->copies.len; ++i) {
                Copy *copy = vecAt(&w->copies, i);
                if (copy->src == dst && (copy->depth || anNeedsHome(w->fn)))
                    extend(s->u.assign.value, copy->depth);
            }
        }
    }
    return astWalkStmtChildren(s, &(AstVisit){.stmt = sinks, .ctx = w});
}

/** @brief Extend checked allocation lifetimes for escaping stores and results. */
void legacyStrengthenLifetimes(Checker *c, Vec *functions) {
    for (size_t i = 0; i < functions->len; ++i) {
        FuncDef *f = *(FuncDef **)vecAt(functions, i);
        if (!f->body || !anArenaSites(f).len || f->typeParams.len ||
            (f->owner && f->owner->typeParams.len)) continue;
        /* The store/borrow solver handles reference results. Returning a
         * reference to a cache does not extend the lifetime of temporary
         * inputs that contribute only to the value of a cached field. */
        bool aggregate = f->ret && (f->ret->kind == TY_STRUCT || f->ret->kind == TY_ENUM ||
                                    f->ret->kind == TY_GENERIC || f->ret->kind == TY_ARRAY);
        LifetimeWalk w = {.fn = f, .typeTable = c->tt,
                          .aggregateResult = aggregate && anNeedsHome(f) && typeContainsRef(c->tt, f->ret)};
        vecInit(&w.copies, c->arena, sizeof(Copy));
        vecInit(&w.returned, c->arena, sizeof(ReturnUse));
        vecInit(&w.writes, c->arena, sizeof(Write));
        planEnterFunc(f);
        statement(&w, f->body);
        sinks(&w, f->body);
        for (size_t j = 0; j < w.returned.len; ++j) {
            ReturnUse use = *(ReturnUse *)vecAt(&w.returned, j);
            Sym *sy = use.binding;
            w.forwarded = use.forwarded;
            returnedStorage(&w, sy->poolSite);
            if (sy->origin != sy->poolSite) returnedStorage(&w, sy->origin);
            /* poolSite alone describes only the latest assignment. */
            for (size_t k = 0; k < w.writes.len; ++k) {
                Write *store = vecAt(&w.writes, k);
                if (store->binding == sy) returnedStorage(&w, store->value);
            }
        }
        planLeaveFunc();
    }
}
