/** @file sdk_body.inc
 * @brief Host SDK for checked closed scalar CFGs. Bind every row to the
 * procedure proof. Store block-local operands and builtin names, never UIDs,
 * host pointers, global type numbers or the caller's allocation decisions. */
/** @brief Match only a declaration authorized in this type table. */
static const unsigned char *sdkProof(TypeTable *tt, FuncDef *f) {
    for (SdkProof *p=tt ? tt->sdkProofs : NULL; p; p=p->next)
        if (p->function==f) return p->key;
    return NULL;
}

typedef struct {
    Buf *out;
    const char *p, *end;
    bool bad;
} SdkStream;

/** @brief Both passes use the same grammar. Reject truncated integers. */
static uint64_t sdkInt(SdkStream *s, uint64_t v) {
    if (s->out) {
        while (v >= 128) {
            bufPutc(s->out,(char)(128 | (v & 127)));
            v >>= 7;
        }
        bufPutc(s->out,(char)v);
    } else {
        v = 0;
        for (unsigned shift=0; shift<64 && s->p<s->end; shift+=7) {
            unsigned c = (unsigned char)*s->p++;
            if (shift == 63 && c > 1) break;
            v |= (uint64_t)(c & 127) << shift;
            if (c < 128) return v;
        }
        s->bad = true;
    }
    return v;
}

/** @brief Strings in the checked image remain live for the module arena. */
static const char *sdkName(SdkStream *s, const char *name) {
    if (s->out) {
        bufPuts(s->out,name ? name : "");
        bufPutc(s->out,0);
    } else {
        name = s->p;
        const char *end = memchr(name,0,(size_t)(s->end-name));
        if (!end) { s->bad=true; return NULL; }
        s->p=end+1;
    }
    return name && *name ? name : NULL;
}

/** @brief Preserve original instruction order even across nested branches.
 * Reject any instruction capable of owning, borrowing or exposing storage. */
static void sdkRecordBody(Builder *b, const unsigned char *proof) {
    FuncDef *f=b->instance->func;
    MirBody *fn=b->fn;
    if (fn->groups.len || fn->blocks.len>4096 || fn->parents.len>4096 ||
        b->definitions->len>65535) return;
    Buf data;
    bufInit(&data,b->arena);
    SdkStream s={.out=&data};
    sdkInt(&s,0); /* finalized only after protocol validation */
    sdkInt(&s,fn->parents.len);
    for (size_t k=1;k<fn->parents.len;++k) sdkInt(&s,*(MirRegionId *)vecAt(&fn->parents,k));
    sdkInt(&s,fn->blocks.len);
    MirInst **order=arenaAllocZero(b->arena,(1+b->definitions->len)*sizeof(*order));
    for (size_t k=0;k<fn->blocks.len;++k) {
        MirBlock *bb=*(MirBlock **)vecAt(&fn->blocks,k);
        sdkInt(&s,bb->scope);
        for (size_t j=0;j<bb->code.len;++j) {
            MirInst *i=*(MirInst **)vecAt(&bb->code,j);
            if (i->uid-b->firstUid>=b->definitions->len) return;
            order[i->uid-b->firstUid]=i;
        }
    }
    sdkInt(&s,b->definitions->len);
    for (size_t k=0;k<b->definitions->len;++k) {
        MirInst *i=order[k];
        if (!i || i->isRef || i->calleeValue || i->place.base || i->place.subscript ||
            i->inputs.len>2 || (i->place.kind!=MP_NONE && i->place.kind!=MP_LOCAL)) return;
        MirUseOrigin u=*useOrigin(b,i);
        if (u.checkBorrow || u.swapPosition || u.form>MIR_FROM_PARAM) return;
        const MirType *t=i->typeId ? mirType(b->moduleIR,i->typeId) : NULL;
        if (i->opcode!=MIR_SCOPE_EVENT && (!t || t->kind!=MT_BUILTIN || t->nominal || !t->name)) return;
        uint64_t bits=0;
        switch (i->opcode) {
        case MIR_LOAD: case MIR_STORE: bits=i->data.join; break;
        case MIR_INT: memcpy(&bits,&i->data.integer,8); break;
        case MIR_FLOAT: memcpy(&bits,&i->data.real,8); break;
        case MIR_BOOL: bits=i->data.boolean; break;
        case MIR_CAST:
            if (i->data.nominalBoundary) return;
            bits=i->data.checkedCast; break;
        case MIR_BINARY: bits=i->data.uncheckedBinary; break;
        case MIR_UNARY: break;
        case MIR_SCOPE_EVENT:
            if (i->data.cancel || i->data.phase==MS_DRAIN || t) return;
            bits=2*i->data.arenaId+i->data.phase; break;
        default: return;
        }
        sdkInt(&s,(*(MirBlock **)vecAt(b->definitions,k))->id);
        sdkInt(&s,i->opcode);
        sdkName(&s,t ? t->name : NULL);
        sdkName(&s,i->name);
        sdkName(&s,i->place.kind==MP_LOCAL ? i->place.key : NULL);
        sdkInt(&s,bits);
        sdkInt(&s,i->declaration);
        sdkInt(&s,u.store);
        sdkInt(&s,u.form);
        sdkInt(&s,mirLine(b->origins,i->uid));
        SourceSpan span=*(SourceSpan *)vecAt(&b->origins->spans,i->uid);
        sdkInt(&s,span.begin);
        sdkInt(&s,span.end);
        sdkInt(&s,i->value ? i->value->id+1 : 0);
        sdkInt(&s,i->inputs.len);
        for (size_t j=0;j<i->inputs.len;++j) sdkInt(&s,i->inputs.data[j]->id);
    }
    for (size_t k=0;k<fn->blocks.len;++k) {
        MirBlock *bb=*(MirBlock **)vecAt(&fn->blocks,k);
        if (bb->term<MIR_JUMP || bb->term>MIR_RETURN) return;
        sdkInt(&s,bb->term);
        sdkInt(&s,bb->line);
        sdkInt(&s,bb->value ? bb->value->id+1 : 0);
        sdkInt(&s,bb->yes ? bb->yes->id+1 : 0);
        sdkInt(&s,bb->no ? bb->no->id+1 : 0);
    }
    SdkStream out={.out=f->ctx->sdkLowered};
    bufPutn(out.out,(const char *)proof,32);
    sdkInt(&out,data.len);
    if (out.out->len<UINT32_MAX) fn->summaryOffset=(uint32_t)out.out->len;
    bufPutn(out.out,data.data,data.len);
}

/** @brief Resolve scalar types by spelling in the importing type table. */
static Type *sdkScalar(Builder *b,const char *name) {
    Vec *types=&b->instance->tt->builtins;
    for (size_t k=0;name && k<types->len;++k) {
        Type *t=*(Type **)vecAt(types,k);
        if (!strcmp(t->name,name)) return t;
    }
    return NULL;
}

/** @brief Validate the entire record before changing the module. The ordinary
 * MIR verifier still checks types, dominance, scopes and transfers afterwards. */
static bool sdkDecode(Builder *b,SdkStream s,bool apply) {
    MirBody *fn=b->fn;
    /* The decoder's instruction allowlist excludes calls, global places,
     * resources, allocations, owner events, addresses and indirect stores. */
    if (sdkInt(&s,0)!=1 || fn->decl->threadUnsafe) return false;
    size_t scopes=sdkInt(&s,0);
    if (!scopes || scopes>4096) return false;
    for (size_t k=1;k<scopes;++k) {
        size_t parent=sdkInt(&s,0);
        if (parent>=k) return false;
        if (apply) *(MirRegionId *)vecPush(&fn->parents)=parent;
    }
    size_t n=sdkInt(&s,0);
    if (!n || n>4096) return false;
    size_t *counts=arenaAllocZero(b->arena,n*sizeof(*counts));
    MirBlock **blocks=arenaAllocZero(b->arena,n*sizeof(*blocks));
    for (size_t k=0;k<n;++k) {
        size_t scope=sdkInt(&s,0);
        if (scope>=scopes || (!k && scope)) return false;
        if (apply) blocks[k]=k ? block(b,scope) : b->current;
    }
    size_t total=sdkInt(&s,0);
    if (total>65535) return false;
    for (size_t k=0;k<total;++k) {
        size_t id=sdkInt(&s,0);
        uint64_t op=sdkInt(&s,0);
        const char *type=sdkName(&s,NULL);
        const char *name=sdkName(&s,NULL);
        const char *key=sdkName(&s,NULL);
        uint64_t bits=sdkInt(&s,0);
        size_t decl=sdkInt(&s,0);
        size_t store=sdkInt(&s,0);
        size_t form=sdkInt(&s,0);
        size_t line=sdkInt(&s,0);
        size_t start=sdkInt(&s,0);
        size_t stop=sdkInt(&s,0);
        size_t value=sdkInt(&s,0);
        size_t len=sdkInt(&s,0);
        Type *t=sdkScalar(b,type);
        if (s.bad || id>=n || decl>1 || store>MIR_USE_MESSAGE || form>MIR_FROM_PARAM ||
            value>counts[id] || len>2 || (op!=MIR_SCOPE_EVENT && !t)) return false;
        size_t input[2];
        for (size_t j=0;j<len;++j) {
            input[j]=sdkInt(&s,0);
            if (input[j]>=counts[id]) return false;
        }
        counts[id]++;
        MirInst payload={0};
        switch (op) {
        case MIR_SCOPE_EVENT:
            if (bits/2>=scopes) return false;
            payload.data.phase=bits%2;
            payload.data.arenaId=bits/2; break;
        case MIR_LOAD: case MIR_STORE:
            if (!key || bits>=n) return false;
            payload.data.join=bits; break;
        case MIR_INT: memcpy(&payload.data.integer,&bits,8); break;
        case MIR_FLOAT: memcpy(&payload.data.real,&bits,8); break;
        case MIR_BOOL: payload.data.boolean=!!bits; break;
        case MIR_CAST: payload.data.checkedCast=!!bits; break;
        case MIR_BINARY: case MIR_UNARY:
            if (!name) return false;
            payload.data.uncheckedBinary=!!bits; break;
        default: return false;
        }
        if (!apply) continue;
        b->current=blocks[id];
        b->span=(SourceSpan){start,stop};
        MirInst *i=emit(b,(MirCode)op,(int)line,name);
        i->data=payload.data;
        i->declaration=decl;
        if (t) i->typeId=lowerType(b->moduleIR,b->instance,t);
        if (key) i->place=local(key);
        *useOrigin(b,i)=(MirUseOrigin){.store=store,.form=form};
        MirInst **code=(MirInst **)b->current->code.data;
        if (value) i->value=code[value-1];
        if (len) i->inputs.data=arenaAlloc(b->arena,len*sizeof(MirInst *));
        i->inputs.len=len;
        for (size_t j=0;j<len;++j) i->inputs.data[j]=code[input[j]];
    }
    for (size_t k=0;k<n;++k) {
        size_t term=sdkInt(&s,0);
        size_t line=sdkInt(&s,0);
        size_t value=sdkInt(&s,0);
        size_t yes=sdkInt(&s,0);
        size_t no=sdkInt(&s,0);
        if (s.bad || term<MIR_JUMP || term>MIR_RETURN || value>counts[k] || yes>n || no>n) return false;
        if (apply) {
            MirBlock *bb=blocks[k];
            bb->term=term;
            bb->line=(int)line;
            if (value) bb->value=*(MirInst **)vecAt(&bb->code,value-1);
            if (yes) bb->yes=blocks[yes-1];
            if (no) bb->no=blocks[no-1];
        }
    }
    if (apply) {
        fn->closedScalar=true;
        b->current=NULL;
    }
    return !s.bad && s.p==s.end;
}

/** @brief Look up only records authorized by this request's checker. */
static bool sdkReplayBody(Builder *b, const unsigned char *proof) {
    FuncDef *f=b->instance->func;
    Ctx *ctx=f->ctx;
    if (!ctx->sdkMirSize || b->current->code.len) return false;
    SdkStream s={.p=ctx->sdkMir,.end=ctx->sdkMir+ctx->sdkMirSize};
    while (s.end-s.p>=32) {
        const char *key=s.p;
        s.p+=32;
        uint64_t size=sdkInt(&s,0);
        if (s.bad || size>(size_t)(s.end-s.p)) return false;
        if (!memcmp(key,proof,32)) {
            s.end=s.p+size;
            if (!sdkDecode(b,s,false)) return false;
            if (getenv("EXTC_DBG_TIME")) fprintf(stderr,"[sdk] MIR %s owners=0 globals=0\n",f->name);
            return sdkDecode(b,s,true);
        }
        s.p+=size;
    }
    return false;
}
