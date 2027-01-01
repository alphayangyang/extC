/** @file semantic_image.c
 * @brief Explicit field codec for open definitions. Never copy a struct's
 * representation, checker side tables, source paths or producer addresses.
 * Read and write follow the same grammar. Local contexts, lexical owners
 * and signature projections are rebound at import. */
#include "semantic_image.h"
#include "sha256.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

typedef struct {
    Ctx *ctx;
    Buf *out;
    const unsigned char *p, *end;
    FuncDef *fn;
    size_t depth, *buckets;
    Vec objects;
    Arena *scratch;
    bool bad;
} Image;

/** @brief Encode unsigned values as base-128 groups. */
static uint64_t number(Image *s, uint64_t v) {
    if (s->out) {
        while (v >= 128) {
            bufPutc(s->out, (char)(128 | (v & 127)));
            v >>= 7;
        }
        bufPutc(s->out, (char)v);
    } else {
        v = 0;
        for (unsigned shift = 0; shift <= 63 && s->p < s->end; shift += 7) {
            unsigned b = *s->p++;
            if (shift == 63 && b > 1) break;
            v |= (uint64_t)(b & 127) << shift;
            if (b < 128) return v;
        }
        s->bad = true;
    }
    return v;
}

/** @brief Keep null strings distinct from empty spellings. */
static void spelling(Image *s, const char **p) {
    if (s->out) {
        size_t n = *p ? strlen(*p) + 1 : 0;
        number(s,n);
        if (n) bufPutn(s->out,*p,n);
    } else {
        uint64_t n = number(s,0);
        if (!n) return;
        if (n > (size_t)(s->end-s->p) || s->p[n-1] || memchr(s->p,0,n-1)) {
            s->bad = true;
            return;
        }
        *p = (const char *)s->p;
        s->p += n;
    }
}

/** @brief A zero-sized vector is uninitialized. Preserve initialized empty lists. */
static size_t list(Image *s, Vec *v, size_t size) {
    uint64_t n = number(s, v->elemSize ? v->len+1 : 0);
    if (!n) return 0;
    if (n > 1048577 || (s->out && v->elemSize != size) ||
        (!s->out && n-1 > (size_t)(s->end-s->p))) {
        s->bad = true;
        return 0;
    }
    if (!s->out) {
        vecInit(v,s->ctx->arena,size);
        if (n > 1) {
            v->data = arenaAllocZero(v->arena,(n-1)*size);
            v->len = v->cap = n-1;
        }
    }
    return n-1;
}

#define NUM(x) do { uint64_t value_ = number(s,(uint64_t)(x)); if (!s->out) (x) = value_; } while (0)
#define N(x) NUM(p->x)
#define S(x) spelling(s,&p->x)
#define SP(x) do { N(x.begin); N(x.end); } while (0)
#define LINK(x,T) image##T(s,&p->x)
#define EACH(x,T) for (size_t j=0, count_=list(s,&p->x,sizeof(T)); j<count_ && !s->bad; ++j)
#define STRINGS(x) EACH(x,const char *) spelling(s,vecAt(&p->x,j))
#define MANY(x,T) EACH(x,T *) image##T(s,vecAt(&p->x,j))
#define CONTEXT(x) do { if (number(s,p->x != NULL) && !s->out) p->x = s->ctx; } while (0)
#define PATH(x) do { if (number(s,p->x != NULL) && !s->out) p->x = s->ctx->path; } while (0)
typedef struct {
    void *address;
    const char *tag;
    size_t chain;
    bool done;
} Object;

/** @brief Preserve shared syntax (in particular the loop step also present
 * in the block). Back-references may only name a finished, same-kind node. */
static void *object(Image *s, void *ptr, const char *tag, size_t size, size_t *id) {
    if (s->bad) return NULL;
    if (!s->objects.elemSize) {
        vecInit(&s->objects,s->scratch ? s->scratch : s->ctx->arena,sizeof(Object));
        if (s->out) s->buckets=arenaAllocZero(s->ctx->arena,4096*sizeof(size_t));
    }
    size_t slot=((uintptr_t)ptr >> 4) & 4095;
    if (s->out && ptr) {
        for (size_t i=s->buckets[slot]; i;) {
            Object *o=vecAt(&s->objects,i-1);
            if (o->address == ptr && !strcmp(o->tag,tag)) {
                if (!o->done) s->bad=true;
                number(s,i+1);
                return NULL;
            }
            i=o->chain;
        }
    }
    uint64_t code=number(s,ptr!=NULL);
    if (!code) return NULL;
    if (code>1) {
        if (code-2 >= s->objects.len) { s->bad=true; return NULL; }
        Object *o=vecAt(&s->objects,code-2);
        if (!o->done || strcmp(o->tag,tag)) { s->bad=true; return NULL; }
        return o->address;
    }
    if (++s->depth > 512 || s->objects.len >= 1048576) { s->bad=true; return NULL; }
    if (!s->out) ptr=arenaAllocZero(s->ctx->arena,size);
    Object *o=vecPush(&s->objects);
    *id=s->objects.len;
    *o=(Object){ptr,tag,s->out?s->buckets[slot]:0,false};
    if (s->out) s->buckets[slot]=*id;
    return ptr;
}

#define NODE(T) static void image##T(Image *s, T **ptr) { \
    size_t nodeId=0; \
    T *p = object(s,*ptr,#T,sizeof(T),&nodeId); \
    if (!s->out) *ptr=p; \
    if (!nodeId) return;
#define END_NODE ((Object *)vecAt(&s->objects,nodeId-1))->done=true; --s->depth; }

static void imageExpr(Image *, Expr **);
static void imageStmt(Image *, Stmt **);
static void imageType(Image *, Type **);
static void imageFuncDef(Image *, FuncDef **);

NODE(ArrayBound)
    LINK(expr,Expr); CONTEXT(ctx);
END_NODE

NODE(TypeRecipe)
    N(sum); N(line);
    EACH(members,RecipeMember) {
        RecipeMember *r=vecAt(&p->members,j);
        spelling(s,&r->name); NUM(r->line); NUM(r->span.begin); NUM(r->span.end);
        NUM(r->first); NUM(r->arity); NUM(r->spread);
    }
END_NODE

NODE(Type)
    N(kind); N(applicationLine); S(projection); S(name);
    LINK(inner,Type); N(nullable); N(mut); N(macroSignature); N(optionalSyntax);
    N(spreadTypes); N(tupleSyntax); N(tpIndex); MANY(targs,Type);
    if (p->kind == TY_VALUE) {
        if (p->staticBytes) s->bad = true;
        N(number);
    } else {
        S(param);
        if (p->kind == TY_ARRAY) { LINK(bound,ArrayBound); }
        else if (p->projection && number(s,p->projectionOwner != NULL)) {
            if (!s->fn || (s->out && p->projectionOwner != s->fn)) s->bad=true;
            if (!s->out) p->projectionOwner=s->fn;
        } else if (p->kind == TY_UNRESOLVED && p->name && !strcmp(p->name,"$shape")) {
            LINK(recipe,TypeRecipe);
        } else if (p->valueDomain) s->bad=true;
    }
    N(asize); MANY(params,Type); LINK(ret,Type); SP(nameSpan);
    if (p->sdef || p->edef || p->mholder || p->scalarBase || p->scalarParent ||
        p->forming || p->boundsChecked || p->unaryOps || p->kind >= TY_ERROR) s->bad=true;
END_NODE

NODE(TypeSetExpr)
    LINK(lhs,TypeSetExpr); LINK(rhs,TypeSetExpr); LINK(atom,Type);
    S(capability); N(op); N(line); SP(span);
END_NODE

NODE(TypeBound)
    N(position); LINK(expression,TypeSetExpr); LINK(next,TypeBound);
END_NODE

NODE(CtControl)
    N(operation); S(binding); LINK(sequence,Expr); LINK(end,Expr); MANY(message,Expr);
END_NODE

NODE(Param)
    S(name); S(cname); LINK(type,Type); LINK(dflt,Expr); N(line); N(receives); SP(nameSpan);
END_NODE

NODE(LamCap)
    S(name); N(mode); N(line);
END_NODE

NODE(FieldInit)
    S(name); LINK(value,Expr); SP(nameSpan); N(update);
END_NODE

NODE(MatchArm)
    LINK(generator,CtControl); LINK(generatedOwner,Type); LINK(constant,Expr);
    N(invalidImport); N(variantOnly);
    EACH(patterns,PatternAtom) {
        PatternAtom *a=vecAt(&p->patterns,j);
        imageExpr(s,&a->lo.value); NUM(a->lo.span.begin); NUM(a->lo.span.end); NUM(a->lo.negative);
        imageExpr(s,&a->hi.value); NUM(a->hi.span.begin); NUM(a->hi.span.end); NUM(a->hi.negative);
        spelling(s,&a->variant); NUM(a->inclusive);
    }
    S(variant); N(wildcard); STRINGS(binds); LINK(body,Stmt); N(line); SP(nameSpan);
END_NODE

NODE(Expr)
    S(originModule); SP(span); SP(focus); N(kind); S(argLabel);
    N(flowChain); N(macroFree); N(macroLiteral); N(trailingLambda); N(pipeStage); N(pipeUse);
    N(explicitSpread); N(pipeSpread); N(generatedFields); N(tupleLiteral); N(tupleProjection);
    N(pipeSlot); N(stageValue); N(stageBody); N(projectedMember); N(isSpawn); N(formatPart);
    N(prefix); N(line); LINK(type,Type); LINK(typeArg,Type); LINK(spawnBlock,Stmt); S(dynTrait);
    if (p->argOrder || p->macroChecks || p->fromMethod || p->fromTarget) s->bad=true;
    switch (p->kind) {
    case EX_INT: case EX_WIDE_INT: case EX_FLOAT: {
        uint64_t bits=0;
        if (s->out) memcpy(&bits,&p->u.ival,sizeof bits);
        NUM(bits);
        if (!s->out) memcpy(&p->u.ival,&bits,sizeof bits);
        S(u.digits); break;
    }
    case EX_BOOL: N(u.bval); break;
    case EX_STR: S(u.str.text); break;
    case EX_IDENT: S(u.ident.name); S(u.ident.srcName); break;
    case EX_BIN: S(u.bin.op); LINK(u.bin.left,Expr); LINK(u.bin.right,Expr); break;
    case EX_UN: S(u.un.op); LINK(u.un.operand,Expr); break;
    case EX_SPLICE: LINK(u.splice.control,CtControl); LINK(u.splice.value,Expr); break;
    case EX_CALL: LINK(u.call.callee,Expr); MANY(u.call.args,Expr); break;
    case EX_DYN: LINK(u.dynv.payload,Expr); S(u.dynv.traitName); LINK(u.dynv.payloadType,Type); break;
    case EX_LAMBDA:
        MANY(u.lambda.params,Param); LINK(u.lambda.ret,Type); MANY(u.lambda.captures,LamCap);
        LINK(u.lambda.body,Stmt); S(u.lambda.tname); MANY(u.lambda.inits,FieldInit); break;
    case EX_EXT: LINK(u.ext_.call,Expr); break;
    case EX_METHOD: LINK(u.method.recv,Expr); S(u.method.name); MANY(u.method.args,Expr); SP(u.method.traitSpan); break;
    case EX_FIELD: LINK(u.field.obj,Expr); S(u.field.name); LINK(u.field.representationOf,Type); break;
    case EX_STRUCTLIT: S(u.lit.name); MANY(u.lit.inits,FieldInit); N(u.lit.derived); break;
    case EX_INDEX: LINK(u.index.obj,Expr); LINK(u.index.index,Expr); break;
    case EX_SLICE: LINK(u.slice.obj,Expr); LINK(u.slice.lo,Expr); LINK(u.slice.hi,Expr); break;
    case EX_ARRAYLIT: MANY(u.arraylit.elems,Expr); N(u.arraylit.rest); break;
    case EX_REF: LINK(u.ref.operand,Expr); N(u.ref.implicit); break;
    case EX_DEREF: LINK(u.deref.operand,Expr); break;
    case EX_SIGN: LINK(u.sign.operand,Expr); N(u.sign.vouched); N(u.sign.grouped); N(u.sign.literal); break;
    case EX_COALESCE: LINK(u.coalesce.main,Expr); LINK(u.coalesce.fallback,Expr); break;
    case EX_MATCH: LINK(u.match_.scrutinee,Expr); MANY(u.match_.arms,MatchArm); break;
    case EX_BLOCK: LINK(u.block_.body,Stmt); LINK(u.block_.tail,Expr); break;
    case EX_IF: LINK(u.if_.cond,Expr); LINK(u.if_.thenValue,Expr); LINK(u.if_.elseValue,Expr); break;
    case EX_NEW: S(u.new_.typeName); LINK(u.new_.type,Type); LINK(u.new_.count,Expr); break;
    case EX_CONV: S(u.conv.typeName); LINK(u.conv.type,Type); LINK(u.conv.operand,Expr); break;
    case EX_ASSOC:
        S(u.assoc.typeName); MANY(u.assoc.targs,Type); S(u.assoc.name); MANY(u.assoc.args,Expr);
        N(u.assoc.isCall); S(u.assoc.modPrefix); break;
    case EX_TRY: LINK(u.try_.operand,Expr); break;
    case EX_GENCALL: S(u.gencall.name); MANY(u.gencall.targs,Type); MANY(u.gencall.args,Expr); break;
    case EX_ENUMVAL: S(u.enumval.typeName); S(u.enumval.variant); MANY(u.enumval.args,Expr); break;
    case EX_NULL: break;
    default: s->bad=true;
    }
END_NODE

NODE(Stmt)
    SP(editorScope); SP(span); LINK(control,CtControl); N(kind); N(line);
    N(unpackArity); N(unpackSlot); N(unpackDiscard); N(pipeInput); N(macroInput);
    N(forDesugar); N(parLoop); LINK(type,Type); LINK(forStep,Stmt);
    switch (p->kind) {
    case ST_VAR:
        S(u.var.name); LINK(u.var.ann,Type); LINK(u.var.init,Expr);
        N(u.var.mut); N(u.var.overwrite); N(u.var.isGlobal); break;
    case ST_ASSIGN:
        LINK(u.assign.target,Expr); LINK(u.assign.value,Expr); S(u.assign.op); LINK(u.assign.opExpr,Expr); break;
    case ST_YIELD:
        LINK(u.yield_.value,Expr); S(u.yield_.bind); S(u.yield_.bindCName);
        LINK(u.yield_.bindAnn,Type); N(u.yield_.bindLine); N(u.yield_.declares); N(u.yield_.mut); break;
    case ST_IF: LINK(u.ifs.cond,Expr); LINK(u.ifs.thenBody,Stmt); LINK(u.ifs.elseBody,Stmt); break;
    case ST_WHILE: LINK(u.whiles.cond,Expr); LINK(u.whiles.body,Stmt); break;
    case ST_RETURN: LINK(u.ret.value,Expr); break;
    case ST_TRAP: LINK(u.trap_.explanation,Expr); break;
    case ST_EXPR: LINK(u.expr.expr,Expr); break;
    case ST_DROP: LINK(u.drop_.target,Expr); break;
    case ST_DOMAIN: LINK(u.domain_.callee,Expr); LINK(u.domain_.body,Stmt); break;
    case ST_NURSERY: LINK(u.nursery_.body,Stmt); break;
    case ST_BLOCK: MANY(u.block.stmts,Stmt); N(u.block.discard); break;
    case ST_MATCH: LINK(u.match.scrutinee,Expr); MANY(u.match.arms,MatchArm); break;
    case ST_BREAK: case ST_CONTINUE: break;
    default: s->bad=true;
    }
END_NODE

NODE(FieldDef)
    SP(nameSpan); S(name); LINK(type,Type); N(line); N(isPrivate); N(hasEffects);
    N(effAddrMask); N(effContMask); N(effRetFresh); N(effNoTrap); N(captureMode);
END_NODE

NODE(Variant)
    S(name); N(line); MANY(types,Type);
END_NODE

NODE(TypeDef)
    SP(nameSpan); LINK(members,TypeSetExpr); LINK(bounds,TypeBound); N(generated);
    S(name); STRINGS(typeParams); S(binder); LINK(predicate,Expr); N(sealed); S(scalarName);
    LINK(representation,Type); LINK(aliasTarget,Type); LINK(aliasParent,Type); N(derivationDepth);
    MANY(variants,Variant); LINK(type,Type); N(reserved); CONTEXT(ctx); S(modName);
    N(isPrivate); N(line); S(srcName);
END_NODE

NODE(FuncDef)
    FuncDef *parent=s->fn;
    s->fn=p;
    LINK(bounds,TypeBound); SP(nameSpan); N(resourceProtocol); S(invalidates); N(checkedInvalidation);
    S(name); STRINGS(typeParams); S(fieldOwner); N(typeProcedure); N(codeProcedure);
    S(packName); S(packShape); N(packIndex); N(packBorrow); N(stagedBody);
    EACH(buildParams,CtParam) {
        CtParam *r=vecAt(&p->buildParams,j);
        NUM(r->kind); NUM(r->pack); NUM(r->position); NUM(r->formalIndex);
    }
    STRINGS(constParams); MANY(targs,Type); PATH(srcPath); N(isNurseryBlock);
    MANY(params,Param); LINK(ret,Type); LINK(coroRetProto,Type); N(dynTable);
    LINK(body,Stmt); S(cBody); N(cBodyLine); N(isExtern); N(isComptime); N(isInline);
    N(fromRepresentation); N(displaysOwner); N(isUnchecked); N(isBuiltin); N(isExport);
    N(isModuleEntry); S(moduleEntryName); S(moduleDesc); S(externLib);
    N(hasEffects); N(extAddrMask); N(extContMask); N(extRetFresh); N(extEnds); N(extOwned);
    N(extNoTrap); N(extThreadMask); N(reserved); CONTEXT(ctx); S(modName); N(isPrivate); N(line);
    if (p->pendingMacros || p->moduleProgram || p->nativeSymbol || p->coroFrame.len || p->callees.len)
        s->bad=true;
    s->fn=parent;
END_NODE

NODE(StructDef)
    LINK(bounds,TypeBound); S(name); SP(nameSpan); STRINGS(typeParams); MANY(fields,FieldDef);
    MANY(methods,FuncDef);
    for (size_t i=0; !s->bad && i<p->methods.len; ++i) {
        FuncDef *f=*(FuncDef **)vecAt(&p->methods,i);
        if (!f || (s->out && f->owner != p)) s->bad=true;
        else if (!s->out) f->owner=p;
    }
    LINK(type,Type); N(reserved); N(noCopy); N(frozen); N(sharesStorage); N(buffer); N(owning);
    CONTEXT(ctx); S(modName); N(isPrivate); N(line); S(srcName);
    LINK(displayMethod,FuncDef); LINK(copyMethod,FuncDef); LINK(cloneMethod,FuncDef);
    LINK(releaseMethod,FuncDef); LINK(emptyMethod,FuncDef); LINK(takeMethod,FuncDef);
    LINK(swapMethod,FuncDef); MANY(conversions,FuncDef);
    if (p->derived) s->bad=true;
END_NODE

NODE(GlobalDef)
    S(name); LINK(ann,Type); LINK(init,Expr); N(mut); N(isConst); N(isComptime);
    N(reserved); CONTEXT(ctx); S(modName); N(isPrivate); N(line); N(foldKnown); N(foldValue); SP(nameSpan);
END_NODE

NODE(UseDecl)
    SP(span); S(importPath); S(shortName); N(line); N(isPub); N(wildcard); STRINGS(names);
END_NODE

NODE(ImplDef)
    S(typeName); S(traitName); S(modName); N(line); STRINGS(typeParams);
    MANY(traitArgs,Type); MANY(typeArgs,Type); MANY(methods,FuncDef); CONTEXT(ctx);
    N(isExt); SP(targetSpan); SP(traitSpan);
END_NODE

NODE(TraitDef)
    S(name); S(srcName); S(modName); N(line); STRINGS(typeParams); MANY(methods,FuncDef);
END_NODE

NODE(CBodyDecl)
    SP(keyword); S(cText); PATH(cPath); CONTEXT(ctx); N(line); N(fromStdlib);
END_NODE

/** @brief Encode module declarations before resolution or macro expansion. */
static bool declarations(Image *s, Module *p) {
    N(hasMacros); MANY(structs,StructDef); MANY(types,TypeDef); MANY(funcs,FuncDef);
    MANY(globals,GlobalDef); MANY(traits,TraitDef); MANY(impls,ImplDef); MANY(uses,UseDecl);
    S(declName); SP(declSpan); N(declLine); MANY(cprologues,CBodyDecl);
    return !s->bad && !p->pendingBodies && !p->macroFacts.len && !p->opens.len;
}

/** @brief Check payload identity before creating compiler objects. */
static void checksum(const void *data, size_t len, char hex[65]) {
    Sha256 h;
    unsigned char bytes[32];
    sha256Init(&h);
    sha256Update(&h,data,len);
    sha256Final(&h,bytes);
    sha256Hex(bytes,hex);
}

/** @brief Bind the two length-prefixed sections to the graph identity.
 * The large graph itself is hashed just once, including for sealed images. */
static void envelope(const char graph[65], const void *sections, size_t len, char hex[65]) {
    Sha256 h;
    unsigned char bytes[32];
    sha256Init(&h);
    sha256Update(&h,graph,64);
    sha256Update(&h,sections,len);
    sha256Final(&h,bytes);
    sha256Hex(bytes,hex);
}

/** @brief Encode an unbound standard module for host SDK publication. */
int sdkWrite(Ctx *ctx, Module *m) {
    Buf out;
    bufInit(&out,ctx->arena);
    Image w={.ctx=ctx,.out=&out};
    /* Keep the diagnostic source in the image. It is never passed to parseModule. */
    const char *text=ctx->src;
    number(&w,0); /* empty procedure section before publication */
    number(&w,0); /* lowered section */
    spelling(&w,&text);
    if (!declarations(&w,m)) {
        fprintf(stderr,"unsupported unbound declaration in %s\n",ctx->path);
        return 1;
    }
    char hex[65];
    char graph[65];
    checksum(out.data+2,out.len-2,graph);
    envelope(graph,out.data,2,hex);
#ifdef _WIN32
    if (_setmode(_fileno(stdout),_O_BINARY)<0) return 1;
#endif
    if (printf(SDK_AST_MAGIC "%s",hex)<0) return 1;
    return fwrite(out.data,1,out.len,stdout)==out.len ? 0 : 1;
}

/** @brief Verify and reconstruct a standard module in the importing arena. */
bool sdkRead(Ctx *ctx, Module *m) {
    size_t header=sizeof SDK_AST_MAGIC-1;
    if (ctx->srcLen<header+64) return false;
    const unsigned char *data=(const unsigned char *)ctx->src;
    Image r={.ctx=ctx,.p=data+header+64,.end=data+ctx->srcLen};
    char hex[65];
    const unsigned char *sections=r.p;
    uint64_t size=number(&r,0);
    if (r.bad || size > (size_t)(r.end-r.p)) return false;
    ctx->sdkFacts=(const char *)r.p;
    ctx->sdkSize=(size_t)size;
    r.p+=size;
    size=number(&r,0);
    if (r.bad || size > (size_t)(r.end-r.p)) return false;
    ctx->sdkMir=(const char *)r.p;
    ctx->sdkMirSize=(size_t)size;
    r.p+=size;
    char graph[65];
    checksum(r.p,(size_t)(r.end-r.p),graph);
    envelope(graph,sections,(size_t)(r.p-sections),hex);
    if (memcmp(hex,data+header,64)) return false;
    ctx->sdkId=arenaStrndup(ctx->arena,graph,64);
    const char *text=NULL;
    spelling(&r,&text);
    Arena scratch;
    arenaInit(&scratch,0);
    r.scratch=&scratch;
    bool ok=text && declarations(&r,m) && r.p==r.end;
    arenaReset(&scratch);
    if (!ok) return false;
    ctx->src=text;
    ctx->srcLen=strlen(text);
    return true;
}
