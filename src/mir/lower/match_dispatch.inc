/** @brief Compare a checked key against an endpoint in the original type. */
static void keyBranch(Builder *b, MirPlace slot, MirTypeId type, const MatchDomain *domain,
                      const char *op, uint64_t key, MirBlock *hit, MirBlock *miss, int line) {
    MirInst *value = accessPlace(b, MIR_LOAD, line, slot, type);
    if (domain->kind == MATCH_BOOLEAN) {
        end(b, MIR_BRANCH, line, value, key ? hit : miss, key ? miss : hit);
        return;
    }
    MirInst *limit = emit(b, MIR_INT, line, NULL);
    limit->typeId = type;
    limit->data.integer = (int64_t)(key ^ domain->bias);
    MirInst *test = nativeBinary(b, line, op, value, limit);
    test->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    end(b, MIR_BRANCH, line, test, hit, miss);
}

/** @brief Share the ordered decision algorithm between scalar keys and byte lengths. */
typedef struct {
    MirPlace slot;
    MirTypeId id;
    const MatchDomain *domain;
    MirBlock **entries, *miss;
} Dispatch;

/** @brief Split large tables at a median boundary. Small leaves need only direct comparisons. */
static void orderedDispatch(Builder *b, Dispatch p, const MatchRegion *r, size_t n,
                            uint64_t lower, uint64_t upper, int line) {
    if (n > 4) {
        size_t k = n / 2;
        MirBlock *left = block(b, b->current->scope), *right = block(b, b->current->scope);
        keyBranch(b, p.slot, p.id, p.domain, "<", r[k].lo, left, right, r[k].line);
        b->current = left;
        orderedDispatch(b, p, r, k, lower, r[k].lo - 1, line);
        b->current = right;
        orderedDispatch(b, p, r + k, n - k, r[k].lo, upper, line);
        return;
    }
    for (size_t j = 0; j < n; j++, r++) {
        MirBlock *hit = p.entries[r->arm];
        if (lower < r->lo && r->lo != r->hi) {
            MirBlock *rest = block(b, b->current->scope);
            keyBranch(b, p.slot, p.id, p.domain, "<", r->lo, p.miss, rest, r->line);
            b->current = rest;
            lower = r->lo;
        }
        if (lower == r->lo && r->hi == upper) {
            jump(b, hit, line);
            return;
        }
        MirBlock *rest = j + 1 == n ? p.miss : block(b, b->current->scope);
        keyBranch(b, p.slot, p.id, p.domain, r->lo == r->hi ? "==" : "<=", r->hi, hit, rest, r->line);
        if (j + 1 == n) return;
        b->current = rest;
        if (lower == r->lo) lower = r->hi + 1;
    }
    jump(b, p.miss, line);
}

/** @brief Unwrap only a byte-observation domain checked in the front end.
 * Keep both source and pattern operands as ordinary MIR values. */
static MirInst *byteObservation(Builder *b, MirInst *value, int line) {
    if (!value || !mirPackedBlob(b->moduleIR, value->typeId)) return value;
    const MirField *field = mirRecord(b->moduleIR, value->typeId)->fields;
    MirPlace p = {MP_FIELD, {.key = field->name}, value, NULL};
    return accessPlace(b, MIR_LOAD, line, p, field->type);
}

static MirInst *byteEndpoint(Builder *b, Dispatch p, const MatchRegion *r) {
    if (r->frozen) {
        MirPlace key = buildPlace(b, r->frozen - 1);
        MirTypeId id = ((MirGlobal *)vecAt(&b->moduleIR->globals, key.globalId))->typeId;
        return byteObservation(b, accessPlace(b, MIR_LOAD, r->line, key, id), r->line);
    }
    MirInst *literal = emit(b, MIR_STRING, r->line, NULL);
    literal->data.string = r->literal;
    literal->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BYTES, .name = "slice",
        .element = mirType(b->moduleIR, p.id)->element});
    return literal;
}

/** @brief Both the symbolic runner and the final leaf compare the full
 * sequence, even when length and a distinguishing byte are already known. */
static void matchBytes(Builder *b, Dispatch p, const MatchRegion *r, MirBlock *yes, MirBlock *no) {
    MirInst *view = accessPlace(b, MIR_LOAD, r->line, p.slot, p.id);
    MirInst *key = byteEndpoint(b, p, r);
    MirInst *test = nativeBinary(b, r->line, "==", view, key);
    test->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    end(b, MIR_BRANCH, r->line, test, yes, no);
}

/** @brief Within an exact length, split lexicographic runs at a distinguishing byte.
 * Bound both the depth and the amount of compile-time prefix search. */
static void byteBucket(Builder *b, Dispatch p, const MatchRegion *r, size_t n, unsigned depth) {
    if (!r->lo) {
        jump(b, p.entries[r->arm], r->line);
        return;
    }
    if (n > 3 && depth < 12) {
        size_t pos = 0;
        while (pos < r->lo && pos < 256 && r->bytes[pos] == r[n - 1].bytes[pos]) pos++;
        if (pos < r->lo && pos < 256) {
            size_t k = 0;
            for (size_t j = 1; j < n; j++)
                if (r[j].bytes[pos] != r[j - 1].bytes[pos] && (j <= n / 2 || !k || n - j > k)) k = j;
            /* At the first differing byte the column is ordered. */
            MirInst *view = accessPlace(b, MIR_LOAD, r->line, p.slot, p.id);
            MirInst *idx = emit(b, MIR_INT, r->line, NULL);
            idx->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            idx->data.integer = (int64_t)pos;
            MirTypeId byte = mirType(b->moduleIR, p.id)->element;
            MirInst *item = accessPlace(b, MIR_LOAD, r->line, (MirPlace){MP_INDEX, {.key = NULL}, view, idx}, byte);
            MirInst *pivot = emit(b, MIR_INT, r->line, NULL);
            pivot->typeId = byte;
            pivot->data.integer = r[k].bytes[pos];
            MirInst *test = nativeBinary(b, r->line, "<", item, pivot);
            test->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
            MirBlock *left = block(b, b->current->scope), *right = block(b, b->current->scope);
            end(b, MIR_BRANCH, r->line, test, left, right);
            b->current = left;
            byteBucket(b, p, r, k, depth + 1);
            b->current = right;
            byteBucket(b, p, r + k, n - k, depth + 1);
            return;
        }
    }
    for (size_t j = 0; j < n; j++, r++) {
        MirBlock *rest = j + 1 == n ? p.miss : block(b, b->current->scope);
        matchBytes(b, p, r, p.entries[r->arm], rest);
        if (j + 1 < n) b->current = rest;
    }
}

/* Compare with a literal or a build result. Each block rereads only
 * the saved subject, never the expression that produced it. */
static void symbolicEndpoint(Builder *b, Dispatch p, const MatchRegion *r, bool upper,
                             const char *op, MirBlock *yes, MirBlock *no) {
    if (p.domain->kind == MATCH_BYTES) {
        matchBytes(b, p, r, yes, no);
        return;
    }
    int job = upper ? r->frozenHi : r->frozen;
    if (!job) {
        keyBranch(b, p.slot, p.id, p.domain, op, upper ? r->hi : r->lo, yes, no, r->line);
        return;
    }
    MirPlace key = buildPlace(b, job - 1);
    MirTypeId type = ((MirGlobal *)vecAt(&b->moduleIR->globals, key.globalId))->typeId;
    MirInst *raw = scalarBits(b, accessPlace(b, MIR_LOAD, r->line, key, type), r->line);
    MirInst *value = accessPlace(b, MIR_LOAD, r->line, p.slot, p.id);
    MirInst *test = nativeBinary(b, r->line, op, value, raw);
    test->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    end(b, MIR_BRANCH, r->line, test, yes, no);
}

/** @brief Keep all edges during analysis and in the runner, before user
 * literal keys exist. Only checked, ordered intervals reach the product. */
static void symbolicDispatch(Builder *b, Dispatch p, const MatchRegion *regions, size_t n, int line) {
    size_t scope = b->current->scope;
    for (size_t j = 0; j < n; ++j) {
        const MatchRegion *r = regions + j;
        MirBlock *miss = block(b, scope), *hit = p.entries[r->arm];
        if (!r->range) {
            symbolicEndpoint(b, p, r, false, "==", hit, miss);
        } else {
            MirBlock *upper = block(b, scope);
            symbolicEndpoint(b, p, r, false, "<", miss, upper);
            b->current = upper;
            symbolicEndpoint(b, p, r, true, r->upperOpen ? "<" : "<=", hit, miss);
        }
        b->current = miss;
    }
    if (p.miss) jump(b, p.miss, line);
    else projectionTrap(b, line, "incomplete build-time match");
}

/** @brief Build a local plan without mutating the checked regions shared by instances. */
static void dispatchDomain(Builder *b, const MatchDomain *d, MirPlace slot, MirTypeId id,
                           MirBlock **entries, int line) {
    Dispatch p = {slot, id, d, entries, d->fallback == SIZE_MAX ? NULL : entries[d->fallback]};
    const MatchRegion *r = (const MatchRegion *)d->regions.data;
    size_t n = d->regions.len, count = 0;
    if (d->pending) {
        symbolicDispatch(b, p, r, n, line);
        return;
    }
    if (!n) {
        jump(b, p.miss, line);
        return;
    }
    MatchRegion *groups = arenaAlloc(b->arena, n * sizeof *groups);
    if (d->kind != MATCH_BYTES) {
        for (size_t j = 0; j < n; j++) {
            MatchRegion *prev = count ? groups + count - 1 : NULL;
            if (prev && prev->arm == r[j].arm && prev->hi == r[j].lo - 1)
                prev->hi = r[j].hi;
            else groups[count++] = r[j];
        }
        orderedDispatch(b, p, groups, count, d->first, d->last, line);
        return;
    }
    MirBlock **buckets = arenaAlloc(b->arena, n * sizeof *buckets);
    for (size_t j = 0; j < n; j++) {
        if (j && r[j].lo == r[j - 1].lo) continue;
        groups[count] = r[j];
        groups[count].arm = count;
        buckets[count++] = block(b, b->current->scope);
    }
    if (count > 1 || n > 1 || !r->lo) {
        MirTypeId size = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
        MirInst *view = accessPlace(b, MIR_LOAD, line, slot, id);
        MirInst *len = accessPlace(b, MIR_LOAD, line, (MirPlace){MP_FIELD, {.key = "len"}, view, NULL}, size);
        MirPlace saved = local(arenaPrintf(b->arena, "$length%zu", len->uid));
        MirInst *save = accessPlace(b, MIR_STORE, line, saved, size);
        save->declaration = true;
        save->value = len;
        Dispatch lengths = {saved, size, d, buckets, p.miss};
        orderedDispatch(b, lengths, groups, count, 0, INT64_MAX, line);
    } else jump(b, buckets[0], line);
    size_t begin = 0;
    for (size_t j = 0; j < count; j++) {
        size_t stop = begin + 1;
        while (stop < n && r[stop].lo == r[begin].lo) stop++;
        b->current = buckets[j];
        byteBucket(b, p, r + begin, stop - begin, 0);
        begin = stop;
    }
}
