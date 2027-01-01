/** @file lower_cache.inc
 * @brief Reuse a checked straight-line prefix. The existing builder still owns
 * scope entry, parameters, return lowering, cleanup, and the module verifier.
 * A record is dictionary-compressed MIR. No process IDs, SSA pointers, textual
 * names, source offsets or literal bytes are persisted.
 */
enum { LOWER_BUCKETS=4096, LOWER_HASH=32, LOWER_PATTERNS=64, LOWER_WIDTH=4,
       LOWER_MIN_STMTS=8, LOWER_LIMIT=16*1024*1024 };

/** @brief Fields remaining after factoring out the statement's literal, names
 * and spans. Inputs are indices in this statement, never previous module UIDs. */
typedef struct {
    uint8_t op, type, store, form, x, y, symbol, declaration;
} LowerInst;

/** @brief A short run ending in a store. Identical runs share one dictionary row. */
typedef struct {
    uint8_t width;
    LowerInst code[LOWER_WIDTH];
} LowerPattern;

typedef struct LowerEntry {
    struct LowerEntry *next;
    const char *key, *data;
    uint32_t bytes;
} LowerEntry;

/** @brief The checker authorises only the current function object in this request. */
typedef struct LowerProof {
    struct LowerProof *next;
    unsigned char key[LOWER_HASH];
    FuncDef *fn;
    LowerEntry *prior;
    bool hit;
} LowerProof;

typedef struct MirLowerCache {
    LowerEntry *entries[LOWER_BUCKETS];
    LowerProof *facts[LOWER_BUCKETS];
    Buf saved;
    unsigned eligible, recorded, reused;
    size_t instructions;
} MirLowerCache;

/** @brief Bind each record to both the procedure syntax and the actual restored types. */
static void lowerDigest(const void *first, size_t n, const void *rest, size_t len, unsigned char *out) {
    Sha256 state;
    sha256Init(&state);
    sha256Update(&state, first, n);
    if (len) sha256Update(&state, rest, len);
    sha256Final(&state, out);
}

/** @brief Hash a persistent identity for indexing a previous snapshot. */
static size_t lowerBucket(const unsigned char *key) {
    return ((unsigned)key[0]*256 + key[1]) % LOWER_BUCKETS;
}

/** @brief Index a transient proof by this compilation's function object. */
static size_t lowerFunction(FuncDef *f) {
    return ((uintptr_t)f >> 4) % LOWER_BUCKETS;
}

/** @brief Called only for accepted scalar records without calls or nominal types.
 * A newly checked body may be recorded but never consumes an older lowering. */
static void lowerChecked(TypeTable *tt, FuncDef *f, const unsigned char *key,
                         const char *types, size_t count, bool replayed) {
    if (count < 8 || !f->body || f->body->kind != ST_BLOCK || f->typeParams.len ||
        planInstName(f) || planTemplate(f) || f->owner || f->isComptime || f->isExport) return;
    Vec *stmts = &f->body->u.block.stmts;
    if (stmts->len < LOWER_MIN_STMTS || stmts->len > UINT16_MAX ||
        (*(Stmt **)vecAt(stmts, stmts->len-1))->kind != ST_RETURN) return;
    MirLowerCache *cache = tt->lowerCache;
    LowerProof *proof = arenaAllocZero(tt->arena, sizeof *proof);
    lowerDigest(key, LOWER_HASH, types, count, proof->key);
    size_t slot = lowerFunction(f);
    proof->fn = f;
    proof->next = cache->facts[slot];
    cache->facts[slot] = proof;
    if (!replayed) return;
    for (LowerEntry *e=cache->entries[lowerBucket(proof->key)]; e; e=e->next)
        if (!memcmp(e->key, proof->key, LOWER_HASH)) { proof->prior=e; return; }
}

/** @brief Index complete records only. Incompatible or damaged data is a cache miss. */
void mirLowerCacheBegin(TypeTable *tt, const char *prior, size_t length) {
    MirLowerCache *cache = arenaAllocZero(tt->arena, sizeof *cache);
    tt->lowerCache = cache;
    tt->lowerChecked = lowerChecked;
    bufInit(&cache->saved, tt->arena);
    bufPutn(&cache->saved, "LWR1", 4);
    if (!prior || length < 4 + LOWER_HASH || length > LOWER_LIMIT || memcmp(prior, "LWR1", 4)) return;
    unsigned char digest[LOWER_HASH];
    length -= LOWER_HASH;
    lowerDigest(prior, length, NULL, 0, digest);
    if (memcmp(prior + length, digest, LOWER_HASH)) return;
    prior += 4;
    length -= 4;
    const size_t header = LOWER_HASH + sizeof(uint32_t);
    while (length) {
        uint32_t bytes;
        if (length < header) goto invalid;
        memcpy(&bytes, prior+LOWER_HASH, sizeof bytes);
        if (bytes < 1 + sizeof(LowerPattern) + LOWER_MIN_STMTS-1 || bytes > length-header) goto invalid;
        size_t slot = lowerBucket((const unsigned char *)prior);
        LowerEntry *e = arenaAlloc(tt->arena, sizeof *e);
        *e = (LowerEntry){cache->entries[slot], prior, prior+header, bytes};
        cache->entries[slot] = e;
        prior += header + bytes;
        length -= header + bytes;
    }
    return;
invalid:
    memset(cache->entries, 0, sizeof cache->entries);
}

/** @brief Emit only successful records from this request. The driver commits the snapshot. */
const Buf *mirLowerCacheFinish(TypeTable *tt, Buf *stats) {
    MirLowerCache *cache = tt->lowerCache;
    if (!cache) return NULL;
    tt->lowerCache = NULL;
    tt->lowerChecked = NULL;
    unsigned char digest[LOWER_HASH];
    lowerDigest(cache->saved.data, cache->saved.len, NULL, 0, digest);
    bufPutn(&cache->saved, (const char *)digest, sizeof digest);
    bufPrintf(stats, "{\"eligible\":%u,\"recorded\":%u,\"reused\":%u,\"instructions\":%zu,\"bytes\":%zu}",
              cache->eligible, cache->recorded, cache->reused, cache->instructions, cache->saved.len);
    return &cache->saved;
}

/** @brief Require ordinary local assignments with a single scalar source. The
 * checker grammar also excludes nested captures, explicit ends and transfers. */
static LowerProof *lowerProof(Builder *b) {
    Source *source = b->instance;
    FuncDef *f = source->func;
    MirLowerCache *cache = source->tt->lowerCache;
    if (source->resume || source->owner || source->lexical || source->methodTypes.len ||
        b->fn->decl->yieldType || b->fn->decl->boundary) return NULL;
    LowerProof *proof = cache->facts[lowerFunction(f)];
    while (proof && proof->fn != f) proof = proof->next;
    if (!proof) return NULL;
    Vec *stmts = &f->body->u.block.stmts;
    for (size_t k=0; k+1<stmts->len; ++k) {
        Stmt *s = *(Stmt **)vecAt(stmts, k);
        Expr *rhs;
        if (s->kind == ST_VAR && !s->u.var.isGlobal && !s->u.var.overwrite) rhs = s->u.var.init;
        else if (s->kind == ST_ASSIGN && s->u.assign.target->kind == EX_IDENT) rhs = s->u.assign.value;
        else return NULL;
        if (!s->span.end || !rhs || !rhs->span.end ||
            (rhs->kind != EX_IDENT && rhs->kind != EX_INT && rhs->kind != EX_BOOL && rhs->kind != EX_FLOAT))
            return NULL;
    }
    ++cache->eligible;
    return proof;
}

/** @brief Rebind the store destination and any compound load to the current scope. */
static const char *lowerDestination(Stmt *s) {
    return s->kind == ST_ASSIGN ? binding(s->u.assign.target) :
           planCName(s) ? planCName(s) : s->u.var.name;
}

/** @brief Encode one real MIR instruction. Reject outside the closed field whitelist. */
static bool lowerEncode(Builder *b, Stmt *s, Expr *rhs, MirInst *i, size_t base,
                        const unsigned char *map, size_t known, LowerInst *out) {
    size_t j = i->id-base;
    SourceSpan pos = *(SourceSpan *)vecAt(&b->origins->spans, i->uid);
    SourceSpan anchor = j ? s->span : rhs->span;
    MirUseOrigin use = *useOrigin(b, i);
    if (i->typeId >= known || !map[i->typeId] || i->isRef || i->calleeValue || use.swapPosition ||
        pos.begin != anchor.begin || pos.end != anchor.end ||
        mirLine(b->origins,i->uid) != (j ? s->line : rhs->line)) return false;
    *out = (LowerInst){.op=i->opcode, .type=map[i->typeId], .store=use.store,
                       .form=use.form, .declaration=i->declaration};
    if (i->opcode == MIR_BINARY) {
        if (!i->name || !i->name[0] || i->name[1] || !strchr("+-*/%&|^", i->name[0]) ||
            i->inputs.len != 2 || i->data.uncheckedBinary != b->instance->func->isUnchecked) return false;
        MirInst **inputs = i->inputs.data;
        if (inputs[0]->id-base >= j || inputs[1]->id-base >= j) return false;
        out->x = (uint8_t)(inputs[0]->id-base);
        out->y = (uint8_t)(inputs[1]->id-base);
        out->symbol = (uint8_t)i->name[0];
        return true;
    }
    if (i->name || i->inputs.len) return false;
    if (i->opcode == MIR_LOAD || i->opcode == MIR_STORE) {
        if (i->place.kind != MP_LOCAL || (!j && rhs->kind != EX_IDENT) ||
            strcmp(i->place.key, j ? lowerDestination(s) : binding(rhs))) return false;
        if (i->opcode == MIR_STORE) {
            if (!i->value || i->value->id-base >= j) return false;
            out->x = (uint8_t)(i->value->id-base);
        }
        return true;
    }
    if (j) return false;
    if (i->opcode == MIR_INT) return rhs->kind == EX_INT && i->data.integer == rhs->u.ival;
    if (i->opcode == MIR_BOOL) return rhs->kind == EX_BOOL && i->data.boolean == rhs->u.bval;
    return i->opcode == MIR_FLOAT && rhs->kind == EX_FLOAT &&
           !memcmp(&i->data.real, &rhs->u.fval, sizeof(double));
}

/** @brief Compress the actual unoptimized block by statement. The final
 * return expression and its control-flow edges always use normal lowering. */
static void recordPrefix(Builder *b) {
    if (b->fn->blocks.len < 2) return;
    MirBlock *bb = *(MirBlock **)vecAt(&b->fn->blocks,1);
    TypeTable *tt = b->instance->tt;
    if (tt->builtins.len >= 128 || b->moduleIR->types.len > 256) return;
    uint8_t map[256] = {0};
    for (size_t k=1; k<b->moduleIR->types.len; ++k) {
        const MirType *t = mirType(b->moduleIR,k);
        if (t->kind != MT_BUILTIN || t->nominal || !t->name) continue;
        for (size_t j=0; j<tt->builtins.len; ++j)
            if (!strcmp(t->name, (*(Type **)vecAt(&tt->builtins,j))->name)) {
                map[k] = (uint8_t)(j+1);
                break;
            }
    }
    Vec *stmts = &b->instance->func->body->u.block.stmts;
    size_t n = stmts->len-1, at = 0;
    uint8_t *indices = arenaAlloc(b->arena,n);
    uint8_t count = 0;
    LowerPattern dict[LOWER_PATTERNS];
    for (size_t k=0; k<n; ++k) {
        Stmt *s = *(Stmt **)vecAt(stmts,k);
        Expr *rhs = s->kind == ST_VAR ? s->u.var.init : s->u.assign.value;
        LowerPattern row = {0};
        size_t base = at;
        for (;;) {
            if (at == bb->code.len || row.width == LOWER_WIDTH) return;
            MirInst *i = *(MirInst **)vecAt(&bb->code,at++);
            if (!lowerEncode(b,s,rhs,i,base,map,sizeof map,&row.code[row.width++])) return;
            if (i->opcode == MIR_STORE) break;
        }
        uint8_t index = 0;
        while (index < count && memcmp(&dict[index], &row, sizeof row)) ++index;
        if (index == count) {
            if (count == LOWER_PATTERNS) return;
            dict[count++] = row;
        }
        indices[k] = index;
    }
    MirLowerCache *cache = tt->lowerCache;
    Buf *buf = &cache->saved;
    uint32_t len = (uint32_t)(1 + count*sizeof(*dict) + n);
    if (buf->len + 2*LOWER_HASH + sizeof(len) + len > LOWER_LIMIT) return;
    bufPutn(buf, (const char *)b->proof->key, LOWER_HASH);
    bufPutn(buf, (const char *)&len, sizeof len);
    bufPutc(buf, (char)count);
    bufPutn(buf, (const char *)dict, count*sizeof(*dict));
    bufPutn(buf, (const char *)indices, n);
    ++cache->recorded;
}

/** @brief Validate all references and discriminants before modifying any MIR. */
static bool lowerValid(const LowerPattern *row, size_t types) {
    if (row->width < 2 || row->width > LOWER_WIDTH ||
        row->code[row->width-1].op != MIR_STORE) return false;
    for (unsigned j=0; j<row->width; ++j) {
        const LowerInst *v = &row->code[j];
        if (!v->type || v->type > types || v->store > MIR_USE_MESSAGE ||
            v->form > MIR_FROM_MOVE || v->declaration > 1) return false;
        switch (v->op) {
        case MIR_BINARY:
            if (!v->symbol || !strchr("+-*/%&|^", v->symbol) || v->x >= j || v->y >= j) return false;
            break;
        case MIR_STORE: if (v->x >= j || j+1 != row->width) return false; break;
        case MIR_INT: case MIR_BOOL: case MIR_FLOAT: if (j) return false; break;
        case MIR_LOAD: break;
        default: return false;
        }
    }
    return true;
}

/** @brief Restore block-local values with current types, symbols, spans,
 * instruction numbering and operand vectors. No old pointer survives. */
static size_t replayPrefix(Builder *b, Stmt *s) {
    static const char *const symbols[128] = {
        ['+']="+", ['-']="-", ['*']="*", ['/']="/", ['%']="%", ['&']="&", ['|']="|", ['^']="^"
    };
    const LowerEntry *entry = b->proof->prior;
    if (!entry || b->current->code.len) return 0;
    size_t count = (unsigned char)entry->data[0], n = s->u.block.stmts.len-1;
    if (!count || count > LOWER_PATTERNS || entry->bytes != 1 + count*sizeof(LowerPattern) + n) return 0;
    LowerPattern dict[LOWER_PATTERNS];
    memcpy(dict, entry->data+1, count*sizeof(*dict));
    const uint8_t *indices = (const uint8_t *)entry->data + 1 + count*sizeof(*dict);
    TypeTable *tt = b->instance->tt;
    if (tt->builtins.len >= 128) return 0;
    for (size_t j=0; j<count; ++j)
        if (!lowerValid(&dict[j],tt->builtins.len)) return 0;
    size_t size = 0;
    for (size_t k=0; k<n; ++k) {
        if (indices[k] >= count) return 0;
        const LowerPattern *row = &dict[indices[k]];
        Stmt *st = *(Stmt **)vecAt(&s->u.block.stmts,k);
        Expr *value = st->kind == ST_VAR ? st->u.var.init : st->u.assign.value;
        MirCode op = value->kind == EX_IDENT ? MIR_LOAD : value->kind == EX_INT ? MIR_INT :
                   value->kind == EX_BOOL ? MIR_BOOL : MIR_FLOAT;
        if (row->code[0].op != op) return 0;
        size += row->width;
    }
    SourceSpan saved = b->span;
    MirTypeId types[128] = {0};
    MirInst *next = arenaAllocZero(b->arena,size*sizeof(*next));
    Vec *code = &b->current->code;
    code->cap = size + 8;
    code->data = arenaAlloc(b->arena,code->cap*sizeof(MirInst *));
    for (size_t k=0; k<n; ++k) {
        const LowerPattern *row = &dict[indices[k]];
        Stmt *st = *(Stmt **)vecAt(&s->u.block.stmts,k);
        Expr *value = st->kind == ST_VAR ? st->u.var.init : st->u.assign.value;
        const char *dst = lowerDestination(st);
        MirInst *start = next;
        for (unsigned j=0; j<row->width; ++j) {
            const LowerInst *v = &row->code[j];
            if (!types[v->type])
                types[v->type] = lowerType(b->moduleIR,b->instance,*(Type **)vecAt(&tt->builtins,v->type-1));
            b->span = j ? st->span : value->span;
            MirInst *i = registerInst(b,next++,v->op,j ? st->line : value->line,NULL);
            i->typeId = types[v->type];
            i->declaration = v->declaration;
            *useOrigin(b,i) = (MirUseOrigin){.store=v->store,.form=v->form};
            switch (i->opcode) {
            case MIR_INT: i->data.integer = value->u.ival; break;
            case MIR_FLOAT: i->data.real = value->u.fval; break;
            case MIR_BOOL: i->data.boolean = value->u.bval; break;
            case MIR_STORE:
                i->value = &start[v->x];
                i->place = local(dst);
                break;
            case MIR_LOAD: i->place = local(j ? dst : binding(value)); break;
            case MIR_BINARY: {
                i->name = symbols[v->symbol];
                i->math = mirMath(i->name, i->opcode);
                i->data.uncheckedBinary = b->instance->func->isUnchecked;
                MirInst **args = arenaAlloc(b->arena,2*sizeof(*args));
                args[0] = &start[v->x];
                args[1] = &start[v->y];
                i->inputs = (MirInputs){args, 2};
                break;
            }
            default: break; /* validated above */
            }
        }
    }
    b->span = saved;
    b->proof->hit = true;
    MirLowerCache *cache = tt->lowerCache;
    ++cache->reused;
    cache->instructions += size;
    size_t len = LOWER_HASH+sizeof(entry->bytes)+entry->bytes;
    if (cache->saved.len + len + LOWER_HASH <= LOWER_LIMIT)
        bufPutn(&cache->saved, entry->key, len);
    return n;
}
