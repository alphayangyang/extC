/* Internal to reuse.c. These results are valid only for the current body
 * projection plus the additional stage inputs checked below. */

/** @brief Restore the sequence of field-table growth, including recursive
 * calls. No process-specific string ID or callee slot is serialized. */
void mirReplayFields(MirAnalyses *a, MirBodyId id, size_t limit,
                     const char ***fields, MirFieldWaves *waves) {
    Item *s = &a->reuse->items[id];
    s->paths.len = 0;
    s->next[FIELDS] = (Bytes){"", 0};
    if (!s->closed || !s->old[FIELDS].data) return;
    Bytes in = s->old[FIELDS];
    size_t n = 1;
    while (in.len) {
        if (++n > limit || count(&in) == SIZE_MAX) return;
        size_t length = count(&in);
        const char *p = take(&in, length);
        if (!p || !length || p[length - 1]) return;
    }
    Arena *arena = a->moduleIR->arena;
    /* prepare may intern one more path. Match intern's geometric capacity. */
    size_t capacity = 1;
    while (capacity < n) capacity *= 2;
    const char **names = arenaAlloc(arena, capacity * sizeof *names);
    size_t *wave = arenaAlloc(arena, n * sizeof *wave);
    names[0] = (*fields)[0];
    wave[0] = 0;
    in = s->old[FIELDS];
    for (size_t k = 1; k < n; ++k) {
        wave[k] = count(&in);
        size_t length = count(&in);
        names[k] = take(&in, length);
    }
    *fields = names;
    *waves = (MirFieldWaves){wave, n};
    reused(s, FIELDS);
}

/** @brief Append paths discovered in one round or discard an incomplete table. */
void mirRecordFields(MirAnalyses *a, MirBodyId id, size_t wave, size_t before,
                     size_t after, const char **fields) {
    Item *s = &a->reuse->items[id];
    Buf *b = &s->paths;
    if (!fields) {
        /* An incomplete table cannot certify that no further path exists. */
        b->len = 0;
        s->next[FIELDS] = (Bytes){0};
        return;
    }
    if (!b->data) bufInit(b, a->moduleIR->arena);
    for (size_t j = before; j < after; ++j) {
        number(b, wave);
        size_t length = strlen(fields[j]) + 1;
        number(b, length);
        bufPutn(b, fields[j], length);
    }
}

/** @brief The actual stage inputs are versioned alongside the local key.
 * An unchanged caller may have different aliases or holder relationships.
 * Always compare the current substituted facts, including recursive callees. */
static bool proofInput(MirAnalyses *a, MirBody *fn, Pass pass, Buf *b, Bytes *in) {
    Item *s = &a->reuse->items[fn->id];
    *in = s->old[pass];
    return s->local && in->len > b->len && !memcmp(take(in, b->len), b->data, b->len);
}

/** @brief Serialize an ordered set of body-local reference sites. */
static void putSites(Buf *out, MirSet sites) {
    number(out, mirCount(sites));
    for (; sites; sites = sites->rest) number(out, sites->id);
}

/** @brief Decode only valid local sites. Prepending in reverse avoids
 * repeatedly rebuilding large prefixes of the same interned set. */
static bool readSites(Bytes *in, const MirFacts *f, size_t *ids, MirSet *row) {
    size_t n = count(in);
    if (n > f->siteCount) return false;
    for (size_t i = 0; i < n; ++i) {
        ids[i] = count(in);
        if (ids[i] >= f->siteCount || (i && ids[i] <= ids[i - 1])) return false;
    }
    MirSet out = NULL;
    while (n) mirInclude(&out, mirOne(f->pool, ids[--n]));
    *row = out;
    return true;
}

/** @brief Each exit's reachable graph has different strong updates. Include
 * only rows visited by inferExit, with their field ordinals. Never combine
 * mutually exclusive paths or substitute a union of different exits. */
bool mirReplayEscapes(MirAnalyses *a, MirBody *fn, const MirFacts *f, MirRegion *sites,
                      MirRegionExit *exits, Buf *b) {
    if (f->siteCount < 2 || !f->exitCount) return false;
    bool graph = false;
    for (size_t k = 0; k < f->exitCount; ++k)
        if (mirCount(f->exits[k].live) > 1) graph = true;
    if (!graph) return false;
    Arena *arena = a->moduleIR->arena;
    bufInit(b, arena);
    number(b, f->siteCount);
    number(b, f->width);
    number(b, f->exitCount);
    putSites(b, f->params);
    putSites(b, f->projectionSites);
    for (MirSet s = f->projectionSites; s; s = s->rest) number(b, f->projections[s->id].parameter);
    for (size_t k = 0; k < f->exitCount; ++k) {
        const MirExit *x = &f->exits[k];
        putSites(b, x->result);
        putSites(b, x->live);
        size_t e = 0;
        for (MirSet s = x->live; s; s = s->rest) {
            while (e < x->edgeCount && x->edges[e].site == s->id) {
                number(b, x->edges[e].field + 1);
                putSites(b, x->edges[e++].targets);
            }
            number(b, 0);
        }
    }
    Bytes in;
    if (!proofInput(a, fn, ESCAPE, b, &in)) return false;
    size_t *ids = arenaAlloc(arena, f->siteCount * sizeof *ids);
    MirRegionExit *old = arenaAllocZero(arena, f->exitCount * sizeof *old);
    for (size_t k = 0; k < f->exitCount; ++k) {
        if (!readSites(&in, f, ids, &old[k].viaResult)) return false;
        MirSet *owners = arenaAllocZero(arena, f->siteCount * sizeof *owners);
        old[k].viaParams = owners;
        for (size_t id; (id = count(&in)) != 0;) {
            if (id > f->siteCount || !readSites(&in, f, ids, &owners[id - 1])) return false;
        }
    }
    if (in.len) return false;
    for (size_t k = 0; k < f->exitCount; ++k) {
        exits[k] = old[k];
        for (MirSet s = old[k].viaResult; s; s = s->rest) sites[s->id].viaResult = true;
        for (size_t j = 0; j < f->siteCount; ++j)
            mirInclude(&sites[j].viaParams, old[k].viaParams[j]);
    }
    reused(&a->reuse->items[fn->id], ESCAPE);
    return true;
}

/** @brief Save exit-specific parameter and return closures. */
void mirRecordEscapes(MirAnalyses *a, MirBody *fn, const MirFacts *f,
                      const MirRegionExit *exits, Buf *b) {
    for (size_t k = 0; k < f->exitCount; ++k) {
        putSites(b, exits[k].viaResult);
        for (size_t j = 0; j < f->siteCount; ++j) {
            if (!exits[k].viaParams[j]) continue;
            number(b, j + 1);
            putSites(b, exits[k].viaParams[j]);
        }
        number(b, 0);
    }
    a->reuse->items[fn->id].next[ESCAPE] = (Bytes){b->data, b->len};
}

/** @brief Exactly the pass boundary at constraints.c:propagate. Calls have
 * been mapped through current argument roots. Lifetime selection and the
 * actual borrow checks still use today's constraints and lexical parents. */
static void putDemand(Buf *b, const MirRequirement *q) {
    number(b, q->lexical + 1);
    putSites(b, q->roots);
    number(b, q->result);
    number(b, q->gaps);
}

/** @brief Check the full unpropagated graph before applying a lifetime solution. */
bool mirReplayLifetimes(MirAnalyses *a, MirBody *fn, const MirFacts *f, MirRequirement *q, Buf *b) {
    bool held = false;
    for (size_t j = 0; j < f->siteCount; ++j) if (q[j].holders) { held = true; break; }
    if (!held) return false;
    Arena *arena = a->moduleIR->arena;
    bufInit(b, arena);
    number(b, f->siteCount);
    for (size_t j = 0; j < f->siteCount; ++j) {
        putSites(b, q[j].holders);
        putDemand(b, &q[j]);
    }
    Bytes in;
    if (!proofInput(a, fn, LIFETIME, b, &in)) return false;
    size_t *ids = arenaAlloc(arena, f->siteCount * sizeof *ids);
    typedef struct { size_t scope, result, gaps; MirSet roots; } Solution;
    Solution *solved = arenaAlloc(arena, f->siteCount * sizeof *solved);
    for (size_t j = 0; j < f->siteCount; ++j) {
        Solution *s = solved + j;
        s->scope = count(&in);
        if (s->scope > fn->parents.len || !readSites(&in, f, ids, &s->roots)) return false;
        s->result = count(&in);
        s->gaps = count(&in);
        if (s->result > 1 || s->gaps > UINT32_MAX || s->gaps == SIZE_MAX) return false;
    }
    if (in.len) return false;
    for (size_t j = 0; j < f->siteCount; ++j) {
        q[j].lexical = solved[j].scope - 1;
        q[j].roots = solved[j].roots;
        q[j].result = solved[j].result;
        q[j].gaps = (unsigned)solved[j].gaps;
    }
    reused(&a->reuse->items[fn->id], LIFETIME);
    return true;
}

/** @brief Save the fixed point before choosing concrete storage. */
void mirRecordLifetimes(MirAnalyses *a, MirBody *fn, const MirFacts *f,
                        const MirRequirement *q, Buf *b) {
    for (size_t j = 0; j < f->siteCount; ++j) putDemand(b, &q[j]);
    a->reuse->items[fn->id].next[LIFETIME] = (Bytes){b->data, b->len};
}

/** @brief Guard only the per-owner state-machine pass. Initialization of
 * reserved storage and all current callee summaries have already been checked.
 * Never restore permission from the resource type or function name alone. */
bool mirReplayOwners(MirAnalyses *a, MirBody *fn, Vec *names, MirActivity *out, Buf *b) {
    MirModule *m = a->moduleIR;
    const MirFacts *f = mirFacts(a, fn->id);
    const MirConstraints *constraints = a->constraints ? a->constraints[fn->id] : NULL;
    if (!f || f->limit || !constraints) return false;
    Item *s = &a->reuse->items[fn->id];
    const MirBlockControl *control = mirControl(a, fn->id)->blocks;
    bufInit(b, m->arena);
    number(b, names->len);
    for (size_t k = 0; k < names->len; ++k) name(b, *(const char **)vecAt(names, k));
    number(b, f->siteCount);
    for (size_t k = 0; k < f->siteCount; ++k) {
        const MirSite *site = &f->sites[k];
        size_t ordinal = site->uid < m->instructionCount ? a->reuse->ordinal[site->uid] : SIZE_MAX;
        number(b, ordinal < s->instructionCount && s->code[ordinal]->uid == site->uid ? ordinal + 1 : 0);
        number(b, site->producer);
        number(b, constraints->sites[k].selected + 1);
        putSites(b, f->writes[k]);
    }
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        const MirBlockControl *c = &control[k];
        number(b, c->stop ? c->stop->id + 2 : c->reached);
    }
    for (size_t k = 0; k < s->instructionCount; ++k) {
        MirInst *i = s->code[k];
        const MirProvenance *p = mirProvenance(a, i->uid);
        number(b, p ? p->opaque + 1 : 0);
        if (p) putSites(b, p->sources);
        if (i->opcode == MIR_CALL) {
            MirBodyId id = mirCallee(m, i);
            number(b, id < m->bodies.len && a->facts[id].effects.activates);
        }
        const MirUseOrigin *use = i->uid < a->origins->uses.len ? vecAt(&a->origins->uses, i->uid) : NULL;
        number(b, use ? use->form + 1 : 0);
        if (use) {
            number(b, use->store);
            number(b, use->swapPosition);
        }
    }
    Bytes in;
    if (!proofInput(a, fn, OWNERS, b, &in) || in.len != fn->blocks.len + names->len) return false;
    const uint8_t *tests = (const uint8_t *)take(&in, fn->blocks.len);
    for (size_t j = 0; j < fn->blocks.len; ++j)
        if (tests[j] > MIR_MAYBE_LIVE) return false;
    Vec guarded;
    vecInit(&guarded, m->arena, sizeof(const char *));
    for (size_t k = 0; k < names->len; ++k) {
        if (in.data[k] == 1) *(const char **)vecPush(&guarded) = *(const char **)vecAt(names, k);
        else if (in.data[k]) return false;
    }
    out->tests = tests;
    out->names = (const char *const *)guarded.data;
    out->count = guarded.len;
    reused(s, OWNERS);
    return true;
}

/** @brief Encode successful activity tests and guarded owner names. */
void mirRecordOwners(MirAnalyses *a, MirBody *fn, Vec *names, MirActivity *out, Buf *b) {
    bufPutn(b, (const char *)out->tests, fn->blocks.len);
    size_t guarded = 0;
    for (size_t k = 0; k < names->len; ++k) {
        bool used = guarded < out->count && out->names[guarded] == *(const char **)vecAt(names, k);
        bufPutc(b, used);
        if (used) ++guarded;
    }
    a->reuse->items[fn->id].next[OWNERS] = (Bytes){b->data, b->len};
}
