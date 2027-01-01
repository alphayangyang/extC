/* Checked lexical fragments. Module loading has already qualified free names.
 * All copies remain unchecked syntax until the ordinary checker sees them. */
typedef struct MacroName MacroName;
typedef struct MacroArg MacroArg;
typedef struct MacroPass {
    Parser parser;
    Vec functions, aliases, methods;
    void (*copyName)(const Expr *, Expr *);
    unsigned serial, budget;
    bool failed, preview;
} MacroPass;

typedef struct {
    MacroPass *pass;
    MacroName *names;
    Ctx *lexical, *origin;
    const char *module;
    unsigned depth, constants, privateLoops, closures;
    size_t bound; /* caller locals already in scope at the enclosing selection */
    bool inTraversal, unrolled;
    Expr *site;
    AstExpansion *expansion;
    bool templateBody, definitionNames;
    Vec *slots;
    const char *operation;
} MacroScope;

struct MacroArg {
    Expr *literal;
    MacroScope home;
    Type *signature;
    bool used, linear;
    const char *operation;
};

struct MacroName {
    MacroName *prev;
    const char *name;
    const char *local;
    MacroArg *arg;
    bool readonly;
    Type *typeArg;
    Expr *constant;
    Type *hint;
};

static bool macroExpr(void *context, Expr *e);
static bool macroStmt(void *context, Stmt *s);

static bool macroError(MacroScope *s, Expr *e, const char *message) {
    Ctx *ctx = s->lexical;
    if ((s->definitionNames || e == s->site) && s->site) {
        e = s->site;
        ctx = s->origin;
    }
    s->pass->failed = true;
    ctxErrorAt(ctx ? ctx : s->pass->parser.ctx, e->line, e->span, NULL, "%s", message);
    return false;
}

static MacroName *macroBind(MacroScope *s, const char *name, const char *local, MacroArg *arg) {
    MacroName *b = arenaAllocZero(s->pass->parser.arena, sizeof *b);
    *b = (MacroName){.prev=s->names,.name=name,.local=local,.arg=arg};
    s->names = b;
    return b;
}

static MacroName *macroLookup(MacroScope *s, const char *name) {
    for (MacroName *b = s->names; b; b = b->prev)
        if (!strcmp(b->name, name)) return b;
    return NULL;
}

static const char *macroFresh(MacroScope *s) {
    return arenaPrintf(s->pass->parser.arena, "__extc_macro%u", s->pass->serial++);
}

static Type *macroMapType(void *context, Type *t);

static Type *macroShape(MacroPass *p, Type *t) {
    if (!t) return NULL;
    if (t->macroSignature) return t;
    if (t->kind == TY_UNRESOLVED && t->name)
        for (size_t i = 0; i < p->aliases.len; ++i) {
            TypeDef *d = *(TypeDef **)vecAt(&p->aliases, i);
            if (strcmp(t->name, d->name)) continue;
            if (d->typeParams.len != t->targs.len) {
                ctxError(p->parser.ctx,d->line,0,NULL,"wrong type argument count for macro alias %s",d->name);
                return NULL;
            }
            if (!t->targs.len) return d->aliasTarget;
            MacroScope alias = {.pass=p};
            for (size_t k = 0; k < t->targs.len; ++k) {
                const char *name = *(const char **)vecAt(&d->typeParams,k);
                macroBind(&alias,name,name,NULL)->typeArg = *(Type **)vecAt(&t->targs,k);
            }
            AstExpansion x = {.arena=p->parser.arena,.ctx=&alias,.mapType=macroMapType};
            return astExpandType(&x,d->aliasTarget);
        }
    return NULL;
}

static bool macroVoid(Type *t) {
    return !t || (t->name && !strcmp(t->name, "void"));
}

/* Generic element types come from the actual loop and its local bindings. */
static bool macroConcrete(Type *t) {
    if (!t) return true;
    if (t->name && startsUpper(t->name)) return false;
    for (size_t i = 0; i < t->targs.len; ++i)
        if (!macroConcrete(*(Type **)vecAt(&t->targs,i))) return false;
    return macroConcrete(t->inner) && macroConcrete(t->ret);
}

static void macroRequire(MacroScope *s, Expr *e, Type *type, const char *sameAs, const char *actualName) {
    if (macroVoid(type) || (!sameAs && !macroConcrete(type))) return;
    Arena *a = s->pass->parser.arena;
    MacroCheck *m = arenaAlloc(a, sizeof *m);
    *m = (MacroCheck){.expected=astExpandType(&(AstExpansion){.arena=a}, type),
                      .sameAs=sameAs, .actualName=actualName, .next=e->macroChecks};
    e->macroChecks = m;
}

static void macroAppend(Stmt *block, Stmt *item) {
    *(Stmt **)vecPush(&block->u.block.stmts) = item;
}

/* Keep the value position of a tail expression. In particular, forwarding
 * through an empty fragment must not manufacture another transfer. */
static bool macroResult(MacroScope *s, Expr *call, Stmt *body, Expr *tail) {
    if (tail && !body->u.block.stmts.len) {
        *call = *tail;
        s->pass->copyName(tail,call);
    } else {
        Expr *value = exprNew(s->pass->parser.arena, EX_BLOCK, call->line);
        value->span = call->span;
        value->focus = call->focus;
        value->u.block_.body = body;
        value->u.block_.tail = tail;
        *call = *value;
    }
    return true;
}

static Type *macroHint(MacroScope *s, Expr *e);

static bool macroBlock(MacroScope *s, Stmt *body) {
    Vec *items = &body->u.block.stmts;
    for (size_t i = 0; i < items->len; ++i) {
        Stmt *item = *(Stmt **)vecAt(items, i);
        if (!macroStmt(s, item)) return false;
        // A resume binds after evaluating the yielded expression, just like
        // a variable initializer. Its target is a name, not an AST child.
        if (item->kind == ST_YIELD && item->u.yield_.bind) {
            const char *old = item->u.yield_.bind;
            if (item->u.yield_.declares) {
                const char *local = s->depth ? macroFresh(s) : old;
                macroBind(s,old,local,NULL)->hint = item->u.yield_.bindAnn;
                item->u.yield_.bind = local;
            } else if (s->depth) {
                MacroName *b = macroLookup(s,old);
                if ((!b && s->templateBody) || (b && (!b->local || b->readonly || b->constant)))
                    return macroError(s,s->site,"resume target must be a writable lexical local");
                if (b) item->u.yield_.bind = b->local;
            }
        }
        if (item->kind == ST_VAR) {
            const char *old = item->u.var.name;
            const char *local = old;
            if (s->depth && strncmp(old, "__extc_", 7))
                local = s->templateBody && s->inTraversal ?
                    arenaPrintf(s->pass->parser.arena,"__extc_element%u",s->pass->serial++) : macroFresh(s);
            Type *hint = item->u.var.ann;
            if (!hint) hint = macroHint(s,item->u.var.init);
            macroBind(s, old, local, NULL)->hint = hint;
            item->u.var.name = local;
        }
    }
    return true;
}

static bool macroMatch(MacroScope *s, Expr *subject, Vec *arms) {
    if (!macroExpr(s, subject)) return false;
    for (size_t i = 0; i < arms->len; ++i) {
        MatchArm *arm = *(MatchArm **)vecAt(arms,i);
        MacroScope branch = *s;
        for (size_t k = 0; k < arm->binds.len; ++k) {
            const char **name = vecAt(&arm->binds,k);
            if (!strcmp(*name, "_")) continue;
            const char *local = s->depth ? macroFresh(s) : *name;
            macroBind(&branch, *name, local, NULL);
            *name = local;
        }
        if (!macroStmt(&branch, arm->body)) return false;
    }
    return true;
}

static bool macroStmt(void *context, Stmt *stmt) {
    MacroScope s = *(MacroScope *)context;
    if (s.depth) {
        if (!s.pass->budget) return macroError(&s,s.site,"macro expansion limit exceeded");
        --s.pass->budget;
    }
    if (stmt->kind == ST_WHILE) s.unrolled = false;
    if (s.unrolled && (stmt->kind == ST_BREAK || stmt->kind == ST_CONTINUE))
        return macroError(&s,s.site,"a statically expanded loop has no runtime jump target");
    if (stmt->kind == ST_BLOCK && s.depth && stmt->control &&
        stmt->control->operation == CT_ITERATE && stmt->control->end) {
        CtControl *c = stmt->control;
        stmt->control = NULL;
        macroBind(&s,c->binding,c->binding,NULL)->constant = c->sequence;
        s.unrolled = true;
    } else if (stmt->control && stmt->control->binding) {
        const char *name = stmt->control->binding;
        macroBind(&s,name,name,NULL);
    }
    if (s.inTraversal && s.templateBody && stmt->kind == ST_WHILE) ++s.privateLoops;
    if (stmt->kind == ST_MATCH)
        return macroMatch(&s, stmt->u.match.scrutinee, &stmt->u.match.arms);
    if (stmt->kind == ST_BLOCK) return macroBlock(&s, stmt);
    if (s.templateBody && stmt->kind == ST_RETURN) {
        return macroError(&s,s.site,"a macro procedure requires a single tail return");
    }
    if (!astWalkStmtChildren(stmt, &(AstVisit){macroExpr, macroStmt, &s})) return false;
    if (stmt->kind == ST_EXPR && stmt->u.expr.expr->kind == EX_BLOCK &&
        !stmt->u.expr.expr->u.block_.tail && !stmt->u.expr.expr->macroChecks && s.depth)
        *stmt = *stmt->u.expr.expr->u.block_.body;
    return true;
}

/** The environment is a persistent list. It describes bindings, never values. */
static MacroArg *macroArgument(MacroScope *s, Expr *actual, Type *shape) {
    if (actual->kind == EX_IDENT) {
        MacroName *b = macroLookup(s, actual->u.ident.name);
        if (b && b->arg) {
            if (b->arg->signature->params.len != shape->params.len ||
                macroVoid(b->arg->signature->ret) != macroVoid(shape->ret)) {
                macroError(s,actual,"incompatible forwarded macro signature");
                return NULL;
            }
            return b->arg;
        }
    }
    if (!actual->macroLiteral || actual->kind != EX_LAMBDA ||
        actual->u.lambda.params.len != shape->params.len) {
        macroError(s, actual, "expected a macro literal with the declared parameter count");
        return NULL;
    }
    MacroArg *arg = arenaAllocZero(s->pass->parser.arena, sizeof *arg);
    arg->linear = s->inTraversal;
    arg->literal = actual;
    arg->signature = shape;
    arg->home = *s;
    return arg;
}

static void macroCopied(void *context, const Expr *src, Expr *dst);
static Stmt *macroSelect(void *ctx, Stmt *stmt);

static bool macroInvoke(MacroScope *s, Expr *e, MacroArg *arg) {
    if (s->closures != arg->home.closures)
        return macroError(s,e,"a macro parameter cannot be captured by a runtime closure");
    if (s->privateLoops)
        return macroError(s,e,"a pipeline fragment cannot be replayed by a private loop");
    if (arg->used && arg->linear) return macroError(s, e, "macro argument has more than one static expansion site");
    arg->used = true;
    Arena *a = s->pass->parser.arena;
    Stmt *init = NULL;
    bool *temporary = NULL;
    Vec values = e->u.call.args;
    Vec *args = &values;
    Vec *params = &arg->literal->u.lambda.params;
    if (args->len != params->len) return macroError(s, e, "wrong number of macro arguments");
    MacroScope child = arg->home;
    child.depth = s->depth + 1;
    child.unrolled = s->unrolled;
    if (arg->literal->flowChain && params->len) {
        child.slots = params;
        child.operation = arg->operation;
    }
    for (size_t i = 0; i < args->len; ++i) {
        Expr *actual = *(Expr **)vecAt(args, i);
        Param *param = *(Param **)vecAt(params, i);
        Type *type = *(Type **)vecAt(&arg->signature->params, i);
        Type *shape = macroShape(s->pass, type);
        if (shape) {
            MacroArg *next = macroArgument(s, actual, shape);
            if (!next) return false;
            macroBind(&child, param->name, NULL, next);
        } else {
            MacroName *known = actual->kind == EX_IDENT ? macroLookup(s,actual->u.ident.name) : NULL;
            if (known && known->constant && type->name &&
                !strcmp(type->name,known->constant->kind == EX_BOOL ? "bool" : "i64")) {
                macroBind(&child,param->name,param->name,NULL)->constant = known->constant;
                *(Expr **)vecAt(args,i) = known->constant;
                continue;
            }
            if (!macroExpr(s, actual)) return false;
            if (actual->kind != EX_IDENT || actual->pipeSlot || actual->typeArg) {
                /* Preserve the call position even if the fragment ignores its
                 * parameter. Never insert another transfer for existing places. */
                if (!init) {
                    init = emptyBlock(&s->pass->parser,e->line);
                    temporary = arenaAllocZero(a,args->len*sizeof *temporary);
                }
                temporary[i] = true;
                Type *ann = macroConcrete(type) ? astExpandType(&(AstExpansion){.arena=a},type) : NULL;
                const char *tmp = macroFresh(s);
                Stmt *binding = stmtVarNew(a,tmp,ann,actual,ann && ann->mut,actual->line);
                binding->span = actual->span;
                binding->macroInput = !actual->prefix;
                macroAppend(init,binding);
                actual = exprIdent(a,tmp,actual->line);
                *(Expr **)vecAt(args,i) = actual;
            }
            MacroName *b = macroBind(&child, param->name, actual->u.ident.name, NULL);
            b->readonly = true;
            b->hint = type;
        }
    }
    /* A fragment is syntax. Keep the original pristine for other static
     * uses, including mutually exclusive branches. Linear continuations
     * have a unique insertion site and can reuse their syntax directly. */
    Stmt *body = arg->literal->u.lambda.body;
    Vec locals;
    vecInit(&locals,a,sizeof(const char *));
    AstExpansion copy = {.arena=a,.ctx=&child,.copied=macroCopied,.stmt=macroSelect,
                         .bindings=&locals,.deferFragments=true};
    child.bound = 0;
    child.expansion = &copy;
    child.site = s->definitionNames && s->site ? s->site : e;
    child.origin = s->definitionNames && s->site ? s->origin : s->lexical;
    if (!arg->linear) body = astExpandStmt(&copy,body);
    if (s->pass->failed || s->pass->parser.ctx->hasError) return false;
    Expr *tail = NULL;
    if (!macroVoid(arg->signature->ret)) {
        Expr *expr = statementValue(&s->pass->parser, body);
        tail = expr->u.block_.tail;
        if (!tail) return macroError(s, e, "a value macro needs a tail expression");
    }
    if (!macroBlock(&child, body) || (tail && !macroExpr(&child, tail))) return false;
    if (init) {
        for (size_t i = 0; i < body->u.block.stmts.len; ++i)
            macroAppend(init,*(Stmt **)vecAt(&body->u.block.stmts,i));
        body = init;
    }
    macroResult(s, e, body, tail);
    Type *ret = arg->signature->ret;
    const char *sameAs = NULL;
    for (size_t i = 0; i < args->len; ++i) {
        Type *type = *(Type **)vecAt(&arg->signature->params,i);
        Expr *actual = *(Expr **)vecAt(args,i);
        if (actual->kind != EX_IDENT || macroShape(s->pass,type)) continue;
        const char *name = actual->u.ident.name;
        if (!temporary || !temporary[i]) macroRequire(s,e,type,NULL,name);
        if (type->name && startsUpper(type->name) && ret && ret->name && !strcmp(type->name,ret->name))
            sameAs = name;
    }
    if (tail) macroRequire(s,init ? tail : e,ret,sameAs,NULL);
    return true;
}

static Expr *macroLiteral(MacroScope *s, size_t count, int line) {
    Arena *a = s->pass->parser.arena;
    Expr *e = exprNew(a, EX_LAMBDA, line);
    e->macroLiteral = true;
    vecInit(&e->u.lambda.params, a, sizeof(Param *));
    vecInit(&e->u.lambda.inits, a, sizeof(FieldInit *));
    vecInit(&e->u.lambda.captures, a, sizeof(LamCap *));
    for (size_t i = 0; i < count; ++i) {
        Param *p = arenaAllocZero(a, sizeof *p);
        p->name = macroFresh(s);
        p->line = line;
        *(Param **)vecPush(&e->u.lambda.params) = p;
    }
    e->u.lambda.body = emptyBlock(&s->pass->parser, line);
    return e;
}

static Expr *macroFirst(MacroScope *s, Expr *literal) {
    Param *p = *(Param **)vecAt(&literal->u.lambda.params,0);
    return exprIdent(s->pass->parser.arena, p->name, literal->line);
}

static Stmt *macroStatement(MacroScope *s, Expr *e) {
    Stmt *stmt = stmtNew(s->pass->parser.arena, ST_EXPR, e->line);
    stmt->u.expr.expr = e;
    stmt->span = e->span;
    return stmt;
}

static Expr *macroSource(MacroScope *s, Expr *chain) {
    Parser *p = &s->pass->parser;
    int line = chain->line;
    Expr *source = macroLiteral(s, 1, line);
    Token item = {.line=line, .span=chain->focus,
                  .text=arenaPrintf(p->arena,"__extc_element%u",s->pass->serial++)};
    Expr *send = exprCallNew(p->arena, macroFirst(s, source), line);
    *(Expr **)vecPush(&send->u.call.args) = exprIdent(p->arena, item.text, line);
    Stmt *body = emptyBlock(p, line);
    macroAppend(body, macroStatement(s,send));
    macroAppend(source->u.lambda.body, forElements(p, &item, chain->u.call.callee, body, line));
    return source;
}

static bool macroTraversal(MacroPass *p, Type *t) {
    Type *run = macroShape(p,t);
    if (!run || run->params.len != 1 || !macroVoid(run->ret)) return false;
    Type *send = macroShape(p, *(Type **)vecAt(&run->params,0));
    return send && send->params.len == 1 && macroVoid(send->ret);
}

static CtParam *macroStaticAt(FuncDef *f, size_t position) {
    for (size_t i = 0; i < f->buildParams.len; ++i) {
        CtParam *ct = vecAt(&f->buildParams,i);
        if (ct->position == position) return ct;
    }
    return NULL;
}

/* Resolve local declarations before the implicit library. No operation names
 * or terminal list: source and continuation are identified by their shape. */
static FuncDef *macroOperation(MacroPass *p, const char *name) {
    FuncDef *fallback = NULL;
    for (size_t i = 0; i < p->functions.len; ++i) {
        FuncDef *f = *(FuncDef **)vecAt(&p->functions,i);
        if (!strcmp(f->name,name)) return f;
        const char *shortName = strrchr(f->name,'$');
        if (shortName && !strcmp(shortName+1,name) && f->modName && !strcmp(f->modName,"flow"))
            fallback = f;
    }
    return fallback;
}

static bool macroChain(MacroScope *s, Expr *stage) {
    Expr *chain = stage->u.block_.tail;
    MacroPass *p = s->pass;
    Arena *a = p->parser.arena;
    Vec calls = chain->u.call.args;
    Expr *source = macroSource(s,chain);
    size_t start = 0;
    for (size_t k = 0; k < calls.len; ++k) {
        Expr *call = *(Expr **)vecAt(&calls,k);
        if (call->kind != EX_CALL || call->u.call.callee->kind != EX_IDENT)
            return macroError(s, call, "expected a static element operation");
        const char *name = call->u.call.callee->u.ident.name;
        FuncDef *f = macroOperation(p,name);
        if (!f) return macroError(s,call,"unknown element operation");
        if (!f->params.len || macroStaticAt(f,0) ||
            !macroTraversal(p,(*(Param **)vecAt(&f->params,0))->type))
            return macroError(s,call,"expected a traversal as the first parameter");
        size_t count = f->params.len + f->buildParams.len;
        Type *last = macroShape(p,(*(Param **)vecAt(&f->params,f->params.len-1))->type);
        bool more = !macroStaticAt(f,count-1) && last && last->params.len == 1 &&
                    macroTraversal(p,*(Type **)vecAt(&last->params,0));
        if (more && k+1 == calls.len)
            return macroError(s,call,"finish the element pipeline with a terminal operation");
        call->flowChain = true;
        Vec raw = call->u.call.args;
        if (raw.len+1+more != count) return macroError(s,call,"wrong element operation argument count");
        call->u.call.callee->u.ident.name = f->name;
        Vec *args = &call->u.call.args;
        vecInit(args,a,sizeof(Expr *));
        *(Expr **)vecPush(args) = source;
        size_t param = 1;
        for (size_t i = 0; i < raw.len; ++i) {
            Expr *v = *(Expr **)vecAt(&raw,i);
            if (!macroStaticAt(f,i+1)) {
                Type *shape = macroShape(p,(*(Param **)vecAt(&f->params,param++))->type);
                if (shape && !v->macroLiteral) {
                    Expr *fragment = macroLiteral(s,shape->params.len,v->line);
                    fragment->span = v->span;
                    fragment->u.lambda.body->span = v->span;
                    macroAppend(fragment->u.lambda.body, macroStatement(s,v));
                    fragment->flowChain = true; /* bind dot slots when invoked */
                    v = fragment;
                }
            }
            *(Expr **)vecPush(args) = v;
        }
        if (more) {
            Expr *rest = macroLiteral(s,1,call->line);
            macroAppend(rest->u.lambda.body, macroStatement(s,*(Expr **)vecAt(&calls,k+1)));
            *(Expr **)vecPush(args) = rest;
            source = macroFirst(s,rest);
            continue;
        }
        /* A terminal closes the current traversal. If another dot follows,
         * bind the entire previous expression as a new input, as for |>. */
        Expr *first = *(Expr **)vecAt(&calls,start);
        stage->u.block_.tail = first;
        if (!macroExpr(s,first)) return false;
        if (k+1 == calls.len) break;
        start = k+1;
        Expr *next = *(Expr **)vecAt(&calls,start);
        Expr *prev = arenaAlloc(a,sizeof *prev);
        *prev = *stage;
        const char *inputName = macroFresh(s);
        Stmt *input = stmtVarNew(a,inputName,NULL,prev,false,next->line);
        input->pipeInput = true;
        input->span = next->focus;
        stage->u.block_.body = wrapInBlock(&p->parser,input);
        stage->focus = next->focus;
        chain->line = next->line;
        chain->focus = next->focus;
        chain->u.call.callee = exprIdent(a,inputName,next->line);
        chain->u.call.callee->pipeUse = true;
        source = macroSource(s,chain);
    }
    return true;
}

static void macroCopied(void *context, const Expr *src, Expr *dst) {
    MacroScope *s = context;
    s->pass->copyName(src,dst);
}

static Type *macroMapType(void *context, Type *t) {
    /* The checker only sees the expanded lexical fragment. Resolve known
     * [N] bounds here, as stageType does for ordinary specializations. */
    if (t->kind == TY_ARRAY && t->param && t->asize < 0) {
        MacroScope *scope = context;
        MacroName *b = macroLookup(scope, t->param);
        if (!b || !b->constant) return NULL;
        CxFold value = parserFold(&scope->pass->parser, b->constant);
        if (b->constant->kind == EX_BOOL || value.status != CXF_OK ||
            !value.value.v || value.value.v > INT64_MAX) {
            macroError(scope, b->constant, "expected a positive i64 array length");
            return NULL;
        }
        return typeArray(scope->pass->parser.arena, (int64_t)value.value.v,
                         astExpandType(scope->expansion, t->inner));
    }
    if (t->kind != TY_UNRESOLVED || !t->name) return NULL;
    MacroName *b = macroLookup(context, t->name);
    return b ? b->typeArg : NULL;
}

/* The loader has qualified module constants. A runtime binding always
 * shadows a like-named constant, including in an unrolled caller fragment. */
static bool macroConstant(void *ctx, const Expr *id, CxFoldValue *out, const char **why) {
    MacroScope *s = ctx;
    MacroName *b = macroLookup(s,id->u.ident.name);
    if (b) {
        if (!b->constant || b->constant->kind == EX_BOOL) return false;
        CxFold value = parserFold(&s->pass->parser,b->constant);
        if (value.status != CXF_OK) return false;
        *out = value.value;
        return true;
    }
    Vec *globals = &s->pass->parser.mod->globals;
    for (size_t i = 0; i < globals->len; ++i) {
        GlobalDef *g = *(GlobalDef **)vecAt(globals,i);
        if (!g->isConst || !g->init || strcmp(g->name,id->u.ident.name)) continue;
        if (s->constants >= 32 || !s->pass->budget) break;
        s->pass->budget--;
        MacroScope nested = {.pass=s->pass, .constants=s->constants+1};
        CxFoldEnv env = {macroConstant,&nested,s->pass->parser.arena};
        return cxDeclaredWord(g,g->ann,cxFoldExpr(&env,g->init),out);
    }
    *why = "expected a static integer";
    return false;
}

static bool macroInteger(MacroScope *s, Expr *e, int64_t *value) {
    CxFoldEnv env = {macroConstant,s,s->pass->parser.arena};
    CxFold f = cxFoldExpr(&env,e);
    if (f.status != CXF_OK || (!f.value.isSigned && f.value.v > INT64_MAX)) return false;
    *value = (int64_t)f.value.v;
    return true;
}

static bool macroTest(MacroScope *s, Expr *e, bool *test);

static bool macroFlag(void *ctx, Expr *e, bool *test) {
    MacroScope *s = ctx;
    MacroName *b = macroLookup(s,e->u.ident.name);
    if (b) {
        if (!b->constant || b->constant->kind != EX_BOOL) return false;
        *test = b->constant->u.bval;
        return true;
    }
    Vec *globals = &s->pass->parser.mod->globals;
    for (size_t i = 0; i < globals->len; ++i) {
        GlobalDef *g = *(GlobalDef **)vecAt(globals,i);
        if (!g->isConst || !g->init || strcmp(g->name,e->u.ident.name)) continue;
        if (s->constants >= 32 || !s->pass->budget) return false;
        if (g->ann && (!g->ann->name || strcmp(g->ann->name,"bool"))) return false;
        --s->pass->budget;
        MacroScope nested = {.pass=s->pass,.constants=s->constants+1};
        return macroTest(&nested,g->init,test);
    }
    return false;
}

static bool macroTest(MacroScope *s, Expr *e, bool *test) {
    CxFoldEnv env = {macroConstant,s,s->pass->parser.arena};
    return cxFoldBoolean(&env,macroFlag,e,test);
}

/* A control expression may skip an untaken operand. Static arguments
 * instead have to prove both operands before erasing their evaluation. */
static bool macroCondition(MacroScope *s, Expr *e, bool *test) {
    if (e->kind == EX_UN && !strcmp(e->u.un.op,"!")) {
        if (!macroCondition(s,e->u.un.operand,test)) return false;
        *test = !*test;
        return true;
    }
    if (e->kind == EX_BIN && (!strcmp(e->u.bin.op,"&&") || !strcmp(e->u.bin.op,"||"))) {
        if (!macroCondition(s,e->u.bin.left,test)) return false;
        if (*test == !strcmp(e->u.bin.op,"||")) return true;
        return macroCondition(s,e->u.bin.right,test);
    }
    return macroTest(s,e,test);
}

/* Select before visiting either branch. In particular only one occurrence
 * of a forwarded fragment is charged against its expansion limit. */
static Stmt *macroSelect(void *ctx, Stmt *stmt) {
    CtControl *control = stmt->control;
    if (!control) return NULL;
    /* Selection runs before hygienic renaming. Bring the newly entered
     * lexical bindings into this selection only, preserving the precedence
     * of an index introduced after same-named outer locals. */
    MacroScope scope = *(MacroScope *)ctx;
    MacroScope *s = &scope;
    AstExpansion select = *s->expansion;
    select.ctx = s;
    s->expansion = &select;
    while (s->bound < select.bindings->len) {
        const char *name = *(const char **)vecAt(select.bindings,s->bound++);
        macroBind(s,name,name,NULL);
    }
    Stmt *empty = emptyBlock(&s->pass->parser,stmt->line);
    if (control->operation == CT_ITERATE && control->end) {
        int64_t lo, hi;
        if (!macroInteger(s,control->sequence,&lo) || !macroInteger(s,control->end,&hi)) {
            macroError(s,s->site,"macro range needs two static integer bounds");
            return empty;
        }
        uint64_t count = lo < hi ? (uint64_t)hi - (uint64_t)lo : 0;
        if (count > s->pass->budget) {
            macroError(s,s->site,"macro expansion limit exceeded in static range");
            return empty;
        }
        s->pass->budget -= (unsigned)count;
        Stmt original = *stmt;
        original.control = NULL;
        Arena *a = s->pass->parser.arena;
        for (int64_t i = lo; i < hi; ++i) {
            MacroScope iteration = *s;
            AstExpansion x = *s->expansion;
            iteration.expansion = &x;
            x.ctx = &iteration;
            Expr *index = exprStaticInt(a,i,stmt->line);
            macroBind(&iteration,control->binding,control->binding,NULL)->constant = index;
            Stmt *copy = astExpandStmt(&x,&original);
            if (s->pass->failed || s->pass->parser.ctx->hasError) return empty;
            /* Retain the lexical index until fragment expansion. No index
             * variable or control annotation survives into checking. */
            copy->control = arenaAlloc(a,sizeof *control);
            *copy->control = *control;
            copy->control->sequence = index;
            macroAppend(empty,copy);
        }
        return empty;
    }
    if (control->operation != CT_ASSERT && control->operation != CT_BRANCH) {
        macroError(s,s->site,"macro procedures support comptime ranges, if and assert");
        return empty;
    }
    bool assertion = control->operation == CT_ASSERT, ok;
    Expr *test = assertion ? stmt->u.expr.expr : stmt->u.ifs.cond;
    if (!macroCondition(s,test,&ok)) {
        macroError(s,s->site,"macro condition requires a static boolean");
        return empty;
    }
    if (assertion) {
        if (!ok) {
            Expr *msg = control->message.len ? *(Expr **)vecAt(&control->message,0) : NULL;
            macroError(s,s->site,msg && msg->kind == EX_STR ? msg->u.str.text : "compile-time assertion failed");
        }
        return empty;
    }
    Stmt *chosen = ok ? stmt->u.ifs.thenBody : stmt->u.ifs.elseBody;
    return chosen ? astExpandStmt(s->expansion,chosen) : empty;
}

/* Keep a syntactic receiver hint only for candidate selection. The typed
 * self binding is still checked by the normal type and permission rules. */
/* A callee's [n]T is still symbolic until its build arguments are
 * substituted. Never install the callee's unbound n at the call site. */
static bool macroHasPendingLength(Type *t) {
    if (!t) return false;
    if (t->kind == TY_ARRAY && (t->param || t->bound)) return true;
    for (size_t i = 0; i < t->targs.len; ++i)
        if (macroHasPendingLength(*(Type **)vecAt(&t->targs,i))) return true;
    for (size_t i = 0; i < t->params.len; ++i)
        if (macroHasPendingLength(*(Type **)vecAt(&t->params,i))) return true;
    return macroHasPendingLength(t->inner) || macroHasPendingLength(t->ret);
}

static Type *macroHint(MacroScope *s, Expr *e) {
    if (!e) return NULL;
    Arena *a = s->pass->parser.arena;
    if (e->kind == EX_IDENT) {
        MacroName *b = macroLookup(s,e->u.ident.name);
        return b ? b->hint : NULL;
    }
    if (e->kind == EX_STRUCTLIT) return typeNamed(a,e->u.lit.name);
    if (e->kind == EX_CONV) return e->u.conv.type ? e->u.conv.type : typeNamed(a,e->u.conv.typeName);
    if (e->kind == EX_REF) {
        Type *base = macroHint(s,e->u.ref.operand);
        return base ? typeRef(a,base) : NULL;
    }
    if (e->kind == EX_CALL && e->u.call.callee->kind == EX_IDENT) {
        Vec *funcs = &s->pass->parser.mod->funcs;
        for (size_t k = 0; k < funcs->len; ++k) {
            FuncDef *f = *(FuncDef **)vecAt(funcs,k);
            if (!strcmp(f->name,e->u.call.callee->u.ident.name))
                return f->buildParams.len && macroHasPendingLength(f->ret) ? NULL : f->ret;
        }
    }
    if (e->kind == EX_INT)
        return typeNamed(a, e->u.ival < 0 ? "u64" : e->u.ival > 2147483647LL ? "i64" : "i32");
    const char *name = e->kind == EX_BOOL ? "bool" :
                       e->kind == EX_FLOAT ? "f64" : NULL;
    return name ? typeNamed(a,name) : NULL;
}

typedef struct {
    Param *param;
    CtParam *ct;
    const char *name;
    Expr *value;
    size_t index;
} MacroActual;

/* The mapping is computed before any actual is expanded. Walk it in
 * spelling order even when formal order differs. */
static MacroActual **macroOrder(MacroScope *s, Expr *site, FuncDef *f, Vec *args) {
    Arena *a = s->pass->parser.arena;
    size_t n = f->params.len + f->buildParams.len;
    if (args->len > n) { macroError(s,site,"too many arguments for macro procedure"); return NULL; }
    MacroActual *slots = arenaAllocZero(a,n*sizeof *slots);
    MacroActual **order = arenaAllocZero(a,n*sizeof *order);
    size_t j = 0;
    for (size_t i = 0; i < n; ++i) {
        MacroActual *m = &slots[i];
        m->index = i;
        m->ct = macroStaticAt(f,i);
        if (m->ct) m->name = *(const char **)vecAt(&f->typeParams,m->ct->formalIndex);
        else {
            if (j >= f->params.len) { macroError(s,site,"use positional comptime parameters"); return NULL; }
            m->param = *(Param **)vecAt(&f->params,j++);
            m->name = m->param->name;
        }
    }
    bool named = false;
    for (size_t i = 0; i < args->len; ++i) {
        Expr *v = *(Expr **)vecAt(args,i);
        size_t k = i;
        if (v->argLabel) {
            named = true;
            for (k = 0; k < n && strcmp(slots[k].name,v->argLabel); ++k) {}
            if (k == n) { macroError(s,v,"unknown macro argument label"); return NULL; }
            v->argLabel = NULL;
        } else if (v->trailingLambda) k = n-1;
        else if (named) { macroError(s,v,"positional argument after a named argument"); return NULL; }
        if (slots[k].value) { macroError(s,v,"duplicate macro argument"); return NULL; }
        slots[k].value = v;
        order[i] = &slots[k];
    }
    j = args->len;
    for (size_t i = 0; i < n; ++i) {
        MacroActual *m = &slots[i];
        if (m->value) continue;
        Expr *v = m->param ? m->param->dflt : NULL;
        if (!v) {
            macroError(s,site,arenaPrintf(a,"missing macro argument %s",m->name));
            return NULL;
        }
        m->value = astExpandExpr(&(AstExpansion){.arena=a},v);
        order[j++] = m;
    }
    return order;
}

static bool macroTypes(MacroScope *s, Expr *site, Vec *names, Vec *types) {
    if (types->len != names->len) return macroError(s,site,"wrong number of macro type arguments");
    for (size_t i = 0; i < names->len; ++i) {
        const char *name = *(const char **)vecAt(names,i);
        macroBind(s,name,name,NULL)->typeArg = *(Type **)vecAt(types,i);
    }
    return true;
}

static bool macroCall(MacroScope *s, Expr *e, FuncDef *f) {
    MacroPass *p = s->pass;
    Arena *a = p->parser.arena;
    if (f->isPrivate && strcmp(f->modName ? f->modName : "", s->module ? s->module : ""))
        return macroError(s, e, "a private macro procedure is only visible in its own module");
    if (!f->body || e->isSpawn) return macroError(s,e,"expected a synchronous macro procedure");
    MacroScope child = {.pass=p, .lexical=f->ctx, .module=f->modName, .depth=s->depth+1, .templateBody=true, .definitionNames=true};
    child.inTraversal = e->flowChain || (s->templateBody && s->inTraversal);
    child.privateLoops = s->privateLoops;
    child.unrolled = s->unrolled;
    child.closures = s->closures;
    MacroArg *upstream = NULL, *continuation = NULL;
    const char *resultBinding = NULL;
    Stmt *init = emptyBlock(&p->parser, e->line);
    Vec args;
    if (e->kind == EX_METHOD) {
        Expr *recv = e->u.method.recv;
        Type *hint = macroHint(s,recv);
        Type *base = hint && hint->kind == TY_REF ? hint->inner : hint;
        if (f->owner && f->owner->typeParams.len &&
            (!base || !macroTypes(&child,e,&f->owner->typeParams,&base->targs)))
            return macroError(s,e,"annotate the generic macro receiver");
        Param *self = *(Param **)vecAt(&f->params,0);
        if (self->type->kind == TY_REF && (!hint || hint->kind != TY_REF))
            recv = exprArgumentRef(a,recv);
        vecInit(&args,a,sizeof(Expr *));
        *(Expr **)vecPush(&args) = recv;
        for (size_t i = 0; i < e->u.method.args.len; ++i)
            *(Expr **)vecPush(&args) = *(Expr **)vecAt(&e->u.method.args,i);
    } else if (e->kind == EX_GENCALL) {
        if (!macroTypes(&child,e,&f->typeParams,&e->u.gencall.targs)) return false;
        args = e->u.gencall.args;
    } else args = e->u.call.args;
    MacroActual **order = macroOrder(s,e,f,&args);
    if (!order) return false;
    if (!s->pass->preview && s->lexical && s->lexical->editor) {
        MacroFact *entry = vecPush(&p->parser.mod->macroFacts);
        *entry = (MacroFact){.caller=s->lexical, .procedure=f, .invocation=e->span, .token=e->focus};
        if (!e->flowChain) {
            entry->actuals = arenaAllocZero(a,(f->params.len+f->buildParams.len)*sizeof(SourceSpan));
            for (size_t i = 0; i < args.len; ++i)
                entry->actuals[order[i]->index] = order[i]->value->span;
        }
    }
    size_t count = f->params.len + f->buildParams.len;
    Vec locals;
    vecInit(&locals,a,sizeof(const char *));
    AstExpansion expansion = {.arena=a, .ctx=&child, .mapType=macroMapType, .copied=macroCopied,
                              .stmt=macroSelect, .bindings=&locals, .deferFragments=!child.inTraversal};
    child.site = s->definitionNames && s->site ? s->site : e;
    child.origin = s->definitionNames && s->site ? s->origin : s->lexical;
    child.expansion = &expansion;
    /* Infer from the written arguments before building any annotations.
     * Inspect types only. Evaluation remains in source order below. */
    for (size_t k = 0; k < count && f->typeParams.len; ++k) {
        if (!order[k]->param) continue;
        Type *formal = order[k]->param->type;
        if (formal->macroSignature || macroConcrete(formal)) continue;
        Type *hint = macroHint(s,order[k]->value);
        while (hint && formal->kind == TY_REF && hint->kind == TY_REF) {
            formal = formal->inner;
            hint = hint->inner;
        }
        if (!hint || !macroConcrete(hint) || !formal->name || !startsUpper(formal->name) ||
            macroLookup(&child,formal->name)) continue;
        macroBind(&child,formal->name,formal->name,NULL)->typeArg = hint;
    }
    for (size_t k = 0; k < count; ++k) {
        MacroActual *entry = order[k];
        size_t i = entry->index;
        Expr *actual = entry->value;
        CtParam *ct = entry->ct;
        if (ct) {
            const char *name = *(const char **)vecAt(&f->typeParams,ct->formalIndex);
            if (ct->kind == CT_I64) {
                int64_t n;
                if (!macroInteger(s,actual,&n)) return macroError(s,actual,"expected a static integer");
                macroBind(&child,name,name,NULL)->constant = exprStaticInt(a,n,actual->line);
                continue;
            }
            if (ct->kind == CT_BOOL) {
                bool test;
                if (!macroTest(s,actual,&test)) return macroError(s,actual,"expected a static boolean");
                macroBind(&child,name,name,NULL)->constant = exprBoolNew(a,test,actual->line);
                continue;
            }
            if (actual->kind != EX_IDENT)
                return macroError(s,actual,"expected a static type argument");
            MacroName *outer = macroLookup(s, actual->u.ident.name);
            macroBind(&child,name,name,NULL)->typeArg = actual->typeArg ? actual->typeArg :
                outer && outer->typeArg ? outer->typeArg : typeNamed(a,actual->u.ident.name);
            continue;
        }
        Param *param = entry->param;
        Type *ann = astExpandType(&expansion,param->type);
        Type *shape = macroShape(p,ann);
        if (shape) {
            MacroArg *arg = macroArgument(s, actual, shape);
            if (!arg) return false;
            if (e->flowChain) arg->linear = true;
            if (e->flowChain && !i) upstream = arg;
            if (e->flowChain && i+1 == count && shape->params.len == 1 &&
                macroTraversal(p,*(Type **)vecAt(&shape->params,0))) continuation = arg;
            const char *shortName = strrchr(f->name,'$');
            arg->operation = shortName ? shortName+1 : f->name;
            macroBind(&child, param->name, NULL, arg);
        } else {
            if (!macroExpr(s, actual)) return false;
            const char *local = macroFresh(s);
            if (param->receives && !actual->prefix && (actual->kind == EX_IDENT ||
                actual->kind == EX_FIELD || actual->kind == EX_INDEX || actual->kind == EX_DEREF))
                return macroError(s,actual,"pass an owned value with take or clone");
            if (ann->name && startsUpper(ann->name) && !ann->targs.len && !macroLookup(&child,ann->name)) {
                Type *inferred = macroHint(s,actual);
                if (inferred && macroConcrete(inferred)) {
                    macroBind(&child,ann->name,ann->name,NULL)->typeArg = inferred;
                    ann = inferred;
                }
            }
            if (!macroConcrete(ann)) ann = NULL;
            Stmt *binding = stmtVarNew(a, local, ann, actual, param->receives || (ann && ann->mut), actual->line);
            binding->macroInput = !param->receives && !actual->prefix;
            binding->span = actual->span;
            macroAppend(init, binding);
            macroBind(&child, param->name, local, NULL)->hint = ann;
            if (!ann && param->type->name && f->ret && f->ret->name && !strcmp(param->type->name,f->ret->name))
                resultBinding = local;
        }
    }
    Stmt *body = astExpandStmt(&expansion, f->body);
    if (p->failed || p->parser.ctx->hasError) return false;
    Vec *items = &body->u.block.stmts;
    Expr *tail = NULL;
    if (items->len) {
        Stmt *last = *(Stmt **)vecAt(items, items->len-1);
        if (last->kind == ST_RETURN) {
            tail = last->u.ret.value;
            items->len--;
        }
    }
    if (!tail && !macroVoid(f->ret)) return macroError(s, e, "missing macro procedure result");
    if (!macroBlock(&child, body) || (tail && !macroExpr(&child, tail))) return false;
    for (size_t i = 0; i < items->len; ++i) macroAppend(init, *(Stmt **)vecAt(items,i));
    if ((upstream && !upstream->used) || (continuation && !continuation->used))
        return macroError(s,e,"a pipeline operation must expand its traversal and continuation once");
    if (tail && macroVoid(f->ret)) return macroError(s, e, "unexpected value in void macro procedure");
    if (tail) macroRequire(s,tail,astExpandType(&expansion,f->ret),resultBinding,NULL);
    return macroResult(s, e, init, tail);
}

static bool macroExpr(void *context, Expr *e) {
    MacroScope *s = context;
    MacroPass *p = s->pass;
    if (s->depth > 384 || (s->depth && !p->budget))
        return macroError(s, e, "macro expansion limit exceeded");
    if (s->depth) --p->budget;
    if (e->kind == EX_MATCH)
        return macroMatch(s, e->u.match_.scrutinee, &e->u.match_.arms);
    if (s->templateBody && e->kind == EX_TRY)
        return macroError(s, e, "propagation requires a caller fragment or ordinary function");
    if (e->macroLiteral) return macroError(s, e, "a macro literal cannot escape its static argument position");
    if (e->kind == EX_IDENT) {
        if (s->unrolled && (!strcmp(e->u.ident.name,"__extc_break") ||
                            !strcmp(e->u.ident.name,"__extc_continue")))
            return macroError(s,e,"a statically expanded loop has no runtime jump target");
        if (e->pipeUse && !strcmp(e->u.ident.name,"__extc_dot")) {
            if (!s->slots) return macroError(s,e,"no element is available for this argument");
            size_t n = s->slots->len;
            size_t slot = n == 1 || !e->pipeSlot ? n : e->pipeSlot;
            if (slot > n) return macroError(s,e,arenaPrintf(p->parser.arena,
                "%s has only %zu parameters",s->operation,n));
            e->u.ident.name = (*(Param **)vecAt(s->slots,slot-1))->name;
            if (n > 1) e->pipeSlot = 0;
        }
        MacroName *b = macroLookup(s, e->u.ident.name);
        if (b && b->constant) {
            *e = *astExpandExpr(&(AstExpansion){.arena=p->parser.arena},b->constant);
            return true;
        }
        if (b && b->arg) return macroError(s, e, "a macro parameter cannot be used as a runtime value");
        if (b) {
            /* A type forwarded to an ordinary comptime parameter appears
             * as an expression here, outside macroMapType's type walk. */
            if (b->typeArg && !e->typeArg) e->typeArg = b->typeArg;
            e->u.ident.name = b->local;
            e->pipeUse |= b->readonly;
        } else if (s->definitionNames) e->macroFree = true;
        return true;
    }
    if (e->kind == EX_METHOD && p->methods.len) {
        bool fragment = false;
        for (size_t i = 0; i < e->u.method.args.len; ++i) {
            Expr *v = *(Expr **)vecAt(&e->u.method.args,i);
            MacroName *b = v->kind == EX_IDENT ? macroLookup(s,v->u.ident.name) : NULL;
            if (v->macroLiteral || (b && b->arg)) fragment = true;
        }
        if (fragment) {
            Type *t = macroHint(s,e->u.method.recv);
            if (t && t->kind == TY_REF) t = t->inner;
            FuncDef *target = NULL;
            for (size_t i = 0; i < p->methods.len; ++i) {
                FuncDef *f = *(FuncDef **)vecAt(&p->methods,i);
                if (strcmp(f->name,e->u.method.name)) continue;
                Type *self = (*(Param **)vecAt(&f->params,0))->type;
                if (self->kind == TY_REF) self = self->inner;
                if (t && t->name && self->name && strcmp(t->name,self->name)) continue;
                if (target) return macroError(s,e,"ambiguous macro method, annotate the receiver");
                target = f;
            }
            if (target) return macroCall(s,e,target);
        }
    }
    if (e->kind == EX_GENCALL || (e->kind == EX_CALL && e->u.call.callee->kind == EX_IDENT)) {
        const char *name = e->kind == EX_GENCALL ? e->u.gencall.name : e->u.call.callee->u.ident.name;
        MacroName *b = macroLookup(s, name);
        if (b && b->arg && e->kind == EX_CALL) return macroInvoke(s, e, b->arg);
        for (size_t i = 0; !b && i < p->functions.len; ++i) {
            FuncDef *f = *(FuncDef **)vecAt(&p->functions, i);
            if (!strcmp(f->name, name)) return macroCall(s, e, f);
        }
    }
    MacroScope child = *s;
    if (e->kind == EX_BLOCK) {
        if (!macroBlock(&child, e->u.block_.body)) return false;
        Expr *tail = e->u.block_.tail;
        if (e->pipeStage && tail && tail->kind == EX_CALL && tail->flowChain)
            return macroChain(&child,e);
        return !tail || macroExpr(&child,tail);
    }
    if (e->kind == EX_LAMBDA) {
        child.templateBody = false;
        child.unrolled = false;
        ++child.closures;
        /* astExpandExpr shares the capture vector with its template. Rebuild
         * it before renaming explicit modes such as [mut ref local]. */
        if (s->depth && e->u.lambda.captures.len) {
            Vec caps = e->u.lambda.captures;
            vecInit(&e->u.lambda.captures,p->parser.arena,sizeof(LamCap *));
            for (size_t i = 0; i < caps.len; ++i) {
                LamCap *cap = arenaAlloc(p->parser.arena,sizeof *cap);
                *cap = **(LamCap **)vecAt(&caps,i);
                MacroName *b = macroLookup(s,cap->name);
                if (!b && s->definitionNames)
                    return macroError(s,e,"a template closure cannot capture a caller local");
                if (b && (b->arg || b->readonly || b->constant))
                    return macroError(s,e,"a static parameter cannot be explicitly captured");
                if (b) cap->name = b->local;
                *(LamCap **)vecPush(&e->u.lambda.captures) = cap;
            }
        }
        for (size_t i = 0; i < e->u.lambda.params.len; ++i) {
            Param *param = *(Param **)vecAt(&e->u.lambda.params, i);
            macroBind(&child, param->name, param->name, NULL);
        }
    }
    return astWalkExprChildren(e, &(AstVisit){macroExpr, macroStmt, &child});
}

/** Expand on a private, selected tree. The definition table, gensym
 * sequence and work limit are shared by all instances of the module. */
bool expandBodyMacros(MacroPass *p, FuncDef *f, bool preview) {
    /* A signature query does not emit an instance. It observes the same
     * remaining work limit without consuming gensyms, budget or editor facts. */
    MacroPass local;
    if (preview) {
        local = *p;
        local.preview = true;
        p = &local;
    }
    MacroScope scope = {.pass=p, .lexical=f->ctx, .module=f->modName};
    /* Type selectors must be free of calls before the checker validates
     * their restricted syntax. Their formals still hide global names. */
    if (f->typeProcedure) for (size_t k = 0; k < f->typeParams.len; ++k) {
        const char *name = *(const char **)vecAt(&f->typeParams,k);
        macroBind(&scope,name,name,NULL);
    }
    for (size_t k = 0; k < f->params.len; ++k) {
        Param *param = *(Param **)vecAt(&f->params, k);
        macroBind(&scope, param->name, param->name, NULL)->hint = param->type;
    }
    return macroStmt(&scope, f->body);
}

static bool macroFunctions(MacroPass *p, Vec *functions) {
    for (size_t i = 0; i < functions->len; ++i) {
        FuncDef *f = *(FuncDef **)vecAt(functions, i);
        if (!f->body) continue;
        /* The erased formals and iteration cursors only have an identity
         * after selection. Folding by spelling here could take the value of
         * an unrelated global of the same name, even in a discarded arm. */
        if (f->stagedBody && !f->typeProcedure) f->pendingMacros = p;
        else if (!expandBodyMacros(p, f, false)) return false;
    }
    return true;
}

static void macroExtract(MacroPass *p, Vec *funcs, Vec *out, bool methods) {
    size_t keep = 0;
    for (size_t i = 0; i < funcs->len; ++i) {
        FuncDef *f = *(FuncDef **)vecAt(funcs,i);
        bool fragment = false;
        for (size_t j = 0; j < f->params.len; ++j)
            if (macroShape(p, (*(Param **)vecAt(&f->params,j))->type)) fragment = true;
        if (fragment) {
            if (methods && !funcIsMethod(f))
                ctxError(p->parser.ctx,f->line,0,NULL,"a macro method requires self");
            for (size_t k = 0; k < f->params.len; ++k) {
                Expr *d = (*(Param **)vecAt(&f->params,k))->dflt;
                if (!d) continue;
                while (d->kind == EX_UN || d->kind == EX_CONV)
                    d = d->kind == EX_UN ? d->u.un.operand : d->u.conv.operand;
                if (d->kind != EX_INT && d->kind != EX_BOOL && d->kind != EX_FLOAT && d->kind != EX_STR)
                    ctxError(p->parser.ctx,d->line,0,NULL,"a macro default must be a constant literal");
            }
            if (p->parser.ctx->editor)
                *(MacroFact *)vecPush(&p->parser.mod->macroFacts) = (MacroFact){.procedure=f};
            *(FuncDef **)vecPush(out) = f;
        }
        else *(FuncDef **)vecAt(funcs,keep++) = f;
    }
    funcs->len = keep;
}

bool expandMacros(Ctx *ctx, Arena *arena, Module *m,
                  void (*copyName)(const Expr *, Expr *)) {
    MacroPass *pass = arenaAlloc(arena, sizeof *pass);
    *pass = (MacroPass){.parser={.ctx=ctx,.arena=arena,.mod=m}, .budget=65536, .copyName=copyName};
    vecInit(&pass->functions, arena, sizeof(FuncDef *));
    vecInit(&pass->aliases, arena, sizeof(TypeDef *));
    size_t keep = 0;
    for (size_t i = 0; i < m->types.len; ++i) {
        TypeDef *d = *(TypeDef **)vecAt(&m->types,i);
        if (d->aliasTarget && d->aliasTarget->macroSignature)
            *(TypeDef **)vecPush(&pass->aliases) = d;
        else *(TypeDef **)vecAt(&m->types,keep++) = d;
    }
    m->types.len = keep;
    vecInit(&pass->methods,arena,sizeof(FuncDef *));
    macroExtract(pass,&m->funcs,&pass->functions,false);
    for (size_t i = 0; i < m->structs.len; ++i)
        macroExtract(pass,&(*(StructDef **)vecAt(&m->structs,i))->methods,&pass->methods,true);
    for (size_t i = 0; i < m->impls.len; ++i)
        macroExtract(pass,&(*(ImplDef **)vecAt(&m->impls,i))->methods,&pass->methods,true);
    if (ctx->hasError) return false;
    m->pendingBodies = pass;
    for (size_t i = 0; i < m->globals.len; ++i) {
        GlobalDef *g = *(GlobalDef **)vecAt(&m->globals,i);
        MacroScope scope = {.pass=pass,.lexical=g->ctx, .module=g->modName};
        if (g->init && !macroExpr(&scope, g->init)) return false;
    }
    return !ctx->hasError;
}

/** The type table has now replaced closed field and variant counts in
 * module constants, including qualified imports. No host code has run. */
bool expandModuleMacros(Module *m) {
    MacroPass *pass = m->pendingBodies;
    if (!pass) return true;
    m->pendingBodies = NULL;
    if (!macroFunctions(pass, &m->funcs)) return false;
    for (size_t i = 0; i < m->structs.len; ++i)
        if (!macroFunctions(pass, &(*(StructDef **)vecAt(&m->structs,i))->methods)) return false;
    for (size_t i = 0; i < m->impls.len; ++i)
        if (!macroFunctions(pass, &(*(ImplDef **)vecAt(&m->impls,i))->methods)) return false;
    return !pass->failed;
}
