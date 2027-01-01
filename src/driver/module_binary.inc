/* M6 interfaces have no source spelling. One-byte lengths, portable type codes,
 * no pointers. Only names and fixed signatures cross the native boundary. */
typedef struct {
    const unsigned char *p, *end;
    Ctx *ctx;
} ModuleReader;

/** @brief Read a bounded identifier. No arbitrary strings reach C symbol emission. */
static const char *moduleWord(ModuleReader *r) {
    if (r->p == r->end) return NULL;
    size_t n = *r->p++;
    if (!n || n > 127 || n > (size_t)(r->end - r->p)) return NULL;
    for (size_t i = 0; i < n; ++i) {
        unsigned c = r->p[i];
        if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (i && c >= '0' && c <= '9'))) return NULL;
    }
    const char *s = arenaStrndup(r->ctx->arena, (const char *)r->p, n);
    r->p += n;
    return s;
}

/** @brief Decode only closed scalar representations supported by the C adapter. */
static Type *moduleScalar(ModuleReader *r, bool mir) {
    static const char *const names[] = {"i8","i16","i32","i64","u8","u16","u32","u64","f32","f64","bool"};
    if (r->p == r->end) return NULL;
    unsigned k = *r->p++;
    if (mir && k == 12) return typeRef(r->ctx->arena, typeNamed(r->ctx->arena, "i64"));
    if (!k || k > sizeof names / sizeof *names) return NULL;
    return typeNamed(r->ctx->arena, names[k-1]);
}

/** @brief Reconstruct a bounded expression tree. All bindings are resolved
 * anew in the definition environment, including private helper references. */
static Expr *templateExpr(ModuleReader *r, unsigned depth) {
    if (depth > 64 || r->p == r->end) return NULL;
    Arena *a = r->ctx->arena;
    unsigned op = *r->p++;
    if (op == '+' || op == '-' || op == '*') {
        Expr *left = templateExpr(r, depth+1);
        if (!left) return NULL;
        Expr *right = templateExpr(r, depth+1);
        return right ? exprBinNew(a, op == '+' ? "+" : op == '-' ? "-" : "*", left, right, 1) : NULL;
    }
    const char *s = moduleWord(r);
    if (!s) return NULL;
    if (op == 'i') {
        if (*s != 'n' || !s[1] || strlen(s) > 10 || strspn(s+1, "0123456789") != strlen(s+1)) return NULL;
        return exprIntNew(a, strtol(s+1, NULL, 10), 1);
    }
    if (op == 'v') return exprIdent(a, s, 1);
    if (op != 'c') return NULL;
    Expr *arg = templateExpr(r, depth+1);
    if (!arg) return NULL;
    Expr *call = exprCallNew(a, exprIdent(a, s, 1), 1);
    *(Expr **)vecPush(&call->u.call.args) = arg;
    return call;
}

/** @brief Decode open declarations, retaining normal specialization,
 * macro expansion, host evaluation and ownership checks for new inputs. */
static bool moduleTemplates(ModuleReader *r, Module *m) {
    Arena *a = r->ctx->arena;
    if (r->p == r->end) return false;
    unsigned count = *r->p++;
    if (!count || count > 127) return false;
    for (unsigned i = 0; i < count; i++) {
        if (r->p == r->end) return false;
        unsigned flags = (unsigned)*r->p++ - 1;
        if (flags > 15 || (flags & 6) == 6) return false;
        FuncDef *f = arenaAllocZero(a, sizeof *f);
        f->ctx = r->ctx;
        f->srcPath = r->ctx->path;
        f->line = 1;
        f->name = moduleWord(r);
        if (!f->name) return false;
        f->isPrivate = flags & 1;
        f->isComptime = (flags & 2) != 0;
        vecInit(&f->params, a, sizeof(Param *));
        vecInit(&f->typeParams, a, sizeof(void *));
        vecInit(&f->buildParams, a, sizeof(CtParam));
        vecInit(&f->constParams, a, sizeof(void *));
        vecInit(&f->targs, a, sizeof(void *));
        if (flags & 4) {
            const char *formal = moduleWord(r);
            if (!formal || *formal < 'A' || *formal > 'Z') return false;
            *(const char **)vecPush(&f->typeParams) = formal;
        }
        const char *ret = moduleWord(r);
        if (!ret || r->p == r->end) return false;
        if (strcmp(ret, "void")) f->ret = typeNamed(a, ret);
        unsigned n = (unsigned)*r->p++ - 1;
        if (n > 64) return false;
        for (unsigned k = 0; k < n; k++) {
            Param *param = arenaAllocZero(a, sizeof *param);
            param->name = moduleWord(r);
            if (!param->name || r->p == r->end) return false;
            unsigned kind = *r->p++;
            const char *ty = moduleWord(r);
            if (!ty) return false;
            param->line = 1;
            param->type = typeNamed(a, ty);
            if (kind == 'm') {
                Vec args;
                vecInit(&args, a, sizeof(Type *));
                *(Type **)vecPush(&args) = param->type;
                param->type = typeFn(a, &args, typeNamed(a, "void"));
                param->type->macroSignature = true;
                m->hasMacros = true;
            } else if (kind != 't') return false;
            *(Param **)vecPush(&f->params) = param;
        }
        Expr *value = templateExpr(r, 0);
        if (!value) return false;
        Stmt *s = stmtNew(a, flags & 8 ? ST_RETURN : ST_EXPR, 1);
        if (flags & 8) s->u.ret.value = value;
        else s->u.expr.expr = value;
        f->body = stmtNew(a, ST_BLOCK, 1);
        vecInit(&f->body->u.block.stmts, a, sizeof(Stmt *));
        *(Stmt **)vecPush(&f->body->u.block.stmts) = s;
        *(FuncDef **)vecPush(&m->funcs) = f;
    }
    return r->p == r->end;
}

/** @brief Decode exactly the requested number of hexadecimal digits. */
static bool moduleNumber(ModuleReader *r, unsigned digits, uint64_t *out) {
    if ((size_t)(r->end-r->p) < digits) return false;
    uint64_t value = 0;
    for (unsigned i = 0; i < digits; ++i) {
        unsigned c = *r->p++;
        if (c >= '0' && c <= '9') c -= '0';
        else if (c >= 'a' && c <= 'f') c -= 'a'-10;
        else return false;
        value = (value << 4) | c;
    }
    *out = value;
    return true;
}

/** @brief Install immutable array declarations. The MIR builder materializes
 * children only for referenced globals, without an expression per element. */
static bool moduleData(ModuleReader *r, Module *m) {
    if (r->p == r->end) return false;
    unsigned count = *r->p++;
    if (!count || count > 127) return false;
    Arena *a = r->ctx->arena;
    for (unsigned i = 0; i < count; ++i) {
        const char *name = moduleWord(r);
        const char *type = moduleWord(r);
        int bits;
        bool sign;
        uint64_t line, n;
        if (!name || !type || !cxIntTypeName(type, &bits, &sign) ||
            !moduleNumber(r, 8, &line) || !line || line > INT32_MAX ||
            !moduleNumber(r, 8, &n) || !n || n > 16777216 ||
            n*(bits/4) > (size_t)(r->end-r->p)) return false;
        uint64_t *values = arenaAlloc(a, (size_t)n*sizeof *values);
        for (size_t k = 0; k < n; k++) {
            uint64_t v;
            if (!moduleNumber(r, bits/4, &v)) return false;
            values[k] = cxNormalizeValue(v, bits, sign);
        }
        GlobalDef *g = arenaAllocZero(a, sizeof *g);
        g->ctx = r->ctx;
        g->name = name;
        g->line = (int)line;
        g->ann = typeArray(a, (int64_t)n, typeNamed(a, type));
        g->isConst = true;
        g->moduleBits = values;
        *(GlobalDef **)vecPush(&m->globals) = g;
    }
    return r->p == r->end;
}

/** @brief Import a declaration without a parser, synthetic body or wrapper. */
static bool moduleBinary(Ctx *ctx, Module *m, size_t header, bool mir, bool open, bool data) {
    Arena *a = ctx->arena;
    const unsigned char *s = (const unsigned char *)ctx->src;
    ModuleReader reader = {s+header, s+ctx->srcLen, ctx}, *r = &reader;
    if (mir || open || data) {
        if (r->end-r->p < 64) return false;
        Sha256 h;
        unsigned char bytes[32];
        char hex[65];
        sha256Init(&h);
        sha256Update(&h, r->p+64, (size_t)(r->end-r->p-64));
        sha256Final(&h, bytes);
        sha256Hex(bytes, hex);
        if (memcmp(hex, r->p, 64)) return false;
        r->p += 64;
        if (data) return moduleData(r, m);
        if (open) return moduleTemplates(r, m);
    }
    if (r->p == r->end) return false;
    unsigned types = (unsigned)*r->p++ - 1;
    if (types > 127) return false;
    for (unsigned i = 0; i < types; ++i) {
        TypeDef *td = arenaAllocZero(a, sizeof *td);
        td->name = moduleWord(r);
        Type *base = moduleScalar(r, false);
        if (!td->name || !base || r->p == r->end) return false;
        unsigned tag = *r->p++;
        if (tag == 1) {
            td->scalarName = base->name;
            td->derivationDepth = 1;
        } else if (tag == 2) td->aliasTarget = base;
        else return false;
        td->ctx = ctx;
        td->line = 1;
        vecInit(&td->variants, a, sizeof(void *));
        vecInit(&td->typeParams, a, sizeof(void *));
        *(TypeDef **)vecPush(&m->types) = td;
    }
    if (r->p == r->end) return false;
    unsigned count = *r->p++;
    if (!count || count > 127) return false;
    for (unsigned i = 0; i < count; i++) {
        FuncDef *f = arenaAllocZero(a, sizeof *f);
        f->name = moduleWord(r);
        if (!f->name) return false;
        if (!mir) {
            f->nativeSymbol = moduleWord(r);
            if (!f->nativeSymbol || strncmp(f->nativeSymbol, "extcm_", 6) ||
                strlen(f->nativeSymbol) != 38 || strspn(f->nativeSymbol+6,"0123456789abcdef") != 32)
                return false;
            f->isExtern = f->hasEffects = f->extNoTrap = true;
            f->externLib = "c";
            f->extThreadMask = 1;
        }
        f->ctx = ctx;
        f->srcPath = ctx->path;
        f->line = 1;
        vecInit(&f->params, a, sizeof(Param *));
        vecInit(&f->typeParams, a, sizeof(void *));
        vecInit(&f->buildParams, a, sizeof(CtParam));
        vecInit(&f->constParams, a, sizeof(void *));
        vecInit(&f->targs, a, sizeof(void *));
        f->ret = moduleScalar(r, mir);
        if (!f->ret || r->p == r->end) return false;
        unsigned n = (unsigned)*r->p++ - 1;
        if (n > 64) return false;
        for (unsigned k = 0; k < n; k++) {
            Param *p = arenaAllocZero(a, sizeof *p);
            p->name = moduleWord(r);
            p->type = moduleScalar(r, mir);
            p->line = 1;
            if (!p->name || !p->type) return false;
            for (size_t j = 0; j < k; j++)
                if (!strcmp((*(Param **)vecAt(&f->params, j))->name, p->name)) return false;
            *(Param **)vecPush(&f->params) = p;
        }
        if (mir) {
            bool loan = f->ret->kind == TY_REF;
            if (r->p == r->end || (!loan && strcmp(f->ret->name, "i64"))) return false;
            for (size_t k = 0; k < n; k++) {
                Type *t = (*(Param **)vecAt(&f->params, k))->type;
                if (t->kind == TY_REF ? !loan : strcmp(t->name, "i64") && (!loan || strcmp(t->name, "bool")))
                    return false;
            }
            f->moduleProgram = r->p;
            unsigned size = *r->p++, pending = 1;
            if (!size || size > 126 || r->end-r->p < 3*size) return false;
            for (unsigned k = 0; k < size; k++, r->p += 3) {
                unsigned op = r->p[0], x = r->p[1], y = r->p[2];
                if (loan && op == 'n' && size == 1 && x == 1 && y == 1) {
                    pending = 0;
                } else if (loan) {
                    if (!pending || !x || x > n || y != 1) return false;
                    Type *t = (*(Param **)vecAt(&f->params, x-1))->type;
                    if (op == 'r' && t->kind == TY_REF) --pending;
                    else if (op == '?' && t->kind != TY_REF && !strcmp(t->name, "bool")) ++pending;
                    else return false;
                } else if (op == 'p') {
                    if (!x || x > n || y != 1) return false;
                } else if (!op || !strchr("+-*", op) || !x || !y || x > k || y > k) return false;
            }
            if (loan && pending) return false;
            f->body = stmtNew(a, ST_BLOCK, 1);
            vecInit(&f->body->u.block.stmts, a, sizeof(Stmt *));
        }
        *(FuncDef **)vecPush(&m->funcs) = f;
    }
    return r->p == r->end;
}
