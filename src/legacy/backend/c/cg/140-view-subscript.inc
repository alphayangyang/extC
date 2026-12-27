/* --------------------------------------- view-subscript loop-entry check
 *
 * a[i] calls a checking primitive on every access (null pointer + bounds, trapping out of range)
 * and then returns a pointer. The check is cheap, but it is a **branch** inside an inner loop body:
 * it blocks vectorization and costs a test per element. The most common subscript in a counting
 * loop body is affine in the induction variable (a[r*n + c]), and for those the whole trip range is
 * known before entry.
 *
 * The analysis reads the trip range off the loop as it will actually run: the induction variable
 * advances by one per round, the condition is '<', '<=', '>' or '>=' against a loop-invariant
 * limit, so the trip is exactly [k, L-1], [k, L], [L+1, k] or [L, k]; one range check per
 * (view, coef, base) is emitted before the loop and the body switches to bare pointer access. A
 * hand-written "while i < n { ...; i = i + 1 }" and a desugared "for i in lo..hi" are the same
 * shape here: the lowering makes the step the last statement of the body, and that is what is
 * recognized, so the two need no separate rule.
 *
 * This is a proof, not a pattern match. An affine index is monotone in the induction variable, so
 * its range over the trip is exactly the value at the two endpoints; extc_checkSpan evaluates both
 * endpoints in __int128 and compares them with [0, len), so a partial overflow inside the index
 * arithmetic cannot make the proof optimistic (that case traps instead of guessing). The guard
 * around the check is the loop condition at entry, so an empty trip never traps. Out of range still
 * traps with the same message "trap: index %lld out of range (length %lld)", reported at loop
 * entry for the **first element the loop would have touched out of range** (the walk is followed
 * to the crossing point), so a hoisted loop and a per-element one name the same index.
 *
 * Only this conservative tier is done; when anything cannot be proved the whole loop keeps its
 * per-element checks:
 *   - the body contains a call / allocation / trap / early exit, or the condition can call: the
 *     entry check would run before the first round and could trap earlier (a checked conversion
 *     traps too, unless its value is a literal that provably fits);
 *   - the condition is '!=' or '==': the loop can run past the limit, so the trip is not an
 *     interval;
 *   - the step is not exactly +-1: a wider step puts the last value off the endpoints, and
 *     rounding it would need a division per subscript;
 *   - the subscript is not "[C *] k" plus one "+- B" with C and B loop-invariant: recomputing a
 *     differently associated tree could wrap where the element access wraps;
 *   - the index type is not i64, the limit is not a signed built-in integer (a lowering temporary
 *     with no recorded type is allowed: the checker already required the range of a `for` to have
 *     the induction variable's type, and that variable is checked to be a signed 64-bit one), or a
 *     quantity read by coef/base/limit is assigned or declared in the body (the check is emitted
 *     where a body-local name is not even in scope);
 *   - the view object is not a plain identifier, the view itself is rebound in the body, or the
 *     site is inside a conditional branch: not accepted;
 *   - a write in the body goes through a reference or a dereference: its target cannot be named and
 *     no aliasing is assumed, so the loop keeps its checks. Storing into element storage
 *     ("v[i] = x") is not a rebinding and stays allowed;
 *   - an @unchecked body (the author turned checks off) or a coroutine body (a state machine
 *     shape): don't touch it.
 *
 * Bare access is recorded by node identity: g->hoistedIdx holds the EX_INDEX nodes already covered,
 * and exIndex consults the table to decide between the checking primitive and a bare pointer.
 * Nested loops append their own entries and truncate the length back to the entry mark when leaving
 * the body.
 */

/** @brief One view-subscript site covered by a loop-entry check. */
typedef struct {
    const char *view;   /* the view object's C name */
    const char *coef;   /* the coef of the subscript = coef*k + base (a C expression) */
    const char *base;   /* as above, base (a C expression without k) */
    int         line;   /* the site's line number (for the trap) */
    Expr       *site;   /* the covered EX_INDEX node */
} HoistedIdx;

/** @brief The certified shape of a view subscript: coef*k + base, both sides as C text. */
typedef struct {
    const char *coef;     /* C text of the coefficient: "0", "1", "-1" or an invariant expression */
    const char *base;     /* C text of the constant term (never NULL; "0" when there is none) */
    bool        hasVar;   /* whether the value depends on the induction variable */
    Expr       *scale;    /* the coefficient's expression (NULL for a literal coefficient) */
    Expr       *baseExpr; /* the constant term's expression (NULL when it is 0) */
} Affine;

/**
 * @brief The trip range of a unit-step counting loop, read off its condition.
 *
 * The induction variable runs from its value at loop entry to the last value by one per round. With
 * a unit step the trip is exact: [k, L-1] and [k, L] when it grows, [L+1, k] and [L, k] when it
 * shrinks, where L is the limit and inclusivity depends on the comparison. An empty trip is the
 * case where the entry condition is already false.
 */
typedef struct {
    Expr *limitExpr;   /* the condition's other operand, evaluated once at loop entry */
    bool  ascending;   /* the induction variable grows */
    bool  inclusive;   /* the limit itself belongs to the trip */
} Trip;

/**
 * @brief The C name of an identifier: when the checker renamed it (shadowing, or a suffix on
 *        `__extc_hi`), the renamed one is used.
 *
 * @param e  The expression; returns NULL when it is not `EX_IDENT`.
 */
static const char *identCName(const Expr *e) {
    if (!e || e->kind != EX_IDENT) return NULL;
    const char *cn = planCName(e);
    return cn ? cn : e->u.ident.name;
}

/**
 * @brief Does e contain an identifier whose C name is name?
 *
 * Every node kind that carries a subexpression is looked through; a name reached through a
 * conversion, a field, a subscript or a dereference still counts (missing one there would make
 * "the limit does not mention the loop variable" wrongly true for i64(k)).
 *
 * @param e     The expression to search.
 * @param name  The C name to compare against.
 * @return      true when the name occurs in the expression tree.
 */
static bool exprHasIdent(const Expr *e, const char *name) {
    if (!e || !name) return false;
    switch (e->kind) {
    case EX_IDENT: {
        const char *cn = identCName(e);
        return cn && strcmp(cn, name) == 0;
    }
    case EX_BIN: return exprHasIdent(e->u.bin.left, name) || exprHasIdent(e->u.bin.right, name);
    case EX_UN: return exprHasIdent(e->u.un.operand, name);
    case EX_CONV: return exprHasIdent(e->u.conv.operand, name);
    case EX_FIELD: return exprHasIdent(e->u.field.obj, name);
    case EX_INDEX: return exprHasIdent(e->u.index.obj, name) || exprHasIdent(e->u.index.index, name);
    case EX_DEREF: return exprHasIdent(e->u.deref.operand, name);
    case EX_SIGN: return exprHasIdent(e->u.sign.operand, name);
    default: return false;
    }
}

/**
 * @brief Is this expression exactly the induction variable?
 *
 * @param e    The expression.
 * @param var  The induction variable's C name.
 * @return     true when e is a plain identifier named var.
 */
static bool isVarExpr(const Expr *e, const char *var) {
    if (!e || !var || e->kind != EX_IDENT) return false;
    const char *cn = identCName(e);
    return cn && strcmp(cn, var) == 0;
}

/**
 * @brief Is this type one of the signed built-in integers, the ones a comparison can be recomputed
 *        in int64_t without changing its meaning?
 *
 * u64 is deliberately excluded: an (int64_t) cast would reinterpret values above INT64_MAX, so the
 * entry check could disagree with the condition it replaces.
 *
 * @param g  The generator (needs subst for generic instances).
 * @param t  The type to test (may be NULL).
 * @return   true for i8, i16, i32 and i64.
 */
static bool isSignedIntType(CG *g, Type *t) {
    t = t ? ttBase(subst(g, t)) : NULL;
    if (!t || t->kind != TY_BUILTIN) return false;
    return ttIs(t, "i8") || ttIs(t, "i16") || ttIs(t, "i32") || ttIs(t, "i64");
}

/**
 * @brief Read an integer literal (a plain one or a negated one) as a value.
 *
 * @param e    The expression to read.
 * @param out  The value read (written only on success).
 * @return     true when e is an integer literal or a negation of one.
 */
static bool intLiteral(const Expr *e, long long *out) {
    if (!e) return false;
    if (e->kind == EX_INT) { *out = e->u.ival; return true; }
    if (e->kind == EX_UN && e->u.un.op && strcmp(e->u.un.op, "-") == 0) {
        long long v = 0;
        if (!intLiteral(e->u.un.operand, &v)) return false;
        *out = -v;
        return true;
    }
    return false;
}


/**
 * @brief Is this conversion provably unable to trap?
 *
 * A conversion the checker did not mark checked is a plain C cast. A checked one runs
 * `extc_narrowI` / `extc_narrowU` / `extc_convFloat`, which trap when the value does not fit its
 * target type -- and that trap happens inside a round of the loop, so hoisting the subscript check
 * ahead of it would change which trap a failing program reports. A literal that already fits cannot
 * make the check trap (the `u8(9)` in a comparison is the common shape), and a lossless conversion
 * is a cast, so both stay pure. Anything else may trap and is treated like a call.
 *
 * @param e  The `EX_CONV` node.
 * @return   true when evaluating the conversion can neither trap nor call anything.
 */
static bool convCannotTrap(const Expr *e) {
    if (!planConvCheck(e)) return true;
    Type *t = e->u.conv.type;
    const Expr *x = e->u.conv.operand;
    if (!t || t->kind != TY_BUILTIN || !x) return false;
    long long v = 0;
    if (!intLiteral(x, &v)) return false;
    const int bits = ttIntBits(t);
    if (bits <= 0 || bits > 64) return false;   /* not an integer: not a conversion this tier reads */
    if (ttIntSigned(t)) {
        if (bits == 64) return true;           /* i64 -> i64: nothing can be out of range */
        const long long lim = 1LL << (bits - 1);
        return v >= -lim && v < lim;
    }
    if (bits == 64) return v >= 0;              /* u64: every non-negative int64 fits */
    return v >= 0 && (unsigned long long)v < (1ULL << bits);
}
/** @brief Does the body contain something that hoisting the check would change: a call, an
 *         allocation, a trap, an early exit, a lambda... */
static bool hoistForbiddenExpr(const Expr *e);

/**
 * @brief Read a subscript as coef*k + base, with the loop variable occurring exactly once, as a
 *        whole factor, and everything else loop-invariant; false when it is not provable.
 *
 * The accepted shape is deliberately narrower than "any affine expression": one "[C *] k" with at
 * most one "+- B" around it, where C and B are pure and loop-invariant. The reason is that the
 * entry check recomputes coef*k + base, and that recomputation has to evaluate the same products
 * and sums as the element access does. In a tree like (2*k + 3)*n the element access wraps at a
 * different point than 2*(n*k) + 3*n would, so a proof about the endpoint values says nothing about
 * what the wrapping C code computes; those shapes fall back to per-element checks, which is always
 * correct, only slower.
 *
 * With this shape, and with extc_checkSpan proving that no intermediate product leaves int64_t, the
 * recomputation is the exact integer value at both endpoints, and monotonicity of an affine
 * function then covers every value the loop visits.
 *
 * @param g    The generator (temporary text is allocated in its arena).
 * @param e    The subscript expression.
 * @param var  The induction variable's C name.
 * @param out  The split form of e (written only on success).
 * @return     true when e has the certified shape.
 */
static bool certAffine(CG *g, Expr *e, const char *var, Affine *out) {
    if (!g || !e || !var || !out) return false;
    *out = (Affine){ "0", "0", false, NULL, NULL };
    if (!exprHasIdent(e, var)) {
        if (hoistForbiddenExpr(e)) return false;
        out->base = genExpr(g, e);
        out->baseExpr = e;
        return true;
    }
    if (isVarExpr(e, var)) {
        out->coef = "1";
        out->hasVar = true;
        return true;
    }
    if (e->kind != EX_BIN || !e->u.bin.op) return false;
    Expr *l = e->u.bin.left, *r = e->u.bin.right;
    if (!l || !r) return false;
    const char *op = e->u.bin.op;
    const bool lv = exprHasIdent(l, var), rv = exprHasIdent(r, var);
    if (strcmp(op, "*") == 0) {
        if (lv == rv) return false;
        Expr *mul = lv ? l : r, *fac = lv ? r : l;
        if (!isVarExpr(mul, var) || hoistForbiddenExpr(fac)) return false;
        out->coef = genExpr(g, fac);
        out->hasVar = true;
        out->scale = fac;
        return true;
    }
    if (strcmp(op, "+") != 0 && strcmp(op, "-") != 0) return false;
    if (lv == rv) return false;
    const bool varLeft = lv;
    Expr *inv = varLeft ? r : l;
    Expr *varSide = varLeft ? l : r;
    if (hoistForbiddenExpr(inv)) return false;
    Affine m;
    if (!certAffine(g, varSide, var, &m)) return false;
    if (!m.hasVar || m.scale != NULL || m.baseExpr != NULL) return false;
    /* "B - C*k" negates the coefficient; "C*k - B" negates the constant term. */
    const bool negateCoef = (!varLeft && strcmp(op, "-") == 0);
    if (negateCoef) out->coef = m.scale ? arenaPrintf(g->arena, "(-%s)", m.coef) : "-1";
    else out->coef = m.coef;
    out->scale = m.scale;
    out->hasVar = true;
    const char *invText = genExpr(g, inv);
    out->base = (varLeft && strcmp(op, "-") == 0) ? arenaPrintf(g->arena, "(-%s)", invText) : invText;
    out->baseExpr = inv;
    return true;
}

/**
 * @brief Collect the C names a loop-invariant subexpression reads; false when it is not something
 *        the entry check may evaluate once (a call, an allocation, a trap, a lambda).
 *
 * The caller compares every collected name with the body's writes and declarations. A pure
 * expression re-evaluated at loop entry has the same value as in every round only while what it
 * reads does not change, and a name the body declares is not in scope at entry at all.
 *
 * @param e      The expression (NULL counts as reading nothing).
 * @param var    The induction variable's C name; reading it is not recorded, the trip range already
 *               accounts for it.
 * @param names  The collected result (const char *).
 * @return       true when the expression may be evaluated once at loop entry.
 */
static bool hoistReadIdents(const Expr *e, const char *var, Vec *names) {
    if (!e) return true;
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STR: case EX_NULL: return true;
    case EX_IDENT: {
        const char *cn = identCName(e);
        if (!cn) return false;
        if (var && strcmp(cn, var) == 0) return true;
        *(const char **)vecPush(names) = cn;
        return true;
    }
    case EX_BIN: return hoistReadIdents(e->u.bin.left, var, names)
                    && hoistReadIdents(e->u.bin.right, var, names);
    case EX_UN: return hoistReadIdents(e->u.un.operand, var, names);
    case EX_CONV: return hoistReadIdents(e->u.conv.operand, var, names);
    case EX_FIELD: return hoistReadIdents(e->u.field.obj, var, names);
    case EX_INDEX: return hoistReadIdents(e->u.index.obj, var, names)
                       && hoistReadIdents(e->u.index.index, var, names);
    case EX_DEREF: return hoistReadIdents(e->u.deref.operand, var, names);
    case EX_SIGN: return hoistReadIdents(e->u.sign.operand, var, names);
    default: return false;
    }
}
/** @brief Is `name` already in `names` (`const char *`)? */
static bool nameInVec(const Vec *names, const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < names->len; i++)
        if (strcmp(*(const char **)vecAt((Vec *)names, i), name) == 0) return true;
    return false;
}

/** @brief Does the body contain something that hoisting the check would change: a call, an
 *         allocation, a trap, an early exit, a lambda... */
static bool hoistForbiddenExpr(const Expr *e);

/**
 * @brief Does the statement tree contain a construct forbidden for hoisting the check (an early
 *        exit, a call, a trap, a conditional evaluation)?
 *
 * An early exit is hard-forbidden: moving the check of `a[k]` to loop entry means trapping before a
 * `break`/`return`. A conditionally evaluated expression (`??`, short-circuit evaluation, a call) is
 * the same: evaluating it once at entry changes how many times its side effects happen.
 *
 * @param s  The statement.
 */
static bool hoistForbiddenStmt(const Stmt *s) {
    if (!s) return false;
    switch (s->kind) {
    case ST_VAR: return hoistForbiddenExpr(s->u.var.init);
    case ST_ASSIGN:
        return hoistForbiddenExpr(s->u.assign.target) || hoistForbiddenExpr(s->u.assign.value)
            || hoistForbiddenExpr(s->u.assign.opExpr);
    case ST_EXPR: return hoistForbiddenExpr(s->u.expr.expr);
    case ST_IF:
        return hoistForbiddenExpr(s->u.ifs.cond) || hoistForbiddenStmt(s->u.ifs.thenBody)
            || hoistForbiddenStmt(s->u.ifs.elseBody);
    case ST_WHILE:
        return hoistForbiddenExpr(s->u.whiles.cond) || hoistForbiddenStmt(s->u.whiles.body);
    case ST_BLOCK:
        for (size_t i = 0; i < s->u.block.stmts.len; i++)
            if (hoistForbiddenStmt(*(Stmt **)vecAt((Vec *)&s->u.block.stmts, i))) return true;
        return false;
    case ST_MATCH: {
        if (hoistForbiddenExpr(s->u.match.scrutinee)) return true;
        for (size_t i = 0; i < s->u.match.arms.len; i++) {
            MatchArm *arm = *(MatchArm **)vecAt((Vec *)&s->u.match.arms, i);
            if (arm && hoistForbiddenStmt(arm->body)) return true;
        }
        return false;
    }
    /* Only the allowed kinds are listed: `break`/`continue`/`return`/`trap`/`yield`/`domain` and any
     * statement kind added later fall to default and are always forbidden (fall back to per-element
     * checks, semantics unchanged). */
    default: return true;
    }
}

/** @brief Does `e` contain a forbidden construct (only the node kinds that can appear in a pure
 *         expression are examined; anything else is forbidden)?
 *
 * A conversion is pure: it turns one value into another and cannot trap, call, or be skipped, so
 * the scan looks through it. Without that, `i64(v[i])` -- the shape nearly every byte loop has --
 * would read as a side effect and no loop containing one would ever hoist its bounds test. */
static bool hoistForbiddenExpr(const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STR: case EX_IDENT: case EX_NULL: return false;
    case EX_BIN:
        /* An operator may be resolved by the checker into a method call (`cout << x`, a user-defined
         * operator, array `==` going through `extc_eq`), or deferred until instantiation -- all
         * calls, so none of them is a pure expression. */
        if (planCallee(e) || planNeedOp(e)) return true;
        return hoistForbiddenExpr(e->u.bin.left) || hoistForbiddenExpr(e->u.bin.right);
    case EX_UN:
        if (planCallee(e) || planNeedOp(e)) return true;
        return hoistForbiddenExpr(e->u.un.operand);
    case EX_CONV:
        /* A checked conversion traps (narrowing, a sign change, float -> integer), and the
         * conversion runs inside a round of this very loop: moving the range check of the
         * subscript ahead of it would change which trap fires first, and with it the message a
         * failing program shows. A lossless conversion is a plain C cast, so it stays pure. */
        return !convCannotTrap(e) || hoistForbiddenExpr(e->u.conv.operand);
    case EX_FIELD: return hoistForbiddenExpr(e->u.field.obj);
    case EX_INDEX: return hoistForbiddenExpr(e->u.index.obj) || hoistForbiddenExpr(e->u.index.index);
    case EX_DEREF: return hoistForbiddenExpr(e->u.deref.operand);
    case EX_SIGN: return hoistForbiddenExpr(e->u.sign.operand);
    case EX_ARRAYLIT: {
        for (size_t i = 0; i < e->u.arraylit.elems.len; i++)
            if (hoistForbiddenExpr(*(Expr **)vecAt((Vec *)&e->u.arraylit.elems, i))) return true;
        return false;
    }
    default: return true;
    }
}

/** @brief Collect the view-subscript sites that certainly execute every round (does not cross
 *         conditional branches or inner loops). */
static void hoistSitesExpr(Expr *e, Vec *sites);

/**
 * @brief Collect the view-subscript sites that certainly execute every round along a statement
 *        chain.
 *
 * Only unconditional statements are crossed: the statement chain of `ST_BLOCK`, the initializer of
 * `ST_VAR`, both sides of an assignment, expression statements. Sites inside `if`/`match` branches
 * and inner `while` loops do not count as "executed every round" (not entered); a skipped site keeps
 * going through the per-element check, semantics unchanged.
 *
 * @param g      The generator.
 * @param s      The statement.
 * @param sites  The collected result (`Expr *`).
 */
static void hoistSitesStmt(CG *g, Stmt *s, Vec *sites) {
    (void)g;
    if (!s) return;
    switch (s->kind) {
    case ST_BLOCK: {
        Stmt *step = planForStep(s);
        for (size_t i = 0; i < s->u.block.stmts.len; i++) {
            Stmt *one = *(Stmt **)vecAt(&s->u.block.stmts, i);
            if (step && one == step) continue;   /* the step of a for runs only at the end of each round and is not collected here */
            hoistSitesStmt(g, one, sites);
        }
        return;
    }
    case ST_VAR: hoistSitesExpr(s->u.var.init, sites); return;
    case ST_ASSIGN:
        hoistSitesExpr(s->u.assign.target, sites);
        hoistSitesExpr(s->u.assign.value, sites);
        return;
    case ST_EXPR: hoistSitesExpr(s->u.expr.expr, sites); return;
    /* An `if` condition is evaluated every round, so its subscripts are covered too; the two
     * branches are not (a subscript there runs only on the rounds the branch is taken). */
    case ST_IF: hoistSitesExpr(s->u.ifs.cond, sites); return;
    default: return;
    }
}

/** @brief The view-subscript sites in an expression (only pure expressions are crossed;
 *         side-effecting nodes are already blocked as forbidden). */
static void hoistSitesExpr(Expr *e, Vec *sites) {
    if (!e) return;
    switch (e->kind) {
    case EX_INDEX:
        *(Expr **)vecPush(sites) = e;
        hoistSitesExpr(e->u.index.obj, sites);
        hoistSitesExpr(e->u.index.index, sites);
        return;
    case EX_BIN:
        hoistSitesExpr(e->u.bin.left, sites);
        hoistSitesExpr(e->u.bin.right, sites);
        return;
    case EX_UN: hoistSitesExpr(e->u.un.operand, sites); return;
    case EX_FIELD: hoistSitesExpr(e->u.field.obj, sites); return;
    case EX_CONV: hoistSitesExpr(e->u.conv.operand, sites); return;
    case EX_DEREF: hoistSitesExpr(e->u.deref.operand, sites); return;
    default: return;
    }
}

/**
 * @brief The C name of the identifier an assignment target is rooted at: s.f becomes s, s.a[0]
 *        becomes s; NULL when the target is not rooted at a plain identifier.
 *
 * Collecting the root instead of only a bare target is what makes "the body does not write s" catch
 * a write to s.f while a check reads s.len.
 *
 * @param t  The assignment target.
 * @return   The root identifier's C name, or NULL.
 */
static const char *targetRootName(const Expr *t) {
    while (t) {
        switch (t->kind) {
        case EX_IDENT: return identCName(t);
        case EX_FIELD: t = t->u.field.obj; break;
        case EX_INDEX: t = t->u.index.obj; break;
        case EX_DEREF: t = t->u.deref.operand; break;
        default: return NULL;
        }
    }
    return NULL;
}

/**
 * @brief Does this write land on element storage rather than on a binding?
 *
 * The entry check reads the view's @c .len once, before the loop, so only a write that can replace
 * a *binding* invalidates that read. @c v[i] = x stores through a view and changes no binding, so it
 * does not force the loop back to per-element checks -- and it is the common shape (a[i] = b[i]).
 * @c v = w, @c s.f = w and @c p[0].f = w do change a binding.
 *
 * @param t  The assignment target.
 * @return   true when the target is rooted at an element access.
 */
static bool targetIsElement(const Expr *t) {
    while (t) {
        switch (t->kind) {
        case EX_INDEX: return true;
        case EX_FIELD: t = t->u.field.obj; break;
        case EX_IDENT: return false;
        default: return false;
        }
    }
    return false;
}

/**
 * @brief Is this write made through a reference, so that its target is not a name the analysis can
 *        compare against the names its check reads?
 *
 * The proof assumes a view's @c .len stays what it was at entry. A write through a reference can
 * land on any variable the reference points at, including a local view, so accepting it would need a
 * real alias analysis; such a body turns the whole loop down instead (per-element checks stay,
 * semantics unchanged). A @c ?ref field write is a write into heap storage, but it is rejected by the
 * same rule so the boundary stays one sentence: no aliasing assumptions at all.
 *
 * @param t  The assignment target.
 * @return   true when the target's chain contains a dereference or is rooted at a reference.
 */
static bool targetWritesThroughRef(const Expr *t) {
    const Expr *root = NULL;
    while (t) {
        switch (t->kind) {
        case EX_IDENT: root = t; t = NULL; break;
        case EX_FIELD: t = t->u.field.obj; break;
        case EX_INDEX: t = t->u.index.obj; break;
        default: return true;   /* EX_DEREF and any node kind added later */
        }
    }
    return root && root->type && root->type->kind == TY_REF;
}

/** @brief Collect the C names of the bindings assigned in the body, skipping one statement (the
 *         loop step, which only advances the induction variable).
 *
 * Element stores (@c v[i] = x) are not collected: they change no binding, and only a binding change
 * can invalidate the @c .len the entry check read. A write through a reference is reported through
 * @p aliasing instead, because the analysis cannot name its target (see
 * ::targetWritesThroughRef).
 *
 * @param s        The body.
 * @param names    The collected result (const char *).
 * @param aliasing Set to true when a write through a reference was found.
 * @param skip     A statement not to look at, or NULL.
 */
static void hoistWrites(Stmt *s, Vec *names, bool *aliasing, const Stmt *skip) {
    if (!s || s == skip || !aliasing) return;
    switch (s->kind) {
    case ST_ASSIGN: {
        Expr *tg = s->u.assign.target;
        if (!tg) return;
        if (targetWritesThroughRef(tg)) { *aliasing = true; return; }
        if (targetIsElement(tg)) return;
        const char *cn = targetRootName(tg);
        if (cn) *(const char **)vecPush(names) = cn;
        return;
    }
    case ST_BLOCK:
        for (size_t i = 0; i < s->u.block.stmts.len; i++) {
            Stmt *one = *(Stmt **)vecAt(&s->u.block.stmts, i);
            if (one == skip) continue;
            hoistWrites(one, names, aliasing, skip);
        }
        return;
    case ST_IF:
        hoistWrites(s->u.ifs.thenBody, names, aliasing, skip);
        hoistWrites(s->u.ifs.elseBody, names, aliasing, skip);
        return;
    case ST_WHILE: hoistWrites(s->u.whiles.body, names, aliasing, skip); return;
    case ST_MATCH:
        for (size_t i = 0; i < s->u.match.arms.len; i++) {
            MatchArm *arm = *(MatchArm **)vecAt(&s->u.match.arms, i);
            if (arm) hoistWrites(arm->body, names, aliasing, skip);
        }
        return;
    default: return;
    }
}
/** @brief Collect the names declared in the body (`var`, match bindings; a for step declares no new
 *         name).
 *
 * The entry check is emitted **before** the loop, where names declared in the body are not in scope
 * yet: using them as the constant term of an affine form would make the generated C reference an
 * undeclared identifier (`off` in `a[off]` is exactly that). They are collected once and the sites
 * are rejected by name -- the check falls back to per-element, semantics unchanged, only without the
 * hoisting.
 */
static void hoistDecls(Stmt *s, Vec *names) {
    if (!s) return;
    switch (s->kind) {
    case ST_VAR: {
        const char *cn = planCName(s);
        if (cn) *(const char **)vecPush(names) = cn;
        return;
    }
    case ST_BLOCK: {
        Stmt *step = planForStep(s);
        for (size_t i = 0; i < s->u.block.stmts.len; i++) {
            Stmt *one = *(Stmt **)vecAt(&s->u.block.stmts, i);
            if (step && one == step) continue;
            hoistDecls(one, names);
        }
        return;
    }
    case ST_IF:
        hoistDecls(s->u.ifs.thenBody, names);
        hoistDecls(s->u.ifs.elseBody, names);
        return;
    case ST_WHILE: hoistDecls(s->u.whiles.body, names); return;
    case ST_MATCH:
        for (size_t i = 0; i < s->u.match.arms.len; i++) {
            MatchArm *arm = *(MatchArm **)vecAt(&s->u.match.arms, i);
            if (!arm) continue;
            for (size_t k = 0; k < arm->binds.len; k++) {
                const char *cn = *(const char **)vecAt(&arm->binds, k);
                if (cn) *(const char **)vecPush(names) = cn;
            }
            hoistDecls(arm->body, names);
        }
        return;
    default: return;
    }
}

/**
 * @brief Identify the step of a unit-step counting loop: the last statement of the body advances one
 *        variable by exactly one.
 *
 * A desugared "for k in lo..hi" has this step as the last statement of its body, so recognizing the
 * statement rather than the lowering is what makes a hand-written
 * "while i < n { ...; i = i + 1 }" and a range-for one and the same analysis.
 *
 * @param step  The candidate step statement.
 * @param var   The induction variable's C name (written only on success).
 * @param dir   +1 when it increments, -1 when it decrements (written only on success).
 * @return      true when the statement is exactly "v = v +- 1", "v += 1" or "v -= 1".
 */
static bool unitStepVar(const Stmt *step, const char **var, int *dir) {
    if (!step || step->kind != ST_ASSIGN) return false;
    /* A type may define `+=` itself, which turns the step into a method call; only then is the
     * value not the literal this analysis needs. A builtin compound assignment keeps its resolved
     * `opExpr` (`i + 1`) although codegen emits `i += 1`, so `opExpr` alone is not a rejection. */
    if (planCompoundCall(step)) return false;
    if (step->u.assign.opExpr && planCallee(step->u.assign.opExpr)) return false;
    Expr *tgt = step->u.assign.target;
    if (!tgt || tgt->kind != EX_IDENT) return false;
    const char *cn = identCName(tgt);
    if (!cn) return false;
    Expr *v = step->u.assign.value;
    if (!v) return false;
    long long c = 0;
    if (step->u.assign.op) {
        if (!intLiteral(v, &c)) return false;
        if (strcmp(step->u.assign.op, "-=") == 0) c = -c;
        else if (strcmp(step->u.assign.op, "+=") != 0) return false;
    } else {
        if (v->kind != EX_BIN || !v->u.bin.op) return false;
        Expr *l = v->u.bin.left, *r = v->u.bin.right;
        if (!l || !r) return false;
        const char *op = v->u.bin.op;
        if (isVarExpr(l, cn) && !exprHasIdent(r, cn)) {
            long long k = 0;
            if (!intLiteral(r, &k)) return false;
            if (strcmp(op, "+") == 0) c = k;
            else if (strcmp(op, "-") == 0) c = -k;
            else return false;
        } else if (isVarExpr(r, cn) && !exprHasIdent(l, cn)) {
            if (strcmp(op, "+") != 0) return false;
            if (!intLiteral(l, &c)) return false;
        } else {
            return false;
        }
    }
    if (c != 1 && c != -1) return false;
    *var = cn;
    *dir = c > 0 ? 1 : -1;
    return true;
}

/**
 * @brief Read the trip range of a counting loop off its condition, when the condition is an
 *        interval comparison against a loop-invariant signed integer.
 *
 * Accepted: "k < L", "k <= L", "k > L", "k >= L" and their mirrored forms "L > k", "L >= k", with L
 * free of k. "!=" and "==" are rejected on purpose: a loop whose variable walks past the limit
 * without hitting it still executes its body, so it is not an interval and an endpoint check could
 * miss an out-of-range element.
 *
 * @param g    The generator (needs subst to look through generic instances).
 * @param cond The loop condition.
 * @param var  The induction variable's C name.
 * @param t    The trip range read (written only on success).
 * @return     true when the condition is an interval comparison.
 */
static bool compareLimit(CG *g, const Expr *cond, const char *var, Trip *t) {
    if (!g || !cond || !var || !t) return false;
    if (cond->kind != EX_BIN || !cond->u.bin.op) return false;
    const char *op = cond->u.bin.op;
    Expr *l = cond->u.bin.left, *r = cond->u.bin.right;
    if (!l || !r) return false;
    Expr *lim = NULL;
    bool varLeft = false;
    if (isVarExpr(l, var) && !exprHasIdent(r, var)) { lim = r; varLeft = true; }
    else if (isVarExpr(r, var) && !exprHasIdent(l, var)) { lim = l; varLeft = false; }
    else return false;
    bool asc = false, incl = false;
    if (strcmp(op, "<") == 0) { asc = true; incl = false; }
    else if (strcmp(op, "<=") == 0) { asc = true; incl = true; }
    else if (strcmp(op, ">") == 0) { asc = false; incl = false; }
    else if (strcmp(op, ">=") == 0) { asc = false; incl = true; }
    else return false;
    if (!varLeft) asc = !asc;    /* "L < k" is "k > L" */
    if (lim->type && !isSignedIntType(g, lim->type)) return false;

    t->limitExpr = lim;
    t->ascending = asc;
    t->inclusive = incl;
    return true;
}

/**
 * @brief Emit one entry range check per (view, coef, base) for the view subscripts of a loop body
 *        that runs every round, leaving the body to index bare; emit nothing when it cannot be
 *        proved.
 *
 * The trip range is read off the loop as it runs (see compareLimit and unitStepVar). With a unit
 * step the range of the induction variable is exactly [k, last], so an affine index reaches its
 * extremes at the two endpoints; extc_checkSpan checks those two values against [0, len) without
 * assuming anything about overflow. The guard is the loop condition at entry, so a loop that never
 * runs does not trap. The step is skipped when collecting the body's writes: it is the one write to
 * the induction variable that the analysis already accounts for.
 *
 * Every rejection falls back to per-element checks for the whole loop: semantics unchanged, only
 * slower.
 *
 * @param g  The generator (uses tmpSeq, arena, path).
 * @param s  The while statement; the caller guarantees !condTemps && !ownLevel and that the function
 *           body has not turned checks off.
 */
static void loopHoistWhile(CG *g, Stmt *s) {
    if (!g || !s || g->uncheckedBody || g->coroFunc) return;
    Stmt *body = s->u.whiles.body;
    Expr *cond = s->u.whiles.cond;
    if (!body || body->kind != ST_BLOCK || !cond) return;
    if (body->u.block.stmts.len == 0) return;
    if (hoistForbiddenStmt(body) || hoistForbiddenExpr(cond)) return;

    /* the step is the body's last statement. A redirected step (iterator for) is not a counting
     * loop. */
    Stmt *step = *(Stmt **)vecAt(&body->u.block.stmts, body->u.block.stmts.len - 1);
    if (planForStep(body) && planForStep(body) != step) return;
    const char *var = NULL;
    int dir = 0;
    if (!unitStepVar(step, &var, &dir)) return;
    Trip trip = { NULL, false, false };
    if (!compareLimit(g, cond, var, &trip)) return;
    if (trip.ascending != (dir > 0)) return;   /* the step would walk away from the limit */

    Type *vt = step->u.assign.target ? step->u.assign.target->type : NULL;
    if (!isSignedIntType(g, vt)) return;

    /* who is assigned in the body: the induction variable (other than in the step), the limit, the
     * constant terms and the view object itself must not change. A write through a reference is not
     * a name the analysis can compare, so such a body keeps its per-element checks. */
    Vec writes; vecInit(&writes, g->arena, sizeof(const char *));
    bool aliasing = false;
    hoistWrites(body, &writes, &aliasing, step);
    if (aliasing || nameInVec(&writes, var)) return;

    Vec decls; vecInit(&decls, g->arena, sizeof(const char *));
    hoistDecls(body, &decls);
    if (nameInVec(&decls, var)) return;

    /* the limit is read once at entry instead of once per round: every name it reads must be
     * invariant, and none of them may be declared by the body (not in scope at entry). */
    Vec limIds; vecInit(&limIds, g->arena, sizeof(const char *));
    if (!hoistReadIdents(trip.limitExpr, var, &limIds)) return;
    for (size_t i = 0; i < limIds.len; i++) {
        const char *one = *(const char **)vecAt(&limIds, i);
        if (nameInVec(&writes, one) || nameInVec(&decls, one)) return;
    }

    Vec sites; vecInit(&sites, g->arena, sizeof(Expr *));
    hoistSitesStmt(g, body, &sites);

    Vec picks; vecInit(&picks, g->arena, sizeof(HoistedIdx));
    for (size_t i = 0; i < sites.len; i++) {
        Expr *site = *(Expr **)vecAt(&sites, i);
        Expr *obj = site->u.index.obj;
        Expr *ix = site->u.index.index;
        if (!obj || obj->kind != EX_IDENT || !ix || idxHoisted(g, site)) continue;
        Type *ot = obj->type;
        if (!ot || ot->kind == TY_REF) continue;
        if (!isView(ttBase(subst(g, ot)))) continue;
        Type *it = ix->type ? ttBase(subst(g, ix->type)) : NULL;
        if (!it || !ttIs(it, "i64")) continue;
        const char *view = identCName(obj);
        if (!view || nameInVec(&writes, view) || nameInVec(&decls, view)) continue;
        Affine af;
        if (!certAffine(g, ix, var, &af)) continue;
        Vec ids; vecInit(&ids, g->arena, sizeof(const char *));
        bool bad = !hoistReadIdents(af.scale, var, &ids) || !hoistReadIdents(af.baseExpr, var, &ids);
        for (size_t k = 0; k < ids.len && !bad; k++) {
            const char *one = *(const char **)vecAt(&ids, k);
            if (nameInVec(&writes, one) || nameInVec(&decls, one)) bad = true;
        }
        if (bad) continue;
        HoistedIdx *h = vecPush(&picks);
        h->view = view;
        h->coef = af.coef;
        h->base = af.base;
        h->line = site->line;
        h->site = site;
    }
    if (picks.len == 0) return;

    /* The guard is the loop condition at entry: when it is false the body never runs, so the check
     * must not trap. The limit is read into a temporary first, so it is evaluated once and the guard
     * and the last-value computation see the same number. */
    const char *limText = genExpr(g, trip.limitExpr);
    flushPrefix(g);
    const int vid = g->tmpSeq++;
    cgLine(g, "const int64_t __extc_rk%d_lim = (int64_t)(%s);", vid, limText);
    const char *opText = trip.ascending ? (trip.inclusive ? "<=" : "<")
                                        : (trip.inclusive ? ">=" : ">");
    cgLine(g, "if ((int64_t)(%s) %s __extc_rk%d_lim) {", var, opText, vid);
    g->indent++;
    for (size_t i = 0; i < picks.len; i++) {
        HoistedIdx *h = vecAt(&picks, i);
        bool seen = false;
        for (size_t k = 0; k < i && !seen; k++)
            if (strcmp(((HoistedIdx *)vecAt(&picks, k))->view, h->view) == 0) seen = true;
        if (!seen)
            cgLine(g, "if (!(%s).data) extc_trapMsg(\"%s\", %d, \"the view has no storage\");",
                   h->view, g->path, h->line);
    }
    const char *lastText;
    if (trip.ascending) {
        lastText = trip.inclusive ? arenaPrintf(g->arena, "(__extc_rk%d_lim)", vid)
                                  : arenaPrintf(g->arena, "(__extc_rk%d_lim - 1)", vid);
    } else {
        lastText = trip.inclusive ? arenaPrintf(g->arena, "(__extc_rk%d_lim)", vid)
                                  : arenaPrintf(g->arena, "(__extc_rk%d_lim + 1)", vid);
    }
    cgLine(g, "const int64_t __extc_rk%d_last = %s;", vid, lastText);
    for (size_t i = 0; i < picks.len; i++) {
        HoistedIdx *h = vecAt(&picks, i);
        bool seen = false;
        for (size_t k = 0; k < i && !seen; k++) {
            HoistedIdx *prev = vecAt(&picks, k);
            if (strcmp(prev->view, h->view) == 0 && strcmp(prev->coef, h->coef) == 0
                && strcmp(prev->base, h->base) == 0) seen = true;
        }
        if (seen) continue;
        cgLine(g, "extc_checkSpan((int64_t)(%s), (int64_t)(%s), (int64_t)(%s), "
                  "__extc_rk%d_last, (int64_t)(%s).len, \"%s\", %d);",
               h->coef, h->base, var, vid, h->view, g->path, h->line);
    }
    /* The body's accesses are covered by the entry check now: remember the sites so the subscript
     * itself goes out bare. The table is popped when the loop body is done (stWhile restores it to
     * the length it had on entry), so an inner loop does not inherit an outer loop's proof. */
    for (size_t i = 0; i < picks.len; i++)
        *(Expr **)vecPush(&g->hoistedIdx) = ((HoistedIdx *)vecAt(&picks, i))->site;
    g->indent--;
    cgLine(g, "}");
}
/** @brief Is this view-subscript site already covered by the entry check of some outer loop? */
static bool idxHoisted(CG *g, Expr *e) {
    if (!g || g->hoistedIdx.len == 0) return false;
    for (size_t i = 0; i < g->hoistedIdx.len; i++)
        if (*(Expr **)vecAt(&g->hoistedIdx, i) == e) return true;
    return false;
}


/**
 * @brief Emit `ST_WHILE`: an ordinary `while (...)` or a `while (1)` shape that takes a level of its
 *        own.
 *
 * Evaluating the condition can write temporaries into the statement prefix (the right operand of an
 * array `==`, a method receiver, or the subject of `??`). Flushing the prefix **before** the
 * `while (...)` would evaluate it once only, while the condition reads that temporary every round,
 * so `while a == mk()` would keep comparing the first value; when there is a prefix the condition is
 * therefore moved into the loop body, where the number of evaluations matches the source and the
 * body is unchanged. With no prefix (the vast majority) `while (cond) {` is kept.
 *
 * When the condition allocates space itself it takes a level of its own, released at the start of
 * every round; `g->blkLevel` is raised for the whole loop so that the condition and the body agree
 * with the level the checker assigned (`blkMaxLevel` counts one level more for this shape).
 *
 * A `for`'s step statement is recorded on the body block; while the step is still inside the body,
 * the loop gets a label id, `genBlockBody` emits the label and `ST_CONTINUE` jumps to it.
 *
 * @param g  The code generation state.
 * @param s  The `while` statement; its body must be a block.
 */
static void stWhile(CG *g, Stmt *s) {
const char *cnd = cgCond(g, genExpr(g, s->u.whiles.cond));
/* Generating the condition may have written temporaries to the statement prefix:
 * `eqOperand` materializes the right operand of an array `==` there, and a receiver or a
 * `??` subject can do the same. Flushing that prefix **in front of** `while (...)` runs it
 * once, while the condition reads the temporary on every round -- `while a == mk()` would
 * compare against the first call's value forever. When there is a prefix, put the condition
 * inside the loop instead: the same number of evaluations as the source, and the body is
 * untouched. No prefix (the overwhelmingly common case) keeps the plain `while (cond) {`
 * shape. */
const bool condTemps = g->prefix.len != 0;
/* A `for` loop records its step on the body block; give this loop a label id if that
 * step is still part of the body (the iterator retargeting clears it, see
 * `forRetargetToIterator`). `genBlockBody` emits the label, `ST_CONTINUE` jumps to it. */
Stmt *wbody = s->u.whiles.body;
int stepLabel = 0;
if (wbody && planForStep(wbody)) {
    for (size_t i = 0; i < wbody->u.block.stmts.len; i++)
        if (*(Stmt **)vecAt(&wbody->u.block.stmts, i) == planForStep(wbody)) { stepLabel = ++g->forStepSeq; break; }
}
/* A condition that **allocates** gets its own arena level, released at the top of every
 * round: the checker put its sites one scope deeper for exactly this. Without
 * it the condition's allocations lived until the enclosing block ended, so the loop grew
 * with the number of rounds. `g->blkLevel` is raised for the whole loop so the condition
 * and the body agree with what the checker assigned; the body block then sits one level
 * deeper than before, which is why `blkMaxLevel` counts an extra level for this shape. */
const bool ownLevel = planCondAllocs(s);
/* Hoist the view-subscript checks to loop entry. Only done in the shape where the condition and the
 * prefix are both "clean": the other path moves the condition into the body, where the check would
 * rerun every round and would also trap wrongly when the condition is false. */
const size_t hoistMark = g->hoistedIdx.len;
if (!condTemps && !ownLevel) loopHoistWhile(g, s);
if (condTemps || ownLevel) {
    cgLine(g, "while (1) {");
    g->indent++;
    if (ownLevel) g->blkLevel++;
    /* the condition's own level clears its arena every round; the reclamation region is left until
 * frame destruction (see `cgReleaseLevel`). */
    if (ownLevel) cgLine(g, "extc_arena_release(&__extc_a[%d]);", g->blkLevel);
    flushPrefix(g);               /* the temporaries, now once per round */
    cgLine(g, "if (!(%s)) break;", cnd);
} else {
    cgLine(g, "while (%s) {", cnd);
    g->indent++;
}
g->loopLevel[g->loopLen] = g->blkLevel + 1;   /* the body is the next level */
g->loopStep[g->loopLen] = stepLabel;
g->loopStepUsed[g->loopLen] = false;
/* The reference slots live when the loop is entered: slots with a subscript smaller than this cell
 * are the long-lived slots "live before the loop starts" (criterion 2 of `rcEmitStoreRelease`). The
 * loop body's block has not been entered yet, so the root table is exactly the slots live outside
 * the loop. */
g->loopRootBase[g->loopLen] = (int)g->rcRoots.len;
g->loopLen++;
*(size_t *)vecPush(&g->dropLoopBases) = g->dropBlocks.len;
genBlockBody(g, s->u.whiles.body);
g->dropLoopBases.len--;
g->hoistedIdx.len = hoistMark;   /* restore the outer loop's site table: this loop's ranges hold only inside this loop */
g->loopLen--;
if (ownLevel) g->blkLevel--;
g->indent--;
cgLine(g, "}");
return;
}

/**
 * @brief Emit `ST_MATCH`: the arms become an if/else chain, binding payloads first when needed.
 *
 * The matched expression is evaluated once (with a payload-carrying enum it lands in a temporary
 * first), because the arm bodies read `.u.<variant>` and a second evaluation would repeat side
 * effects. Inside a generic instance the record's type is `subst`ed to the instance type first, or
 * the arms would compare a template type against a constant that does not exist.
 *
 * An if/else chain is used rather than a `switch` on the variant constant: a `break`/`continue` in
 * an arm body belongs to the enclosing loop, and inside a `switch` it would only leave the switch.
 * The trailing `else` appears only when the last arm is the `_` fallback arm; otherwise the checker
 * has already guaranteed the match is exhaustive.
 *
 * @param g  The code generation state.
 * @param s  The `match` statement.
 */
static void stMatch(CG *g, Stmt *s) {
/* The scrutinee is evaluated exactly once, into a temporary when
 * the enum has a payload, because an arm reads `.u.<variant>` and
 * evaluating the expression a second time - as in
 * `match f() { ... }` - would be wrong. */
/* `subst` matters here for the same reason it does on the construction side
 * (`EX_ENUMVAL`): inside the body of a generic instance the scrutinee's
 * recorded type is the *template's* type, so `et->name` would be `option_V` and the
 * arm would compare against `option_V_none`, a constant that does not exist.
 * Substituting first gives the instance's name (`option_i64`), and the payload types
 * below are then already concrete. */
Type *et = ttBase(subst(g, s->u.match.scrutinee->type));
bool payload = et && et->kind == TY_ENUM && et->edef && enumHasPayload(et->edef);
/* A match on a constant unit variant (`match color.red`) compares the same
 * constant against itself in the arm that matches. The comparison is correct,
 * but tautological; emit `1` for that one arm so C compilers do not warn
 * about it (-Wtautological-compare) while the shape stays an if/else chain. */
Expr *scrut = s->u.match.scrutinee;
const char *scrutVar = (!payload && scrut->kind == EX_ENUMVAL &&
                        scrut->u.enumval.args.len == 0)
                           ? scrut->u.enumval.variant
                           : NULL;
const char *subj = genExpr(g, scrut);
flushPrefix(g);   /* a scrutinee that needed a temporary (a channel receive, say) put it in the
                     statement prefix: it has to be computed before the line that reads it */
if (payload || planNeedTemp(scrut)) {
    const char *tmp = arenaPrintf(g->arena, "__extc_m%d", g->tmpSeq++);
    cgLine(g, "%s %s = %s;", cType(g, et), tmp, subj);
    subj = tmp;
}

/* The arms become an if/else chain, deliberately not a `switch`
 * over the variant constants: a `break` or `continue` in an arm
 * body belongs to the enclosing loop, but inside a `switch` it
 * would only leave the switch, so a `while true` with a `break`
 * would never terminate.
 *
 * A final `else` appears only when the last arm is the `_` catch-all;
 * otherwise the checker guarantees that the match is exhaustive, and a
 * missing variant would not compile at all. */
flushPrefix(g);
for (size_t i = 0; i < s->u.match.arms.len; i++) {
    MatchArm *arm = *(MatchArm **)vecAt(&s->u.match.arms, i);
    if (arm->wildcard) {
        /* the `_` arm has no payload to bind: it is the trailing else of the if chain (when the first arm is
     * `_`, a block is emitted). */
        cgLine(g, "%s", i == 0 ? "{" : "} else {");
        g->indent++;
        genBlockBody(g, arm->body);
        g->indent--;
        continue;
    }
    if (scrutVar && strcmp(arm->variant, scrutVar) == 0) {
        cgLine(g, "%s (1) {", i == 0 ? "if" : "} else if");
    } else {
        cgLine(g, "%s (%s%s == %s_%s) {", i == 0 ? "if" : "} else if",
               subj, payload ? ".tag" : "", et ? et->name : "?", arm->variant);
    }
    g->indent++;
    /* Bind the payload: `circle(r) => ...` becomes
     * `double r = tmp.u.circle._0;`. */
    size_t firstBind = g->deadDefs.len;
    for (size_t k = 0; k < arm->binds.len; k++) {
        Variant *v = et && et->edef ? NULL : NULL;
        (void)v;
        Type *bt = NULL;
        if (et && et->edef) {
            for (size_t j = 0; j < et->edef->variants.len; j++) {
                Variant *vv = *(Variant **)vecAt(&et->edef->variants, j);
                if (strcmp(vv->name, arm->variant) != 0) continue;
                bt = *(Type **)vecAt(&vv->types, k);
                /* A generic enum instance substitutes its type
                 * arguments into the payload type, so `just(T)`
                 * with `T = slice<u8>` yields the instance type. */
                if (et->edef->typeParams.len > 0 &&
                    et->targs.len == et->edef->typeParams.len)
                    bt = ttSubstitute(g->tt, bt, &et->edef->typeParams, &et->targs);
                break;
            }
        }
        flushPrefix(g);              /* nothing pending may end up in the span */
        /* A payload binding is a C local **inside this arm**: its scope ends with the `if` block, and the
         * block-registered mechanism of the static root table cannot cover it. So when the bound type
         * contains a reference slot, this function is treated as having an incomplete root table and
         * emits no trigger at all (the safe direction). */
        if (g->rc.reclaim && bt && rcScanType(g, bt, 0) != RC_NO_REFS)
            g->rc.rootsUnreliable = true;
        size_t beforeBind = g->out->len;
        cgLine(g, "%s %s = %s.u.%s._%zu;", cType(g, bt), *(const char **)vecAt(&arm->binds, k),
               subj, arm->variant, k);
        /* A `_` in the payload list means "discard": the parser gives it a hidden `__extc_t<N>`
         * name so two discards in one arm do not collide. Nothing reads such a binding by
         * construction, and the generated unit is compiled with -Werror, so mark it read at the
         * declaration. The dead-binding pass removes the line only when it can place it in the
         * unit text; a discard binding taken out of a function that was itself assembled from a
         * scratch buffer cannot be located there, and this mark is what keeps that case clean. */
        const char *bn0 = *(const char **)vecAt(&arm->binds, k);
        if (bn0 && strncmp(bn0, "__extc_t", 8) == 0) cgLine(g, "(void)%s;", bn0);
        /* An arm that never reads its payload - `none => 0` written with a
         * binding it does not use, or an arm that only ignores the value it
         * matched - should not pay for the copy. The line is remembered, and
         * the arm body below says whether anything names it. */
        Buf bl;
        bufInit(&bl, g->arena);
        bufPutn(&bl, g->out->data + beforeBind, g->out->len - beforeBind);
        DeadDef *bd = arenaAllocZero(g->arena, sizeof *bd);
        bd->name = *(const char **)vecAt(&arm->binds, k);
        bd->text = bufCstr(&bl);
        bd->off  = beforeBind;
        bd->scoped = true;   /* counted in the arm body only */
        *(DeadDef **)vecPush(&g->deadDefs) = bd;
    }
    size_t bodyA = g->out->len;
    genBlockBody(g, arm->body);
    size_t bodyB = g->out->len;
    /* Only the bindings of *this* arm: a nested match's bindings already know their own
     * stage, and a larger scope here would count them as mentioned. */
    for (size_t k = firstBind; k < firstBind + arm->binds.len && k < g->deadDefs.len; k++) {
        DeadDef *bd = *(DeadDef **)vecAt(&g->deadDefs, k);
        bd->scopeA = bodyA;      /* what could read the binding: this arm body */
        bd->scopeB = bodyB;
    }
    g->indent--;
}
cgLine(g, "}");
return;
}

/**
 * @brief Emit a value-position `match`: a result temporary plus one branch per arm.
 *
 * C has no statement expression, so `let x = match e { a => 1, b => 2 }` cannot become a plain
 * expression. Instead the value is computed into a result temporary:
 *
 *     i64 __extc_mv0;
 *     color __extc_m0 = e;                  (`needed when the subject is not cheap to repeat`)
 *     if (__extc_m0 == color_a) {
 *         __extc_mv0 = 1;
 *     } else {
 *         __extc_mv0 = 2;
 *     }
 *
 * and the expression's C text is `__extc_mv0`. The statements are emitted where the expression
 * was generated, which is before the enclosing statement: the callers (`stVar`, `ST_ASSIGN`,
 * `ST_RETURN`) all take the value's text first and emit their own line after. The shape is what a
 * person writes by hand, and gcc folds it back into a conditional.
 *
 * The last arm is always emitted as the trailing `else`: the checker has guaranteed the match is
 * exhaustive, so its guard would be the negation of the guards above. That also spares the
 * compiler a `-Wmaybe-uninitialized` guess about the result temporary.
 *
 * @param g  The code generation state.
 * @param e  The `EX_MATCH` node.
 * @return   The C name of the result temporary.
 */
static const char *genMatchExpr(CG *g, Expr *e) {
    Type *et = ttBase(subst(g, e->u.match_.scrutinee->type));
    Type *rt = subst(g, e->type);
    bool payload = et && et->kind == TY_ENUM && et->edef && enumHasPayload(et->edef);
    Expr *scrut = e->u.match_.scrutinee;
    /* Same tautology rule as `stMatch`: a match on a constant unit variant compares the constant
     * against itself, so emit `(1)` for that arm instead of a comparison C compilers warn about. */
    const char *scrutVar = (!payload && scrut->kind == EX_ENUMVAL &&
                            scrut->u.enumval.args.len == 0)
                               ? scrut->u.enumval.variant
                               : NULL;
    const char *res = arenaPrintf(g->arena, "__extc_mv%d", g->tmpSeq++);
    flushPrefix(g);
    cgLine(g, "%s %s;", cType(g, rt), res);

    const char *subj = genExpr(g, scrut);
    if (payload || planNeedTemp(e)) {
        /* The subject is read once per arm (a payload binding reads `.u.<variant>`), and a
         * non-pure subject must not run twice: land it in a temporary. */
        const char *tmp = arenaPrintf(g->arena, "__extc_m%d", g->tmpSeq++);
        flushPrefix(g);
        cgLine(g, "%s %s = %s;", cType(g, et), tmp, subj);
        subj = tmp;
    }

    size_t n = e->u.match_.arms.len;
    for (size_t i = 0; i < n; i++) {
        MatchArm *arm = *(MatchArm **)vecAt(&e->u.match_.arms, i);
        bool last = (i + 1 == n);
        flushPrefix(g);
        if (arm->wildcard || last) {
            cgLine(g, "%s", i == 0 ? "{" : "} else {");
        } else if (scrutVar && strcmp(arm->variant, scrutVar) == 0) {
            cgLine(g, "%s (1) {", i == 0 ? "if" : "} else if");
        } else {
            cgLine(g, "%s (%s%s == %s_%s) {", i == 0 ? "if" : "} else if",
                   subj, payload ? ".tag" : "", et ? et->name : "?", arm->variant);
        }
        g->indent++;
        /* Bind the payload exactly as a statement `match` does: a C local inside this branch. */
        size_t firstBind = g->deadDefs.len;
        for (size_t k = 0; k < arm->binds.len; k++) {
            Type *bt = NULL;
            if (et && et->edef) {
                for (size_t j = 0; j < et->edef->variants.len; j++) {
                    Variant *vv = *(Variant **)vecAt(&et->edef->variants, j);
                    if (strcmp(vv->name, arm->variant) != 0) continue;
                    bt = *(Type **)vecAt(&vv->types, k);
                    if (et->edef->typeParams.len > 0 &&
                        et->targs.len == et->edef->typeParams.len)
                        bt = ttSubstitute(g->tt, bt, &et->edef->typeParams, &et->targs);
                    break;
                }
            }
            flushPrefix(g);
            if (g->rc.reclaim && bt && rcScanType(g, bt, 0) != RC_NO_REFS)
                g->rc.rootsUnreliable = true;
            size_t beforeBind = g->out->len;
            cgLine(g, "%s %s = %s.u.%s._%zu;", cType(g, bt), *(const char **)vecAt(&arm->binds, k),
                   subj, arm->variant, k);
            const char *bn0 = *(const char **)vecAt(&arm->binds, k);
            if (bn0 && strncmp(bn0, "__extc_t", 8) == 0) cgLine(g, "(void)%s;", bn0);
            Buf bl;
            bufInit(&bl, g->arena);
            bufPutn(&bl, g->out->data + beforeBind, g->out->len - beforeBind);
            DeadDef *bd = arenaAllocZero(g->arena, sizeof *bd);
            bd->name = *(const char **)vecAt(&arm->binds, k);
            bd->text = bufCstr(&bl);
            bd->off  = beforeBind;
            bd->scoped = true;
            *(DeadDef **)vecPush(&g->deadDefs) = bd;
        }
        size_t bodyA = g->out->len;
        Expr *av = matchArmValue(arm);
        const char *val = (av && planArgClone(av)) ? cloneValueText(g, rt, av)
                                                   : genTopExpr(g, av);
        flushPrefix(g);
        cgLine(g, "%s = %s;", res, val);
        size_t bodyB = g->out->len;
        for (size_t k = firstBind; k < firstBind + arm->binds.len && k < g->deadDefs.len; k++) {
            DeadDef *bd = *(DeadDef **)vecAt(&g->deadDefs, k);
            bd->scopeA = bodyA;
            bd->scopeB = bodyB;
        }
        g->indent--;
    }
    cgLine(g, "}");
    return res;
}

/**
 * @brief Is this assignment target the C slot of a **parameter** of the function being emitted?
 *
 * The reference-slot store path asks this before it decrements an old value (BUG-A / shape G12).
 * A parameter slot is registered in the root table at function entry
 * (`rcRootDeclImpl(..., isParam = true)`) but is never `initRef`'d, so the value it holds carries
 * **no holder count of its own**. The ordinary store's `-1` on the old value would then free an
 * object the caller still aliases -- `fn clobber(p: mut ref node) { p = new node }` followed by a
 * write through the caller's old alias lands in the reused slot (uaf_param_overwrite).
 *
 * Matching the generated C name is exact: the checker mangles a local that shadows a parameter
 * (`a` becomes `a__2`), so a target whose C name equals a parameter's C name can only be that
 * parameter. Coroutine frames are not parameters: their fields live in the frame struct and their
 * C spelling (`f->x`) cannot equal the bare parameter name.
 *
 * @param g  The generator (supplies `curFunc`).
 * @param t  The assignment target expression.
 * @return   True when `t` names a parameter slot of the current function.
 */
static bool cgTargetIsParamSlot(CG *g, Expr *t) {
    if (!g || !t || t->kind != EX_IDENT || !g->curFunc) return false;
    const char *nm = planCName(t);
    if (!nm) nm = t->u.ident.name;
    if (!nm) return false;
    const FuncDef *f = g->curFunc;
    for (size_t i = 0; i < f->params.len; i++) {
        const Param *p = *(Param **)vecAt((Vec *)&f->params, i);
        const char *pn = (p && p->cname) ? p->cname : (p ? p->name : NULL);
        if (pn && strcmp(pn, nm) == 0) return true;
    }
    return false;
}

/** @brief State of one "does this expression read that binding" walk. */
typedef struct { const char *name; bool found; } MentionScan;

/**
 * @brief The child callback of `mentionWalk`, forward-declared ahead of its first use.
 *
 * @param ctx  The `MentionScan *` the walk is running for.
 * @param e    The child expression being visited.
 * @return     `false` when this child holds the name, which stops the whole walk.
 */
static bool mentionChild(void *ctx, Expr *e);

/**
 * @brief One step of the "does this expression read that binding" walk.
 *
 * A `@drop` value that is overwritten may have its right side read the very place being
 * overwritten (`s = s.concat(t)`, `p = f(ref p)`): finding that read is what decides whether the
 * old value can be handed back before the right side runs. Returning false stops the walk at the
 * first hit, the convention `astWalkExprChildren` uses for every early exit.
 *
 * @param ms  The scan: the name looked for and whether it was found.
 * @param e   The expression to inspect, or NULL.
 * @return    `true` to keep walking; `false` once the name has been found.
 */
static bool mentionWalk(MentionScan *ms, Expr *e) {
    if (!e) return true;
    if (e->kind == EX_IDENT) {
        if (e->u.ident.name && strcmp(e->u.ident.name, ms->name) == 0) {
            ms->found = true;
            return false;
        }
        return true;
    }
    const AstVisit v = { mentionChild, NULL, ms };
    return astWalkExprChildren(e, &v);
}

/**
 * @brief The child callback of `mentionWalk`; see that function for the question it answers.
 *
 * @param ctx  The `MentionScan *` the walk is running for.
 * @param e    The child expression being visited.
 * @return     `false` when this child holds the name, which stops the whole walk.
 */
static bool mentionChild(void *ctx, Expr *e) {
    return mentionWalk((MentionScan *)ctx, e);
}

/**
 * @brief Does `e` read a binding by this source name anywhere in it?
 *
 * Used by the assignment path: overwriting a binding hands the old value back with its `@drop`
 * hook, but the right side may read the very place that is being overwritten (`s = s.concat(t)`,
 * `p = f(ref p)`). In that case the old value is handed back only after the right side has been
 * evaluated and materialised, so the hook cannot free storage the expression still reads.
 *
 * The walk goes through `astWalkExprChildren`, the one place that lists an expression's children,
 * rather than a private `switch`: a kind added later is then followed here automatically instead
 * of being silently skipped.
 *
 * @param e     The expression to scan, or NULL.
 * @param name  The source name of the binding being overwritten.
 * @return      True when a read of that binding may appear inside `e`.
 */
static bool exprMentionsName(const Expr *e, const char *name) {
    if (!e || !name) return false;
    MentionScan ms = { name, false };
    mentionWalk(&ms, (Expr *)e);
    return ms.found;
}
/**
 * @brief Emit the statement itself; this is the real dispatch table, while prefix bookkeeping lives
 *        in `genStmt`.
 *
 * `ST_VAR`, `ST_WHILE` and `ST_MATCH` are emitted by `stVar`, `stWhile` and `stMatch` respectively,
 * which is what makes this table read like a table.
 *
 * @param g  The code generation state.
 * @param s  The statement to emit.
 */
static void genStmtInner(CG *g, Stmt *s) {
    switch (s->kind) {
        case ST_TRAP: {
            /* `trap(msg)`: **the same exit** -- the traps the compiler inserts itself go through it too.
             * `extc_trapMsg` prints `file:line: trap: message` to stderr and then calls `extc_die(1)`
             * (the dying hooks still run => buffered output is not lost). So "the program is broken"
             * has exactly one spelling in this language, whether the compiler says it or the author
             * does. */
            Expr *m = s->u.trap_.explanation;
            /* Nothing from `rt`/`rtPrint` here: `extc_trapMsg` and `extc_die` are primitives of
             * the runtime block, and `trap` prints no structured payload. */
            if (m->kind == EX_STR) {
                /* literal: take the short path, with the message as an **argument** rather than a format string
     * (so a `%` in a user's message is safe) */
                cgLine(g, "extc_trapMsg(\"%s\", %d, \"%s\");", g->path, s->line, m->u.str.text);
                return;
            }
            Type *mt = m->type;
            if (mt && mt->kind == TY_REF) {
                cgLine(g, "extc_trapMsg(\"%s\", %d, (const char *)(%s));",
                       g->path, s->line, genExpr(g, m));
                return;
            }
            /* run-time slice: evaluate once (it may have side effects), then print a slice as long as its
     * length */
            const char *t = arenaPrintf(g->arena, "__extc_trap%d", g->tmpSeq++);
            cgLine(g, "%s %s = %s;", cType(g, mt), t, genExpr(g, m));
            cgLine(g, "fprintf(stderr, \"%%s:%%d: trap: %%.*s\\n\", \"%s\", %d,"
                      " (int)(%s).len, (const char *)(%s).data);",
                   g->path, s->line, t, t);
            cgLine(g, "extc_die(1);");
            return;
        }
        case ST_DROP: {
            /* `drop x`: run the hook **here**, and remember the name so the block tail does not run it
             * a second time. The checker has already rejected a second drop and any later use. */
            Expr *target = s->u.drop_.target;
            const char *nm = planCName(target);
            if (!nm && target->kind == EX_IDENT) nm = target->u.ident.name;
            if (nm && target->type) genDropValue(g, dropValueRef(g, nm), target->type, 0);
            if (nm) {
                *(const char **)vecPush(&g->dropExplicit) = nm;
                if (target->kind == EX_IDENT)
                    *(const char **)vecPush(&g->dropExplicit) = target->u.ident.name;
            }
            return;
        }
        case ST_NURSERY: {
            /* `nursery { ... }`: a block that cannot end while a task it started is unfinished.
             * Every `spawn` inside it appended its handle to the record, and closing the record
             * joins whatever is still running -- in spawn order, which is also the order their
             * traps are reported in. The tasks' arenas merge into this frame's home arena, so a
             * value a task allocated lives exactly as long as the caller's frame. */
            Stmt *body = s->u.nursery_.body;
            EXTC_DBG_ASSERT(body != NULL && body->kind == ST_BLOCK);
            if (!body || body->kind != ST_BLOCK) {
                ctxError(g->ctx, s->line, 1, NULL, "nursery block: no body");
                return;
            }
            const char *nv = arenaPrintf(g->arena, "__extc_nur%d", g->nurserySeq++);
            const char *savedNur = g->nurseryVar;
            g->needThreads = true;
            if (!g->sawThrRuntime) {
                ctxError(g->ctx, s->line, 1, NULL,
                         "nursery: the thread runtime module was not loaded; this is an extc bug,"
                         " please report");
                return;
            }
            cgLine(g, "{");
            g->indent++;
            cgLine(g, "ExtcNursery %s;", nv);
            cgLine(g, "extc_nursery_open(&%s);", nv);
            g->nurseryVar = nv;
            genBlockBody(g, body);
            g->nurseryVar = savedNur;
            flushPrefix(g);
            cgLine(g, "extc_nursery_close(&%s, %s);", nv, homeArg(g, ARENA_HOME));
            g->indent--;
            cgLine(g, "}");
            return;
        }
        case ST_DOMAIN: {
            /* `d.run { ... }`: the block ends by **running its tasks to completion** -- that is what
             * makes the block structured (nothing it started is still unfinished when it exits).
             * The domain itself is not freed here: the caller owns it (`single()` handed it over) and
             * may run another block on it; its lifetime is its own step. */
            Expr *recv = (s->u.domain_.callee && s->u.domain_.callee->kind == EX_FIELD)
                             ? s->u.domain_.callee->u.field.obj : NULL;
            if (!recv) {
                ctxError(g->ctx, s->line, 1, NULL, "domain block: no receiver to drive");
                return;
            }
            /* The block's own statements come **first**: they are what registers the tasks
             * (`ext f(x)` => `extc_dom_add`) and what the caller's locals hold. Only then does the
             * domain drive them to completion -- "the block cannot end while a task it started is
             * still unfinished" is exactly this order, and it is also why the drive call belongs
             * **inside** the block: each `ext` declares its frame as a local of this block
             * (`EX_EXT`), so running after the closing brace would hand the domain pointers to
             * stack slots that are already out of scope. */
            Stmt *body = s->u.domain_.body;
            /* The surface syntax is always a braced block (`d.run { ... }`), and the checker keeps
             * that shape, so `body` is a block here. */
            EXTC_DBG_ASSERT(body != NULL && body->kind == ST_BLOCK);
            if (body && body->kind == ST_BLOCK) {
                cgLine(g, "{");
                g->indent++;
                /* The `ext f(x)` frames of this block registered their task ids with the
                 * collector. The registration must stay until the drive call returns, but the
                 * block's release text is emitted with the body (genBlockBody) *before*
                 * `extc_dom_run`: `domBodyLevel` tells that release to defer the pop, which is
                 * emitted at the lines right after the drive. */
                int bodyLevel = g->blkLevel + 1;
                int savedDomBody = g->domBodyLevel;
                g->domBodyLevel = bodyLevel;
                genBlockBody(g, body);
                g->domBodyLevel = savedDomBody;
                const char *dv = genExpr(g, recv);
                g->needDomain = true;
                flushPrefix(g);
                cgLine(g, "extc_dom_run(%s);", dv);
                cgTaskRootPopAt(g, bodyLevel, false, true);
                g->indent--;
                cgLine(g, "}");
                return;
            }
            genStmt(g, body);
            const char *dv = genExpr(g, recv);
            g->needDomain = true;
            flushPrefix(g);
            cgLine(g, "extc_dom_run(%s);", dv);
            return;
        }
        case ST_VAR: stVar(g, s); noteOwnedCoro(g, s); return;

        case ST_ASSIGN:
            /* An assignment whose value is a `?` reads the payload; the failure
             * path has already returned by then. */
            if (s->u.assign.value && s->u.assign.value->kind == EX_TRY) {
                TryInfo ti = genTryHead(g, s->u.assign.value);
                g->inAssignTarget = true;
                const char *at = genExpr(g, s->u.assign.target);
                g->inAssignTarget = false;
                flushPrefix(g);
                cgLine(g, "%s = %s;", at, tryPayloadPath(g, &ti));
                return;
            }
            /* Overwriting a binding that owns its state runs its `@drop` hook first: the old value
             * is going away, and this is the last moment it can hand that state back. Skipped for
             * `a = a`, where dropping first would release the very storage being read. */
            /* The old value of an overwritten binding is handed back with its `@drop` hook, but
             * not before the right side has been read: `s = s.concat(t)` reads the very place being
             * overwritten, so the hook has to run **after** the value exists (see below). These three
             * flags carry that decision across the value evaluation. */
            bool dropOld = false;
            bool oldReadByValue = false;
            const char *dropCName = NULL;
            Type *dropType = NULL;
            if (s->u.assign.target && s->u.assign.target->kind == EX_IDENT) {
                struct { bool same; } guard = { false };
                if (s->u.assign.value && s->u.assign.value->kind == EX_IDENT)
                    guard.same = strcmp(s->u.assign.value->u.ident.name,
                                        s->u.assign.target->u.ident.name) == 0;
                const char *hn = planCName(s->u.assign.target);
                const char *src0 = s->u.assign.target->u.ident.name;
                /* A place that an explicit `drop` already emptied holds nothing to hand back, and the
                 * assignment makes it a live place again -- so the name leaves the "already dropped"
                 * list here. */
                bool wasDropped = false;
                if (src0) {
                    size_t keep = g->dropExplicit.len;
                    for (size_t k = 0; k < g->dropExplicit.len; k++) {
                        const char *n = *(const char **)vecAt(&g->dropExplicit, k);
                        if (n && strcmp(n, src0) == 0) { wasDropped = true; continue; }
                        *(const char **)vecAt(&g->dropExplicit, keep++) = n;
                    }
                    g->dropExplicit.len = keep;
                }
                if (!guard.same && !wasDropped && hn &&
                    typeNeedsDrop(g, s->u.assign.target->type, 0)) {
                    dropOld = true;
                    dropCName = hn;
                    dropType = s->u.assign.target->type;
                    oldReadByValue = exprMentionsName(s->u.assign.value, src0);
                    if (!oldReadByValue)
                        genDropValue(g, dropValueRef(g, hn), s->u.assign.target->type, 0);
                }
            }
            g->inAssignTarget = true;
            const char *tgt = genExpr(g, s->u.assign.target);
            g->inAssignTarget = false;
            /* Storing into a **view element** whose element type owns storage: the slot may hold a
             * live element, and the store overwrites its bytes without running any hook, so the old
             * element is handed back first -- the same rule as overwriting a binding above, at a
             * place that is an index instead of a name. The address is taken once so an index
             * expression with a side effect is still evaluated once. Slots at and beyond the
             * container's length are zero (the container zeroes what `pop`/`clear`/`shrink`
             * take out of it), and a hook is a no-op on a zero value, so writing the next element
             * of a growing buffer releases nothing. A value that is **moved** in gives its
             * ownership up here, so its own block exit must not run the hook again. */
            if (!s->u.assign.op && s->u.assign.target &&
                s->u.assign.target->kind == EX_INDEX && s->u.assign.target->type &&
                typeNeedsDrop(g, s->u.assign.target->type, 0)) {
                g->pfMode = 1;
                pfLine(g, "{ __typeof__(%s) *__extc_ov = &(%s);", tgt, tgt);
                genDropValue(g, "(*__extc_ov)", s->u.assign.target->type, 0);
                pfLine(g, "}");
                g->pfMode = 0;
                const char *mn = plainIdentCName(g, s->u.assign.value);
                if (mn && !planArgClone(s->u.assign.value)) noteMoved(g, mn);
            }
            /* A `@value` target stores an **independent** value: the right side is cloned when it is a
             * place, exactly the way a by-value argument is (the checker marks the site with
             * `planArgClone`, the same bit the argument path uses -- one semantic, one bit). A
             * temporary is a move and is stored as it is. */
            const char *cl = (planArgClone(s->u.assign.value) && s->u.assign.target)
                             ? cloneValueText(g, s->u.assign.target->type, s->u.assign.value) : NULL;
            const char *val = cl ? cl : genTopExpr(g, s->u.assign.value);
            /* The right side reads the binding being overwritten, so the old value is handed back
             * only now, after the new value exists -- and it is materialised first, because the hook
             * may release the storage that the freshly computed value still points into. The
             * temporary is a plain C variable: no hook runs on it, and the store below gives its
             * ownership to the target, so nothing is released twice. */
            if (dropOld && oldReadByValue) {
                const char *tmp = arenaPrintf(g->arena, "__extc_ov%d", g->tmpSeq++);
                flushPrefix(g);
                cgLine(g, "__typeof__(%s) %s = %s;", dropCName, tmp, val);
                genDropValue(g, dropValueRef(g, dropCName), dropType, 0);
                val = tmp;
            }
            /* Assigning a reference slot has **overwrite** semantics (the slot already holds an old value), so
             * it goes through storeRef: decrement the old value, increment the new one. A data field
             * (`p.val = x`) is not a reference type => not a word is emitted.
             *
             * A cross-region edge (`a->f = v` where `a` and `v` are not in the same region) **must be
             * registered**: the target region's sweep seeds from roots plus registration bits, and a
             * heap-to-heap cross-region in-edge has nowhere else to come from. Clearing the
             * registration bit is the source side's job (`rscnt` counting plus withdrawal when the
             * source object or source region dies), so it is **not sticky** -- setting without
             * clearing would make the object created each round of a loop a seed forever (memory
             * grows linearly with the round count).
             *
             * The third argument is "the object holding this slot": `a->f` passes `a`, `*p` passes
             * `p`, and a local or global slot passes nothing (those are roots covered by the trigger
             * point's root table). The object expression must be a **pure place**, or it is evaluated
             * twice at the same spot (`f()->f = v` would call `f()` twice). */
            const bool refStore = g->rc.reclaim && !s->u.assign.op
                                  && cgIsRefType(g, s->u.assign.target->type);
            /* A **whole-value** store (a struct or fixed-size array copied by value): the target slot is not a
             * reference type itself, but its payload can hold reference leaves
             * (`s.w = wrap { n: keeper }`). Such an assignment cannot take the bare C whole-block copy
             * -- that writes the slot without `inc` and without cross-region registration (the same
             * class of "the slot was written but not accounted", reached through another mechanism).
             * The three states match a reference slot: enumerable => one
             * `storeRefOwned`/`storeRefSlot` per leaf; not enumerable (enum payloads, a generic
             * argument carrying a reference) => the conservative per-word path (increment only, plus
             * registration or dropping out of sweeping). */
            Type *rawTT = s->u.assign.target ? s->u.assign.target->type : NULL;
            const RcScan valScan = (g->rc.reclaim && !s->u.assign.op && !refStore && rawTT)
                                       ? rcScanType(g, rawTT, 0) : RC_NO_REFS;
            const bool valueStore = valScan != RC_NO_REFS;
            const char *owner = "0";
            bool hostUnknown = false;
            bool hostProven = false;   /* the host is an object the **region was traced to** (not a local or static slot) */
            Expr *hostBase = NULL;     /* the host object expression: the store point uses it to decide "the region can be given
     * statically" */
            if ((refStore || valueStore) && s->u.assign.target) {
                Expr *t = s->u.assign.target;
                /* The three outcomes for the host (see `cgSlotHost`): a pure place base => register the
                 * cross-region edge; statically declared storage => the root table covers it; not
                 * traceable => the conservative path. In `c.a = v` (`c` is a struct **value**) the slot
                 * belongs to a local or the arena, not to a slot of this run time; if the container of
                 * `a[i]` is an inline array (`w.arr[i]`) the host is `w`, while in a view it cannot be
                 * traced. */
                Expr *base = NULL;
                RcHost h = cgSlotHost(g, t, &base);
                hostBase = base;
                if (h == RC_HOST_OBJ && base && cgPurePlace(g, base)) {
                    owner = genExpr(g, base);
                    hostProven = true;
                } else if (h != RC_HOST_LOCAL) {
                    hostUnknown = true;
                }
            }
            flushPrefix(g);
            /* `x += y` is emitted as `x += y`: C evaluates the target **once**, which is
             * exactly the meaning the statement has, and it is what a reader expects to
             * find. A user-defined operator is a method, so that one case becomes the plain
             * assignment of its call - the checker has already required a target with no
             * call in it, because the call names the target a second time. */
            if (s->u.assign.op) {
                if (planCompoundCall(s) && s->u.assign.opExpr)
                    cgLine(g, "%s;", genBin(g, s->u.assign.opExpr));
                else if (s->u.assign.opExpr && planCallee(s->u.assign.opExpr))
                    cgLine(g, "%s = %s;", tgt, genBin(g, s->u.assign.opExpr));
                else
                    cgLine(g, "%s %s %s;", tgt, s->u.assign.op, val);
                return;
            }
            if (refStore) {
                dbgRcSite(g, g->blkLevel, 0);
                if (hostUnknown) {
                    /* The host expression cannot be proved (`(*id(s)).kids[0] = v`, a write to a view element): this
                     * slot must still be a seed, but the static root table does not hold it and the source
                     * side has nothing to withdraw either. The **slot address** itself usually still
                     * carries the answer -- a slot falling inside an rc slot tells which slab (hence
                     * which region) holds it, so the accounting proceeds as if the host were known
                     * (cross-region registration and old-value withdrawal both happen). Only when the
                     * slot is not in an rc slab either (view data, C or pool buffers) does the
                     * conservative direction apply: mark **the region the target lives in** as not
                     * swept, and from then on the region is reclaimed only by the count reaching
                     * zero. */
                    cgLine(g, "extc_rc_storeRefSlot((void **)&(%s), (void *)(%s));", tgt, val);
                    return;
                }
                /* BUG-A (G12): a **parameter slot** overwritten in the counting tier. The slot is
                 * a root at function entry (`rcRootDeclImpl(..., isParam = true)`), so it was never
                 * `initRef`'d -- the old value has no holder count of its own, and the ordinary
                 * store's `-1` on the old value would free an object the caller still aliases.
                 * Take the insert-only direction instead: `initRef` writes the slot and increments
                 * the **new** value, while the old value keeps its count. At worst one reference is
                 * reclaimed later (the conservative side of soundness); doing nothing would free
                 * early. That leak is bounded per *forced event tier* run only: one reference per
                 * overwritten parameter slot (~20 B/iteration in the G12 loop shape), while
                 * the default sweep tiers (TIER 2/3) reclaim the dead object by sweeping, so memory
                 * stays bounded there. The only unbounded shape is a forced event-tier run that
                 * overwrites a parameter slot with a fresh escaping object; the default tiers are bounded.
                 * The no-count tier does not take this path: there the ordinary store is
                 * `storeRefLocal` (a plain write, no `-1`), so the shape is already safe and its
                 * output must stay byte-identical. */
                if (!g->rc.noCount && cgTargetIsParamSlot(g, s->u.assign.target)) {
                    cgLine(g, "extc_rc_initRef((void **)&(%s), (void *)(%s));", tgt, val);
                    return;
                }
                const char *hreg = rcFreshHostRegion(g, hostBase);
                if (hreg) {
                    /* The host is a **fresh local of this frame** (its arena level is known while this line is
                     * generated). Check whether the value is the same: if so both are in one region =>
                     * this edge cannot be cross-region => registration, the region comparison and both
                     * `ownSlab` lookups can all be skipped (`EXTC_RC_DBG_LEVEL=1` prints the decision).
                     *
                     * Only done in the no-count tier: with counting on, `storeRefOwnedReg` still needs
                     * those two lookups for the holder count. A wrong decision means "missed
                     * registration => dangling"; the guardrail is the cross-region registration count in
                     * the shape ratchet (`gate-reclaim-switch`'s cross-region shape turns red the moment
                     * a registration is missed). */
                    int hlvl = 0, vlvl = -2;          /* -2 = the value is not a fresh local */
                    if (hostBase && hostBase->kind == EX_IDENT) {
                        const char *hn = planCName(hostBase) ? planCName(hostBase)
                                                             : hostBase->u.ident.name;
                        for (int i = 0; i < g->rcFreshN; i++)
                            if (hn && strcmp(g->rcFreshName[i], hn) == 0) hlvl = g->rcFreshLvl[i];
                    }
                    Expr *ve = s->u.assign.value;
                    if (ve && ve->kind == EX_IDENT) {
                        const char *vn = planCName(ve) ? planCName(ve) : ve->u.ident.name;
                        for (int i = 0; i < g->rcFreshN; i++)
                            if (vn && strcmp(g->rcFreshName[i], vn) == 0) vlvl = g->rcFreshLvl[i];
                    }
                    if (getenv("EXTC_RC_DBG_LEVEL")) {
                        int plvl = planArenaLevel(ve);
                        fprintf(stderr, "[rclevel] host=%s hlvl=%d planLvl=%d eqPlan=%d freshLvl=%d eqFresh=%d\n",
                                hreg, hlvl, plvl, hlvl == plvl, vlvl, vlvl == hlvl);
                    }
                    if (g->rc.noCount && vlvl != -2 && vlvl == hlvl)
                        cgLine(g, "extc_rc_storeRefSameRegion((void **)&(%s), (void *)(%s));", tgt, val);
                    else
                        cgLine(g, "extc_rc_storeRefOwnedReg((void **)&(%s), (void *)(%s), %s);",
                               tgt, val, hreg);
                    return;
                }
                /* Overwriting a reference slot of this frame (`hostBase == NULL`: the slot of a local or
                 * parameter, not the field of a heap object): whether it is worth a point-fix release is
                 * left to the four criteria of `rcEmitStoreRelease`; if none applies, the usual path is
                 * taken. */
                if (hostBase == NULL && s->u.assign.target &&
                    s->u.assign.target->kind == EX_IDENT) {
                    const char *atn = planCName(s->u.assign.target)
                                          ? planCName(s->u.assign.target)
                                          : s->u.assign.target->u.ident.name;
                    if (rcEmitStoreRelease(g, tgt, atn, val, s->u.assign.value)) return;
                }
                /* A local or parameter slot (`hostBase == NULL` => `owner` is `"0"`): in the no-count tier the
                 * gated block of `storeRefOwned` does nothing for `so == 0` => emit the write-only entry
                 * point. Placed after `rcEmitStoreRelease`: the point-fix release path goes first,
                 * semantics unchanged. */
                if (g->rcLocalStore && g->rc.noCount && hostBase == NULL) {
                    cgLine(g, "extc_rc_storeRefLocal((void **)&(%s), (void *)(%s));", tgt, val);
                    return;
                }
                cgLine(g, "extc_rc_storeRefOwned((void **)&(%s), (void *)(%s), (void *)(%s));",
                       tgt, val, owner);
                return;
            }
            if (valueStore) {
                Type *tt = subst(g, rawTT);
                const char *ct = cType(g, tt);
                const int id = g->tmpSeq++;
                const char *dv = arenaPrintf(g->arena, "__extc_svd%d", id);
                const char *sv = arenaPrintf(g->arena, "__extc_svv%d", id);
                if (valScan == RC_CONSERVATIVE) {
                    /* The leaves cannot be enumerated: copy the whole block first (semantics), then count each word
                     * that is a live slot once, and register it on the target region or make that region
                     * drop out of sweeping (see `extc_rc_storeStructCons`). Only a host whose region was
                     * **proved** goes through registration; the local or static slot tier has no source
                     * to withdraw from, and a local of a conservative type cannot even be enumerated by
                     * the root table => take the conservative side (the target region drops out of
                     * sweeping). */
                    cgLine(g, "{ %s *%s = &(%s); %s %s = %s; *%s = %s;"
                              " extc_rc_storeStructCons((void *)%s, sizeof *%s, (void *)(%s), %d); }",
                           ct, dv, tgt, ct, sv, val, dv, sv, dv, dv, owner, hostProven ? 1 : 0);
                    return;
                }
                /* Enumerable: evaluate the target and the value once each (`genExpr` runs only once even with side
                 * effects), then apply the overwrite semantics of a reference slot leaf by leaf, and
                 * finally copy the whole block to fill in the non-reference fields. */
                cgLine(g, "{ %s *%s = &(%s); %s %s = %s;", ct, dv, tgt, ct, sv, val);
                cgValueRefStore(g, tt, arenaPrintf(g->arena, "(*%s)", dv), sv,
                                false, owner, hostUnknown);
                cgLine(g, "*%s = %s; }", dv, sv);
                return;
            }
            cgLine(g, "%s = %s;", tgt, asF32(g, s->u.assign.target ? s->u.assign.target->type : NULL,
                                              s->u.assign.value, val));
            return;

        case ST_IF: {
            const char *cnd = cgCond(g, genExpr(g, s->u.ifs.cond));
            flushPrefix(g);
            cgLine(g, "if (%s) {", cnd);
            g->indent++;
            genBlockBody(g, s->u.ifs.thenBody);
            g->indent--;
            if (!s->u.ifs.elseBody) {
                cgLine(g, "}");
                return;
            }
            cgLine(g, "} else {");
            g->indent++;
            if (s->u.ifs.elseBody->kind == ST_BLOCK) genBlockBody(g, s->u.ifs.elseBody);
            else                                     genStmt(g, s->u.ifs.elseBody);
            g->indent--;
            cgLine(g, "}");
            return;
        }

        case ST_WHILE: stWhile(g, s); return;

        case ST_YIELD: {
            /* `yield e`: store the return slot and the pc, then return. The `case` label right after
             * the `return` is where a resume jumps back in -- a label inside whatever block the
             * `yield` sits in, which is legal C11 (the shape is Duff's device). */
            const int k = ++g->coroYieldSeq;
            const char *v = s->u.yield_.value ? genExpr(g, s->u.yield_.value) : "0";
            flushPrefix(g);
            cgLine(g, "%s->ret = %s;", g->coroFrame, v);
            cgLine(g, "%s->pc = %d;", g->coroFrame, k);
            cgLine(g, "return true;");
            cgLine(g, "case %d: ;", k);
            if (s->u.yield_.bindCName)      /* `var x = yield e`: the resume's value lands here */
                cgLine(g, "%s->%s = %s->in;", g->coroFrame, s->u.yield_.bindCName, g->coroFrame);
            return;
        }
        case ST_RETURN: {
            /* Every return goes through the shared epilogue: only
             * `__extc_ret_v = ...; goto __extc_ret;` is emitted here, and the
             * release sequence appears once, at the end of the function. */
            if (!s->u.ret.value) {
                if (g->coroFunc) {
                    /* Finishing early: a pc no `case` matches, so the next resume falls through to
                     * the end of the step and reports "done". */
                    flushPrefix(g);
                    cgCoroArenaDestroy(g);      /* finished here: give the frame arenas back */
                    cgLine(g, "%s->pc = -1;", g->coroFrame);
                    cgLine(g, "return false;");
                    return;
                }
                cgReturn(g, NULL);           /* shared epilogue */
                return;
            }
            if (s->u.ret.value->kind == EX_TRY) {
                /* `return e?`: on success the payload is wrapped in the
                 * enclosing return type. */
                TryInfo ti = genTryHead(g, s->u.ret.value);
                Type *rt = subst(g, g->retType);
                Buf rb;
                bufInit(&rb, g->arena);
                bufPrintf(&rb, "(%s){ .tag = %s_%s, .u.%s = { ._0 = %s } }",
                          cType(g, rt), rt->name, ti.okVar, ti.okVar,
                          tryPayloadPath(g, &ti));
                cgReturn(g, bufCstr(&rb));
                return;
            }
            /* A returned place of an `@value` type is a **copy the callee builds**: the caller
             * owns what comes back, and the local the place names is dropped on the way out, so a
             * bit copy would leave the caller holding released storage. The checker marked it. */
            const char *cl = planRetClone(s) ? cloneValueText(g, g->retType, s->u.ret.value) : NULL;
            const char *v = cl ? cl : genTopExpr(g, s->u.ret.value);
            flushPrefix(g);              /* must precede the return */
            /* A plain local handed back is **moved out**: it is dead on the way out, so marking it
             * here keeps `cgReturn`'s drop sweep from releasing the state the caller now owns.
             * The name recorded is the source spelling; the sweep compares that too, because
             * inside a generic instance the generated name carries the instance suffix. */
            g->dropSkipName = (!cl && s->u.ret.value->kind == EX_IDENT) ? s->u.ret.value->u.ident.name : NULL;
            /* A **parameter** handed back is moved out in the same sense, and its hook does not run
             * from the block sweep: `genParamDrops` reaches it from the function epilogue (or from
             * the arena-less exit), where the statement-local `dropSkipName` is gone. Record the name
             * in the function-wide moved set as well, so the parameter epilogue skips a value the
             * caller now owns. */
            if (g->dropSkipName) noteMoved(g, g->dropSkipName);
            cgReturn(g, v);
            g->dropSkipName = NULL;
            return;
        }

        case ST_BREAK:
        case ST_CONTINUE: {
            /* `break` and `continue` leave these block levels behind, so the
             * arenas are released first, down to the level of the loop body.
             * The body's own arena is cleared when the next iteration enters
             * it. */
            /* Locals of the blocks being left run their hooks first: the hook may still need the
             * arena the slot lives in, which is released two lines down. */
            if (g->dropLoopBases.len > 0) genDropBlocksDownTo(g, *(size_t *)vecAt(&g->dropLoopBases,
                                                                                g->dropLoopBases.len - 1));
            int to = g->loopLen ? g->loopLevel[g->loopLen - 1] : 1;
            for (int lv = g->blkLevel; lv >= to; lv--) cgReleaseLevel(g, lv);
            if (s->kind == ST_BREAK) { cgLine(g, "break;"); return; }
            /* `continue` in a `for` must still run the step (C's `for` does); the desugared
             * `while` has it at the end of the body, behind a label. */
            int step = g->loopLen ? g->loopStep[g->loopLen - 1] : 0;
            if (step) {
                g->loopStepUsed[g->loopLen - 1] = true;
                cgLine(g, "goto __extc_forstep_%d;", step);
            }
            else      cgLine(g, "continue;");
            return;
        }

        case ST_EXPR:
            /* `f()?` as a statement of its own needs only the two lines that
             * evaluate it once and return on failure; nothing reads the
             * payload. */
            if (s->u.expr.expr->kind == EX_TRY) {
                (void)genTryHead(g, s->u.expr.expr);
                return;
            }
            const char *ex = genTopExpr(g, s->u.expr.expr);
            flushPrefix(g);
            /* A discarded **unwrap** (`f()!` as a statement) is the one shape that needs `(void)`:
             * it lowers to a union field read (`(g()).u.success._0;`), which gcc reports as
             * `unused-value` -- an error under `-Werror`. The parser builds `x!` as an `EX_SIGN`
             * node, the same node the prefix `!x` uses, distinguished only by position; here the
             * **type** tells them apart: a negation always yields `bool`, an unwrap never does.
             * Wrapping every discarded value instead would rewrite most generated files for
             * nothing. */
            Type *xt = s->u.expr.expr->type;
            bool isBool = xt && xt->kind == TY_BUILTIN && xt->name && strcmp(xt->name, "bool") == 0;
            bool unwrap = s->u.expr.expr->kind == EX_SIGN && xt && xt->kind != TY_VOID && !isBool;
            cgLine(g, unwrap ? "(void)(%s);" : "%s;", ex);
            return;

        case ST_BLOCK:
            cgLine(g, "{");
            g->indent++;
            genBlockBody(g, s);
            g->indent--;
            cgLine(g, "}");
            return;

        case ST_MATCH: stMatch(g, s); return;
    }
}

