/** Optional observation of decisions made by the checker. No name lookup or
 * instantiation here. Use lexical declaration spans even for monomorphized code. */
#include "check_internal.h"
#include "semantic.h"
#include "plan.h"
#include <string.h>

/** @brief Recover the local spelling from a qualified or rewritten name. */
static const char *leaf(const char *name) {
    if (!name) return "";
    const char *base = name;
    for (const char *p=name; *p; ++p) if (*p=='$' || *p==':') base=p+1;
    return base;
}

/** @brief Expression closures bind $n at its first occurrence. The dollar
 * here belongs to the source token, not to a module qualifier. */
static bool numbered(const char *name) {
    return name && name[0]=='$' && name[1]>='1' && name[1]<='9';
}

/** @brief A closure keeps its source signature in every tuple slot.
 * Use one buffer for the whole product, including nested projections. */
static void displayInto(Buf *out, Type *t) {
    if (!t) { bufPutc(out,'?'); return; }
    const char *sig=t->sdef ? anLamSig(t->sdef) : NULL;
    if (sig) { bufPuts(out,sig); return; }
    if (t->macroSignature) {
        bufPuts(out,"macro(");
        for (size_t i=0; i<t->params.len; ++i) {
            if (i) bufPuts(out,", ");
            displayInto(out,*(Type **)vecAt(&t->params,i));
        }
        bufPutc(out,')');
        if (t->ret && !(t->ret->name && !strcmp(t->ret->name,"void"))) {
            bufPuts(out," -> ");
            displayInto(out,t->ret);
        }
        return;
    }
    if (t->kind==TY_REF && t->inner && t->inner->kind==TY_UNRESOLVED) {
        if (t->nullable) bufPutc(out,'?');
        bufPuts(out,t->mut?"mut ref ":"ref ");
        displayInto(out,t->inner);
        return;
    }
    if (t->kind==TY_UNRESOLVED && t->targs.len && !t->tupleSyntax) {
        bufPrintf(out,"%s<",leaf(t->name));
        for (size_t i=0; i<t->targs.len; ++i) {
            if (i) bufPuts(out,", ");
            displayInto(out,*(Type **)vecAt(&t->targs,i));
        }
        bufPutc(out,'>');
        return;
    }
    if (!ttIsTuple(t)) { ttRender(t,out); return; }
    bufPutc(out,'(');
    for (size_t i=0; i<t->targs.len; ++i) {
        if (i) bufPuts(out,", ");
        displayInto(out,*(Type **)vecAt(&t->targs,i));
    }
    if (t->targs.len==1) bufPutc(out,',');
    bufPutc(out,')');
}

/** @brief Render a type into request-local storage. */
static const char *display(Ctx *c, Type *t) {
    Buf b;
    bufInit(&b,c->arena);
    displayInto(&b,t);
    return bufCstr(&b);
}

/** @brief Render the selected function and its resolved parameters. */
static const char *signature(Ctx *c, FuncDef *f, const char *name) {
    Buf b;
    bufInit(&b,c->arena);
    bufPrintf(&b,"fn %s",name);
    if (f->typeParams.len) {
        bufPutc(&b,'<');
        for (size_t i=0; i<f->typeParams.len; ++i)
            bufPrintf(&b,"%s%s",i?", ":"",*(const char **)vecAt(&f->typeParams,i));
        bufPutc(&b,'>');
    }
    bufPutc(&b,'(');
    for (size_t i=0; i<f->params.len; ++i) {
        Param *p=*(Param **)vecAt(&f->params,i);
        bufPrintf(&b,"%s%s%s: %s",i?", ":"",p->receives?"take ":"",p->name,display(c,p->type));
    }
    bufPrintf(&b,") -> %s",f->ret?display(c,f->ret):"void");
    return bufCstr(&b);
}

/** @brief Skip generated sites and unbound names. */
static void fact(Ctx *c, ExtcFact f) {
    if (!f.site.path) return;
    if (f.flags & EC_DECL) f.definition=f.site;
    if (f.definition.path) c->editor->emit(c->editor->user,&f);
}

/** @brief Record a source declaration with its owning type and visibility. */
static void decl(Ctx *c, ExtcKind kind, SourceSpan span, const char *name,
                 const char *detail, const char *owner, unsigned flags) {
    name=leaf(name);
    fact(c,(ExtcFact){.kind=kind,.site=editorLocation(c,span,name),.name=name,.detail=detail,
                      .flags=EC_DECL|flags,.owner=owner});
}

/** @brief Publish a source function once, skipping instantiated copies. */
static void function(FuncDef *f, const char *owner) {
    if (!f || !f->ctx || !f->ctx->editor || planTemplate(f)) return;
    const char *name=leaf(f->name);
    decl(f->ctx,owner?EC_METHOD:EC_FUNCTION,f->nameSpan,name,signature(f->ctx,f,name),
         owner,f->isPrivate?EC_PRIVATE:0);
}

/** @brief Report the source signature and argument positions before erasure.
 * There is no callable runtime symbol for these procedures. */
static void editorMacro(MacroFact *entry) {
    FuncDef *f=entry->procedure;
    Ctx *c=entry->caller;
    if (!f->ctx || !f->ctx->editor) return;
    const char *name=leaf(f->name);
    ExtcLocation def=editorLocation(f->ctx,f->nameSpan,name);
    ExtcLocation at=c ? editorLocation(c,entry->token,name) : def;
    if (!at.path || !def.path) return;
    Buf b;
    bufInit(&b,f->ctx->arena);
    bufPrintf(&b,"fn %s",name);
    size_t types=f->typeParams.len-f->buildParams.len;
    for (size_t i=0; i<types; ++i)
        bufPrintf(&b,"%s%s",i?", ":"<",*(const char **)vecAt(&f->typeParams,i));
    if (types) bufPutc(&b,'>');
    bufPutc(&b,'(');
    size_t offset=funcIsMethod(f) ? 1 : 0;
    size_t erased=0;
    for (size_t i=0; i<f->params.len+f->buildParams.len; ++i) {
        CtParam *ct=erased<f->buildParams.len ? vecAt(&f->buildParams,erased) : NULL;
        const char *label, *type;
        if (i) bufPuts(&b,", ");
        if (ct && ct->position==i) {
            ++erased;
            bufPuts(&b,"comptime ");
            label=*(const char **)vecAt(&f->typeParams,ct->formalIndex);
            type=ct->kind==CT_I64?"i64":ct->kind==CT_BOOL?"bool":ct->kind==CT_BYTES?"slice<u8>":"type";
        } else {
            Param *p=*(Param **)vecAt(&f->params,i-erased);
            if (p->receives) bufPuts(&b,"take ");
            label=p->name;
            type=display(f->ctx,p->type);
        }
        bufPrintf(&b,"%s: %s",label,type);
        if (!c || !entry->actuals || i<offset || strcmp(c->path,c->editor->entry)) continue;
        SourceSpan span=entry->actuals[i];
        ExtcLocation loc={.path=c->path};
        if (span.begin>=at.end && span.end>span.begin && span.end<=entry->invocation.end)
            loc=editorExtent(c,span);
        fact(c,(ExtcFact){.kind=EC_ARGUMENT,.site=loc,.definition=at,
             .name=label,.detail=type,.from=(uint32_t)(i-offset)});
    }
    bufPrintf(&b,") -> %s",f->ret?display(f->ctx,f->ret):"void");
    if (c) fact(c,(ExtcFact){.kind=EC_CALL,.site=at,.name=name,.definition=def,
        .detail=bufCstr(&b),.from=entry->invocation.begin,.until=entry->invocation.end});
    else decl(f->ctx,offset?EC_METHOD:EC_FUNCTION,f->nameSpan,name,bufCstr(&b),
              f->owner?f->owner->name:NULL,f->isPrivate?EC_PRIVATE:0);
}

/** @brief Expose callable prelude methods as metadata. The embedded
 * prelude is not an editable file, and the descriptor's len field is
 * deliberately absent from the candidate list. */
static void viewMethods(Ctx *c, StructDef *s) {
    ExtcLocation site={.path=PRELUDE_PATH};
    for (size_t k=0; k<s->methods.len; ++k) {
        FuncDef *f=*(FuncDef **)vecAt(&s->methods,k);
        if (!f || (f->ctx && f->ctx->editor) || !funcIsMethod(f) || f->isPrivate ||
            isOverloadableOp(f->name)) continue;
        fact(c,(ExtcFact){.kind=EC_METHOD,.site=site,.owner=s->name,.name=f->name,
            .detail=signature(c,f,f->name),.flags=EC_DECL|EC_GENERATED});
        if (!strcmp(f->name,"len"))
            fact(c,(ExtcFact){.kind=EC_METHOD,.site=site,.owner="[]",.name=f->name,
                .detail="fn len(self: ref [N]T) -> i64",.flags=EC_DECL|EC_GENERATED});
    }
}

/** @brief Collect the declared surface of a loaded module. */
void editorDeclarations(Ctx *entry, Module *m) {
    for (size_t i=0; i<m->macroFacts.len; ++i) editorMacro(vecAt(&m->macroFacts,i));
    for (size_t i=0; i<m->funcs.len; ++i) {
        FuncDef *f=*(FuncDef **)vecAt(&m->funcs,i);
        if (f && !funcIsMethod(f)) function(f,NULL);
    }
    for (size_t i=0; i<m->structs.len; ++i) {
        StructDef *s=*(StructDef **)vecAt(&m->structs,i);
        if (!s) continue;
        // An impl holder or a derived representation has callable methods
        // but must never expose its synthetic fields as source declarations.
        if (s->reserved && !strcmp(s->name,"slice")) viewMethods(entry,s);
        bool record=s->ctx && s->ctx->editor && !s->derived;
        if (record) {
            decl(s->ctx,EC_STRUCT,s->nameSpan,s->name,"struct",s->name,s->isPrivate?EC_PRIVATE:0);
            for (size_t k=0; k<s->fields.len; ++k) {
                FieldDef *d=*(FieldDef **)vecAt(&s->fields,k);
                decl(s->ctx,EC_FIELD,d->nameSpan,d->name,display(s->ctx,d->type),
                     s->name,d->isPrivate?EC_PRIVATE:0);
            }
        }
        for (size_t k=0; k<s->methods.len; ++k) {
            FuncDef *f=*(FuncDef **)vecAt(&s->methods,k);
            if (record || funcIsMethod(f)) function(f,s->name);
        }
    }
    for (size_t i=0; i<m->types.len; ++i) {
        TypeDef *t=*(TypeDef **)vecAt(&m->types,i);
        if (!t || !t->ctx || !t->ctx->editor) continue;
        decl(t->ctx,EC_TYPE,t->nameSpan,t->name,
             t->aliasTarget?"alias":t->sealed?"sealed":t->scalarName?t->scalarName:"type",
             t->name,t->isPrivate?EC_PRIVATE:0);
    }
    for (size_t i=0; i<m->globals.len; ++i) {
        GlobalDef *g=*(GlobalDef **)vecAt(&m->globals,i);
        if (!g || !g->ctx || !g->ctx->editor) continue;
        decl(g->ctx,EC_GLOBAL,g->nameSpan,g->name,display(g->ctx,g->ann?g->ann:g->init?g->init->type:NULL),
             NULL,(g->isPrivate?EC_PRIVATE:0)|(g->mut?EC_MUT:0));
    }
}

/** @brief Attach a declaration to a symbol before its uses are checked. */
void editorBinding(Ctx *c, Sym *s, SourceSpan span, ExtcKind kind, Expr *init, Stmt *body) {
    if (!s) return;
    if (body && body->pipeInput) {
        /* The operator introduces an input, but never a completable, renameable
         * local. Use its exact source location to distinguish nested stages. */
        if (ttIsError(s->type)) return;
        s->editorSpan=span;
        fact(c,(ExtcFact){.kind=EC_USE,.site=editorLocation(c,span,"|>"),
            .name="|>",.detail=display(c,s->type),.flags=EC_DECL});
        return;
    }
    ExtcLocation at=editorLocation(c,span,s->name);
    if (!at.path) return;
    s->editorSpan=span;
    if (kind==EC_PARAM && numbered(s->name)) {
        fact(c,(ExtcFact){.kind=EC_USE,.site=at,.name=s->name,
            .detail=display(c,s->type),.flags=EC_DECL});
        return;
    }
    SourceSpan scope=body?body->editorScope:(SourceSpan){0};
    uint32_t start=init && init->span.end?init->span.end:span.end;
    if (scope.begin>start) start=scope.begin;
    fact(c,(ExtcFact){.kind=kind,.site=at,.name=s->name,.detail=display(c,s->type),
        .flags=EC_DECL|(s->mut?EC_MUT:0)|(s->aliasLine?EC_ALIAS:0),
        .from=start,.until=scope.end?scope.end:start});
}

/** @brief Connect a field selection or initializer label to its declaration. */
static void field(Ctx *c, SourceSpan span, StructDef *s, FieldDef *d, Type *t) {
    if (!s || !d) return;
    fact(c,(ExtcFact){.kind=EC_USE,.site=editorLocation(c,span,d->name),
        .definition=editorLocation(s->ctx,d->nameSpan,d->name),.name=d->name,
        .detail=display(c,t),.owner=s->name});
}

/** @brief Export checked uses and receiver types while bindings are live. */
void editorExpression(Ctx *c, Expr *e) {
    if (!e->span.end) return;
    if (e->pipeUse) {
        /* A checked $n may have become a field selection. Keep the original
         * token as the use site and the selected type as its hover. Implicit
         * arguments have a |> span and cannot pass the spelling check. */
        if (e->pipeSpread || ttIsError(e->type)) return;
        Expr *base=e->kind==EX_FIELD ? e->u.field.obj : e;
        Sym *s=identBindOf(base);
        if (!s) return;
        const char *name=e->pipeSlot ? arenaPrintf(c->arena,"$%zu",e->pipeSlot) : "$";
        fact(c,(ExtcFact){.kind=EC_USE,.site=editorLocation(c,e->focus,name),.name=name,
            .definition=editorLocation(c,s->editorSpan,"|>"),.detail=display(c,e->type)});
        return;
    }
    if (e->tupleProjection || e->tupleLiteral) return;
    /* Keep a checked receiver even when the member itself is unfinished. */
    Expr *recv=e->kind==EX_FIELD?e->u.field.obj:e->kind==EX_METHOD?e->u.method.recv:NULL;
    // checkLength takes a synthetic whole-array view. Complete the
    // original receiver, so a.len() and the unfinished a. agree.
    if (recv && recv->kind==EX_SLICE && !recv->span.end && e->kind==EX_FIELD &&
        !strcmp(e->u.field.name,"len")) recv=recv->u.slice.obj;
    if (recv && recv->type && e->focus.end && !ttIsError(recv->type)) {
        Type *base=ttBase(recv->type);
        StructDef *s=structOf(base);
        StructDef *exact=methodHolder(base);
        ExtcFact r={.kind=EC_RECEIVER,
            .site={.path=c->path,.begin=e->focus.begin,.end=e->focus.end}};
        if (base && base->kind==TY_ARRAY) {
            r.owner="[]";
            r.definition.path=PRELUDE_PATH;
        } else if (s) {
            r.owner=s->name;
            if (exact && exact!=s) r.detail=exact->name;
            if (ttIsViewType(base)) r.definition.path=PRELUDE_PATH;
            else r.definition=editorLocation(s->ctx,s->derived?s->derived->nameSpan:s->nameSpan,leaf(s->name));
        }
        if (r.definition.path) c->editor->emit(c->editor->user,&r);
    }
    if (ttIsError(e->type)) return;
    if (e->kind==EX_IDENT && identBindOf(e)) {
        Sym *s=identBindOf(e);
        GlobalDef *g=s->moduleSlot;
        bool parameter=numbered(s->name);
        if (parameter && s->editorSpan.begin==e->span.begin) return;
        const char *name=parameter ? s->name : leaf(s->name);
        fact(c,(ExtcFact){.kind=EC_USE,.site=editorLocation(c,e->span,name),.name=name,
            .definition=editorLocation(g?g->ctx:c,g?g->nameSpan:s->editorSpan,name),
            .detail=display(c,e->type)});
    } else if (e->kind==EX_FIELD) {
        Expr *obj=e->u.field.obj;
        if (obj && obj->type) field(c,e->focus,structOf(ttBase(obj->type)),planField(e),e->type);
    } else if (e->kind==EX_STRUCTLIT) {
        StructDef *s=structOf(ttBase(e->type));
        if (!s || s->derived) return;
        const char *name=leaf(s->name);
        fact(c,(ExtcFact){.kind=EC_USE,.site=editorLocation(c,e->focus,name),.name=name,
            .definition=editorLocation(s->ctx,s->nameSpan,name),.detail=display(c,e->type)});
        for (size_t i=0; i<e->u.lit.inits.len; ++i) {
            FieldInit *fi=*(FieldInit **)vecAt(&e->u.lit.inits,i);
            FieldDef *d=findField(s,fi->name);
            if (d && fi->nameSpan.end) field(c,fi->nameSpan,s,d,d->type);
        }
    } else if (exprIsCallKind(e) || e->kind==EX_IDENT) {
        editorCallee(c,e,planCallee(e));
    }
}

/** @brief Associate a selected call and its argument spans with the source template. */
void editorCallee(Ctx *c, Expr *e, FuncDef *f) {
    if (!f) return;
    FuncDef *origin=planTemplate(f);
    if (!origin) origin=f;
    const char *name=leaf(origin->name);
    SourceSpan span=e->kind==EX_IDENT?e->span:e->focus;
    ExtcLocation at=editorLocation(c,span,name);
    ExtcLocation def=editorLocation(origin->ctx,origin->nameSpan,name);
    if (!at.path || !def.path) return;
    fact(c,(ExtcFact){.kind=e->kind==EX_IDENT?EC_USE:EC_CALL,
        .site=at,.name=name,.definition=def,
        .detail=signature(c,f,name),.from=e->span.begin,.until=e->span.end});
    if (strcmp(c->path,c->editor->entry)) return;
    Vec *args;
    switch (e->kind) {
        case EX_CALL:   args=&e->u.call.args; break;
        case EX_METHOD: args=&e->u.method.args; break;
        case EX_ASSOC:  args=&e->u.assoc.args; break;
        default: return;
    }
    size_t offset = e->kind == EX_METHOD;
    for (size_t k=offset; k<f->params.len; ++k) {
        size_t j=k-offset;
        Expr *arg=j<args->len ? *(Expr **)vecAt(args,j) : NULL;
        ExtcLocation argSite={.path=c->path};
        if (arg && arg->span.begin>=at.end && arg->span.end<=e->span.end && arg->span.end>arg->span.begin)
            argSite=editorExtent(c,arg->span);
        Param *param=*(Param **)vecAt(&f->params,k);
        fact(c,(ExtcFact){.kind=EC_ARGUMENT,.site=argSite,.definition=at,
            .name=param->name,.detail=display(c,param->type),.from=(uint32_t)j});
    }
}
