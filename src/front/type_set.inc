/* Set expressions share ordinary type syntax and module lookup. Braces
 * belong to declarations, so a one-member set remains distinct from a
 * nominal type with the member's representation. */
static TypeSetExpr *parseSetExpression(Parser *p, int minimum);

/** @brief Only the outer atom may name a module-qualified trait. */
static Type *parseSetType(Parser *p) {
    if (parseTypeTooDeep(p)) return NULL;
    Type *t = parseTypeInner(p, true);
    p->typeDepth--;
    return t;
}

static TypeSetExpr *parseSetAtom(Parser *p) {
    skipNl(p);
    Token *token = cur(p);
    if (accept(p, "(")) {
        TypeSetExpr *inner = parseSetExpression(p, 1);
        skipNl(p);
        if (!inner || !expect(p, ")", NULL)) return NULL;
        return inner;
    }
    TypeSetExpr *e = arenaAllocZero(p->arena, sizeof *e);
    e->line = token->line;
    e->span = token->span;
    if (accept(p, "*")) e->op = '*';
    else if (at(p, "caps") && !strcmp(pk(p, 1)->text, ".")) {
        take(p);
        take(p);
        Token *cap = expectIdent(p, "a type capability");
        if (!cap) return NULL;
        e->capability = cap->text;
    } else {
        e->atom = parseSetType(p);
        if (!e->atom) return NULL;
    }
    return e;
}

static TypeSetExpr *parseSetExpression(Parser *p, int minimum) {
    if (parseTypeTooDeep(p)) return NULL;
    TypeSetExpr *lhs = parseSetAtom(p);
    while (lhs) {
        skipNl(p);
        int prec = at(p, "|") ? 1 : (at(p, "&") || at(p, "-")) ? 2 : 0;
        if (prec < minimum) break;
        Token *op = take(p);
        TypeSetExpr *rhs = parseSetExpression(p, prec + 1);
        if (!rhs) { lhs = NULL; break; }
        TypeSetExpr *node = arenaAllocZero(p->arena, sizeof *node);
        *node = (TypeSetExpr){.lhs = lhs, .rhs = rhs, .line = op->line, .span = op->span, .op = op->text[0]};
        lhs = node;
    }
    p->typeDepth--;
    return lhs;
}

/* Declaration order produces diagnostics in parameter order. */
static bool parseBoundExpression(Parser *p, TypeBound **list, size_t position) {
    TypeSetExpr *expr = parseSetExpression(p, 1);
    if (!expr) return false;
    while (*list) list = &(*list)->next;
    *list = arenaAllocZero(p->arena, sizeof **list);
    (*list)->position = position;
    (*list)->expression = expr;
    return true;
}

static bool parseTypeBound(Parser *p, TypeBound **list, size_t position) {
    return !p->ctx->mirTransfers || !accept(p, ":") || parseBoundExpression(p, list, position);
}
