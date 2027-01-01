/* Forge-only MIR results. The driver binds this snapshot to the exact compiler,
 * target configuration and environment, and publishes it only on success.
 * No pointer, CFG node, call ID or module-wide instruction number crosses builds.
 * The key below projects the inputs of the named passes; it is deliberately
 * not a certificate for arbitrary MIR operations or for the whole procedure. */
#include "analysis_internal.h"
#include "sha256.h"
#include <string.h>

enum { HASH = 32 };
typedef enum { FOLD, RETURNS, EFFECTS, PRE, POST, ROOTS, FACTS, FIELDS, ESCAPE, LIFETIME, OWNERS, PASSES } Pass;

typedef struct {
    const char *data;
    size_t len;
} Bytes;

typedef struct {
    unsigned char key[HASH];
    Bytes old[PASSES], next[PASSES];
    Vec callers;
    Buf folds, paths;
    MirInst **code;
    size_t instructionCount;
    bool local, closed;
    bool hit[PASSES];
} Item;

typedef struct MirReuse {
    Item *items;
    size_t *ordinal; /* current UID -> position in the owning body */
    size_t revision;
    unsigned char types[HASH];
    Buf snapshot;
    bool hasPrior, scalarCheck;
} MirReuse;

/** @brief Encode unsigned ordinals, cardinalities and fixed-width bit patterns. */
static void number(Buf *b, uint64_t v) {
    while (v >= 128) {
        bufPutc(b, (char)(v | 128));
        v >>= 7;
    }
    bufPutc(b, (char)v);
}

/** @brief Distinguish absent names from present strings, including empty names. */
static void name(Buf *b, const char *text) {
    size_t n = text ? strlen(text) : 0;
    number(b, text ? n + 1 : 0);
    if (n) bufPutn(b, text, n);
}

/** @brief Fingerprint a canonical byte sequence independent of arena addresses. */
static void hash(const char *data, size_t len, unsigned char out[HASH]) {
    Sha256 h;
    sha256Init(&h);
    sha256Update(&h, data, len);
    sha256Final(&h, out);
}

/** @brief Consume a bounded prefix of the unread snapshot. */
static const char *take(Bytes *b, size_t n) {
    if (n > b->len) return NULL;
    const char *start = b->data;
    b->data += n;
    b->len -= n;
    return start;
}

/** @brief Return SIZE_MAX for a malformed or out-of-bounds count. */
static size_t count(Bytes *b) {
    size_t value = 0;
    for (size_t shift = 0; b->len && shift < sizeof(size_t) * 8; shift += 7) {
        unsigned char c = (unsigned char)*take(b, 1);
        if ((c & 127u) > (SIZE_MAX >> shift)) return SIZE_MAX;
        value |= (size_t)(c & 127u) << shift;
        if (c < 128) return value;
    }
    return SIZE_MAX;
}

/** @brief Type IDs in this product are comparable only with the same type table.
 * These passes inspect integer, nominal, view and fixed array properties.
 * GC descriptor classifications are separately compared at their actual use. */
static void typesKey(MirModule *m, Buf *b) {
    number(b, m->globals.len);
    number(b, m->types.len);
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirType *t = mirType(m, id);
        number(b, t->kind);
        number(b, t->writable | (t->nullable << 1));
        number(b, t->element);
        number(b, (uint64_t)t->length);
        name(b, t->name);
        name(b, t->nominal);
        number(b, mirValueObligations(m, id).effective);
        /* collectKeys walks by-value records and enum payloads, never their
         * current native offsets. Preserve field spelling and path order. */
        const MirRecord *record = mirRecord(m, id);
        number(b, record ? record->count + 1 : 0);
        if (record) {
            number(b, record->shape);
            for (size_t j = 0; j < record->count; ++j) {
                name(b, record->fields[j].name);
                number(b, record->fields[j].type);
            }
        }
        const MirEnum *layout = mirEnum(m, id);
        number(b, layout ? layout->count + 1 : 0);
        if (layout) {
            number(b, layout->hasRefs | (layout->hasViews << 1));
            for (size_t j = 0; j < layout->count; ++j) {
                const MirVariant *v = &layout->variants[j];
                name(b, v->name);
                number(b, v->count);
                number(b, !!v->refKeys);
                for (size_t p = 0; p < v->count; ++p) {
                    number(b, v->payloadTypes[p]);
                    if (v->refKeys) name(b, v->refKeys[p]);
                }
            }
        }
    }
}

/** @brief Encode an optional instruction position in the current block. */
static void operand(Buf *b, const MirInst *i) { number(b, i ? i->id + 1 : 0); }

/** @brief Include precisely the call properties read by return reachability
 * and global access. Reverse edges are built from the current resolved MIR. */
static void callKey(MirAnalyses *a, MirBody *fn, MirInst *i, Buf *b) {
    MirModule *m = a->moduleIR;
    const MirCallSite *s = mirCallSite(m, i);
    const MirBoundary *c = mirForeign(m, i);
    MirBodyId target = mirCallee(m, i);
    number(b, target + 1);
    number(b, s->kind);
    number(b, s->abi);
    number(b, s->output);
    number(b, s->group);
    number(b, s->partition);
    number(b, s->deferScope);
    number(b, mirMemoryOp(m, i));
    number(b, i->data.provider ? i->data.provider->index + 1 : 0);
    number(b, !c ? 0 : (!c->specified || c->thread) ? 1 : 2);
    if (target < m->bodies.len)
        *(size_t *)vecPush(&a->reuse->items[target].callers) = fn->id;
}

/** @brief Fold, integer ranges, variant guards, binding liveness, static
 * effects and return proofs use only this projection of a checked body. */
static void bodyKey(MirAnalyses *a, MirBody *fn, Buf *b, MirInst **code) {
    MirModule *m = a->moduleIR;
    Item *item = &a->reuse->items[fn->id];
    item->code = code;
    name(b, fn->decl->name);
    name(b, fn->decl->invalidatedField);
    number(b, fn->parents.len);
    for (size_t j = 0; j < fn->parents.len; ++j)
        number(b, *(MirRegionId *)vecAt(&fn->parents, j) + 1);
    number(b, fn->decl->returnType);
    number(b, fn->decl->yieldType);
    number(b, fn->decl->unchecked | (fn->decl->resumes << 1) | (fn->decl->threadUnsafe << 2));
    number(b, fn->params.len);
    for (size_t j = 0; j < fn->params.len; ++j) {
        MirParam *p = vecAt(&fn->params, j);
        name(b, p->binding);
        name(b, fn->decl->incomingBindings ? fn->decl->incomingBindings[j] : NULL);
        number(b, p->typeId);
    }
    number(b, fn->blocks.len);
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
        number(b, bb->term);
        number(b, bb->scope);
        number(b, bb->yes ? bb->yes->id + 1 : 0);
        number(b, bb->no ? bb->no->id + 1 : 0);
        operand(b, bb->value);
        number(b, bb->code.len);
        for (size_t k = 0; k < bb->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            a->reuse->ordinal[i->uid] = item->instructionCount;
            code[item->instructionCount++] = i;
            number(b, i->opcode);
            number(b, i->typeId);
            number(b, i->declaration | (i->isRef << 1));
            name(b, i->name);
            number(b, i->place.kind);
            if (i->place.kind == MP_LOCAL || i->place.kind == MP_FIELD) name(b, i->place.key);
            if (i->place.kind == MP_GLOBAL) {
                const MirGlobal *g = vecAt(&m->globals, i->place.globalId);
                number(b, i->place.globalId);
                number(b, g->writable);
                int64_t scalar;
                bool fixed = mirFixedInteger(m, i, &scalar);
                number(b, fixed);
                if (fixed) number(b, (uint64_t)scalar);
            }
            operand(b, i->place.base);
            operand(b, i->place.subscript);
            operand(b, i->value);
            operand(b, i->calleeValue);
            number(b, i->inputs.len);
            for (size_t u = 0; u < i->inputs.len; ++u)
                operand(b, i->inputs.data[u]);
            switch (i->opcode) {
            case MIR_SCOPE_EVENT:
                number(b, i->data.phase);
                number(b, i->data.cancel);
                number(b, i->data.arenaId);
                break;
            case MIR_PAYLOAD: number(b, i->data.payloadIndex); break;
            case MIR_INT: number(b, (uint64_t)i->data.integer); break;
            case MIR_BOOL: number(b, i->data.boolean); break;
            case MIR_FLOAT: bufPutn(b, (const char *)&i->data.real, sizeof i->data.real); break;
            case MIR_STRING: name(b, i->data.string); break;
            case MIR_STORE: case MIR_LOAD: number(b, i->data.join); break;
            case MIR_VIEW: number(b, i->data.singleton); break;
            case MIR_CAST: number(b, i->data.checkedCast); break;
            case MIR_CALL: callKey(a, fn, i, b); break;
            default: break;
            }
        }
    }
    hash(b->data, b->len, item->key);
}

/** @brief Validate the entire framing before any prior result can be used. */
static bool readPrior(MirReuse *r, size_t bodies, Bytes in) {
    if (!in.data || in.len < 4 + 2 * HASH) return false;
    unsigned char digest[HASH];
    in.len -= HASH;
    hash(in.data, in.len, digest);
    if (memcmp(digest, in.data + in.len, HASH) || memcmp(take(&in, 4), "MRP4", 4) ||
        memcmp(take(&in, HASH), r->types, HASH)) return false;
    size_t n = count(&in);
    if (n > in.len / (HASH + PASSES)) return false;
    /* Keep the common prefix by ordinal. New bodies start dirty. Deleted
     * entries must parse but cannot be referenced by this graph. A changed
     * edge to a surviving or new slot is already in its caller's digest. */
    for (size_t j = 0; j < n; ++j) {
        Item *s = j < bodies ? &r->items[j] : NULL;
        const char *sig = take(&in, HASH);
        if (!sig) return false;
        if (s) s->local = s->closed = !memcmp(s->key, sig, HASH);
        for (size_t k = 0; k < PASSES; ++k) {
            size_t bytes = count(&in);
            if (!bytes) continue;
            const char *data = take(&in, bytes - 1);
            if (!data) return false;
            if (s) s->old[k] = (Bytes){data, bytes - 1};
        }
    }
    return !in.len;
}

/** @brief Prepare current keys and validate transitive dependencies against a prior snapshot. */
void mirReuseBegin(MirAnalyses *a, const char *prior, size_t len) {
    MirModule *m = a->moduleIR;
    Arena *arena = m->arena;
    size_t n = m->bodies.len;
    MirReuse *r = a->reuse = arenaAllocZero(arena, sizeof *r);
    r->revision = m->revision;
    r->items = arenaAllocZero(arena, (n + 1) * sizeof *r->items);
    for (size_t j = 0; j < n; ++j) vecInit(&r->items[j].callers, arena, sizeof(size_t));
    r->ordinal = arenaAlloc(arena, (m->instructionCount + 1) * sizeof *r->ordinal);
    MirInst **code = arenaAlloc(arena, (m->instructionCount + 1) * sizeof *code);
    Buf b;
    bufInit(&b, arena);
    typesKey(m, &b);
    hash(b.data, b.len, r->types);
    for (size_t j = 0; j < n; ++j) {
        b.len = 0;
        bodyKey(a, vecAt(&m->bodies, j), &b, code);
        code += r->items[j].instructionCount;
    }
    if (!readPrior(r, n, (Bytes){prior, len})) {
        for (size_t j = 0; j < n; ++j) r->items[j].local = r->items[j].closed = false;
        return;
    }
    r->hasPrior = true;
    /* Dirty every reverse-reachable direct caller, including entire cycles.
     * A restored transitive result has no edges to a changed procedure. */
    size_t *work = arenaAlloc(arena, (n + 1) * sizeof *work);
    size_t used = 0;
    for (size_t j = 0; j < n; ++j)
        if (!r->items[j].closed) work[used++] = j;
    while (used) {
        Vec *callers = &r->items[work[--used]].callers;
        for (size_t j = 0; j < callers->len; ++j) {
            size_t caller = *(size_t *)vecAt(callers, j);
            if (r->items[caller].closed) {
                r->items[caller].closed = false;
                work[used++] = caller;
            }
        }
    }
}

/** @brief Exclude fresh, cold and malformed inputs from incremental checks. */
bool mirHasPrior(const MirAnalyses *a) {
    return a->reuse && a->reuse->hasPrior;
}

/** @brief Record an independently proved property of the current checked program. */
void mirRecordScalarCheck(MirAnalyses *a) {
    a->reuse->scalarCheck = true;
}

/** @brief Carry a valid pass result to the next build exactly once. */
static void reused(Item *s, Pass pass) {
    s->hit[pass] = true;
    s->next[pass] = s->old[pass];
}

/** @brief Seal a successful snapshot and report actual reuse counts per pass. */
Buf *mirReuseFinish(MirAnalyses *a, Buf *stats) {
    if (!a || !a->reuse) return NULL;
    MirReuse *r = a->reuse;
    size_t n = a->moduleIR->bodies.len, hits[PASSES] = {0}, local = 0, closed = 0, ranges = 0;
    Buf *b = &r->snapshot;
    bufInit(b, a->moduleIR->arena);
    bufPutn(b, "MRP4", 4);
    bufPutn(b, (const char *)r->types, HASH);
    number(b, n);
    for (size_t j = 0; j < n; ++j) {
        Item *s = &r->items[j];
        local += s->local;
        closed += s->closed;
        ranges += s->hit[PRE] || s->hit[POST];
        bufPutn(b, (const char *)s->key, HASH);
        if (s->paths.len) s->next[FIELDS] = (Bytes){s->paths.data, s->paths.len};
        if (s->folds.len) s->next[FOLD] = (Bytes){s->folds.data, s->folds.len};
        for (size_t k = 0; k < PASSES; ++k) {
            hits[k] += s->hit[k];
            const Bytes value = s->next[k];
            number(b, value.data ? value.len + 1 : 0);
            if (value.len) bufPutn(b, value.data, value.len);
        }
    }
    unsigned char digest[HASH];
    hash(b->data, b->len, digest);
    bufPutn(b, (const char *)digest, HASH);
    bufPrintf(stats, "{\"total\":%zu,\"local\":%zu,\"closed\":%zu,\"fold\":%zu,"
                     "\"returns\":%zu,\"effects\":%zu,\"ranges\":%zu,\"gc_roots\":%zu,"
                     "\"gc_facts\":%zu,\"paths\":%zu,\"escape\":%zu,\"lifetime\":%zu,"
                     "\"owners\":%zu,\"scalar_static\":%zu,\"bytes\":%zu}", n, local, closed, hits[FOLD],
                     hits[RETURNS], hits[EFFECTS], ranges, hits[ROOTS], hits[FACTS],
                     hits[FIELDS], hits[ESCAPE], hits[LIFETIME], hits[OWNERS], r->scalarCheck ? n : 0, b->len);
    return b;
}

/** @brief Replay only the existing exact integer fold pass, in operand order.
 * MIR still runs its normal structural verifier after any changed result. */
bool mirReplayFold(MirAnalyses *a, MirBody *fn) {
    Item *s = &a->reuse->items[fn->id];
    Bytes in = s->old[FOLD];
    s->next[FOLD] = (Bytes){"", 0};
    if (!s->local || !in.data) return false;
    Bytes check = in;
    while (check.len) {
        size_t id = count(&check);
        if (id >= s->instructionCount || s->code[id]->opcode != MIR_BINARY || !take(&check, sizeof(int64_t)))
            return false;
    }
    while (in.len) {
        MirInst *i = s->code[count(&in)];
        i->opcode = MIR_INT;
        i->math = MM_NONE;
        memcpy(&i->data.integer, take(&in, sizeof(int64_t)), sizeof(int64_t));
        i->name = NULL;
        i->inputs.len = 0;
    }
    reused(s, FOLD);
    return true;
}

/** @brief Tell the pass manager whether replay changed this body. */
bool mirFoldReplayedChange(MirAnalyses *a, MirBodyId id) {
    return a->reuse->items[id].next[FOLD].len != 0;
}

/** @brief Save one exact fold with its local instruction ordinal. */
void mirRecordFold(MirAnalyses *a, MirBody *fn, size_t ordinal, int64_t value) {
    Buf *b = &a->reuse->items[fn->id].folds;
    if (!b->len) bufInit(b, a->moduleIR->arena);
    number(b, ordinal);
    bufPutn(b, (const char *)&value, sizeof value);
}

/** @brief Rebind a closed return proof to the current blocks and source lines. */
bool mirReplayReturns(MirAnalyses *a, MirBody *fn, MirControl *out, MirBlockControl *blocks) {
    Item *s = &a->reuse->items[fn->id];
    Bytes in = s->old[RETURNS];
    if (!s->closed || !in.data) return false;
    size_t never = count(&in);
    size_t witness = count(&in);
    if (never > 1 || witness > fn->blocks.len) return false;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        size_t v = count(&in);
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (v >= 2 && v - 2 >= b->code.len) return false;
        blocks[j].reached = !!v;
        blocks[j].stop = v >= 2 ? *(MirInst **)vecAt(&b->code, v - 2) : NULL;
    }
    if (in.len) return false;
    out->blocks = blocks;
    out->neverReturns = never;
    /* Source coordinates are not identity. Use the current return-site line. */
    out->normalLine = witness ? (*(MirBlock **)vecAt(&fn->blocks, witness - 1))->line : 0;
    reused(s, RETURNS);
    return true;
}

/** @brief Encode return witnesses and terminal calls from the fixed point. */
void mirRecordReturns(MirAnalyses *a, const MirControl *all, const size_t *witness) {
    MirModule *m = a->moduleIR;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        Item *s = &a->reuse->items[j];
        if (s->next[RETURNS].data) continue;
        MirBody *fn = vecAt(&m->bodies, j);
        Buf b;
        bufInit(&b, m->arena);
        number(&b, all[j].neverReturns);
        number(&b, witness[j]);
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            const MirBlockControl *c = &all[j].blocks[k];
            number(&b, c->stop ? c->stop->id + 2 : c->reached);
        }
        s->next[RETURNS] = (Bytes){b.data, b.len};
    }
}

/** @brief Restore global access flags only for a closed call graph. */
bool mirReplayEffects(MirAnalyses *a, MirBodyId id, MirGlobalEffects *e, unsigned char *access) {
    Item *s = &a->reuse->items[id];
    Bytes in = s->old[EFFECTS];
    if (!s->closed || in.len != a->moduleIR->globals.len + 1) return false;
    unsigned flags = (unsigned char)in.data[0];
    e->threadUnsafe = flags & 1;
    e->mutableAccess = flags & 2;
    e->unknown = flags & 4;
    memcpy(access, in.data + 1, in.len - 1);
    reused(s, EFFECTS);
    return true;
}

/** @brief Save final global access rows for all freshly solved bodies. */
void mirRecordEffects(MirAnalyses *a, const MirGlobalEffects *all) {
    MirModule *m = a->moduleIR;
    size_t width = m->globals.len;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        Item *s = &a->reuse->items[j];
        if (s->next[EFFECTS].data) continue;
        const MirGlobalEffects *e = &all[j];
        char *bytes = arenaAlloc(m->arena, width + 1);
        bytes[0] = e->threadUnsafe | (e->mutableAccess << 1) | (e->unknown << 2);
        memcpy(bytes + 1, e->access, width);
        s->next[EFFECTS] = (Bytes){bytes, width + 1};
    }
}

/** @brief Pre-fold and post-fold guards differ. The validity-dependent
 * proveReads step is deliberately rerun against current alias information. */
static Pass phase(MirAnalyses *a) {
    return a->revision == a->reuse->revision ? PRE : POST;
}

/** @brief Restore proven range and guard bits for this optimization phase. */
bool mirReplayRanges(MirAnalyses *a, MirBody *fn, MirCheckProof *proofs) {
    Item *s = &a->reuse->items[fn->id];
    Pass which = phase(a);
    Bytes old = s->old[which];
    if (!s->local || !old.data || old.len != s->instructionCount) return false;
    for (size_t i = 0; i < s->instructionCount; ++i)
        proofs[s->code[i]->uid] = (unsigned char)old.data[i];
    reused(s, which);
    return true;
}

/** @brief Query guard reuse separately before and after constant folding. */
bool mirRangesReused(MirAnalyses *a, MirBodyId id) {
    return a->reuse->items[id].hit[phase(a)];
}

/** @brief Save local proofs before validity-sensitive reads are considered. */
void mirRecordRanges(MirAnalyses *a, MirBody *fn, const MirCheckProof *proofs) {
    Item *s = &a->reuse->items[fn->id];
    char *bytes = arenaAlloc(a->moduleIR->arena, s->instructionCount + 1);
    for (size_t i = 0; i < s->instructionCount; ++i)
        bytes[i] = (char)proofs[s->code[i]->uid];
    s->next[phase(a)] = (Bytes){bytes, s->instructionCount};
}

/* Intern the same persistent tails as the production solver. A run of new
 * nodes is followed by the index of an already encoded tail. Zero is empty.
 * This bounds storage by the number of distinct set nodes and positions,
 * including procedures with thousands of roots live across a long block. */
typedef struct Tail {
    MirSet set;
    size_t id;
    struct Tail *next;
} Tail;

/** @brief Rebuild live sets in the current pool after matching the root layout. */
bool mirReplayRoots(MirAnalyses *a, MirBody *fn, bool plan, MirSetPool *pool, size_t width,
                    const Buf *layout, MirSet *sets, size_t n) {
    Item *s = &a->reuse->items[fn->id];
    Pass pass = plan ? ROOTS : FACTS;
    Bytes in = s->old[pass];
    if (!s->local || !in.data || count(&in) != width || count(&in) != layout->len ||
        in.len < layout->len ||
        (layout->len && memcmp(take(&in, layout->len), layout->data, layout->len))) return false;
    size_t nodes = count(&in), used = 0;
    if (nodes > in.len || nodes > SIZE_MAX / sizeof(MirSet) - 1) return false;
    MirSet *tails = arenaAlloc(a->moduleIR->arena, (nodes + 1) * sizeof *tails);
    tails[0] = NULL;
    for (size_t j = 0; j < n; ++j) {
        size_t size = count(&in);
        if (size > nodes - used) return false;
        for (size_t k = 1; k <= size; ++k) {
            size_t id = count(&in);
            if (id >= width) {
                if (!plan || id - width >= s->instructionCount) return false;
                id = width + s->code[id - width]->uid;
            }
            tails[used + k] = mirOne(pool, id);
        }
        size_t id = count(&in);
        if (id > used) return false;
        MirSet row = tails[id];
        for (size_t k = size; k > 0; --k)
            tails[used + k] = row = mirUnion(row, tails[used + k]);
        sets[j] = row;
        used += size;
    }
    if (in.len || used != nodes) return false;
    reused(s, pass);
    return true;
}

/** @brief Save live sets with shared tails and body-local temporary IDs. */
void mirRecordRoots(MirAnalyses *a, MirBody *fn, bool plan, size_t width, const Buf *layout,
                    const MirSet *sets, size_t n) {
    Item *s = &a->reuse->items[fn->id];
    Arena scratch;
    arenaInit(&scratch, 4096);
    size_t capacity = n + 1;
    Tail **table = arenaAllocZero(&scratch, capacity * sizeof *table);
    size_t nodes = 0;
    Buf encoded;
    bufInit(&encoded, &scratch);
    for (size_t j = 0; j < n; ++j) {
        MirSet p = sets[j];
        size_t start = nodes, tail = 0;
        while (p) {
            size_t bucket = ((uintptr_t)p / sizeof(void *)) % capacity;
            Tail *entry = table[bucket];
            while (entry && entry->set != p) entry = entry->next;
            if (entry) { tail = entry->id; break; }
            Tail *fresh = arenaAlloc(&scratch, sizeof *fresh);
            *fresh = (Tail){p, ++nodes, table[bucket]};
            table[bucket] = fresh;
            p = p->rest;
        }
        number(&encoded, nodes - start);
        for (MirSet x = sets[j]; x != p; x = x->rest) {
            size_t id = x->id;
            if (plan && id >= width) id = width + a->reuse->ordinal[id - width];
            number(&encoded, id);
        }
        number(&encoded, tail);
    }
    Buf b;
    bufInit(&b, a->moduleIR->arena);
    number(&b, width);
    number(&b, layout->len);
    if (layout->len) bufPutn(&b, layout->data, layout->len);
    number(&b, nodes);
    if (encoded.len) bufPutn(&b, encoded.data, encoded.len);
    arenaReset(&scratch);
    s->next[plan ? ROOTS : FACTS] = (Bytes){b.data, b.len};
}

#include "reuse_lifetime.inc"
