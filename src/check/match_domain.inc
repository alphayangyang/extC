/* Pattern producers submit closed intervals in increasing key order.
 * Flipping bit 63 on sign-extended integers preserves signed ordering.
 * No operation below needs an endpoint one past UINT64_MAX. */

/** @brief Order by lower endpoint and then by source position for diagnostics. */
static int regionOrder(const void *a, const void *b) {
    const MatchRegion *x = a, *y = b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    if (x->bytes && y->bytes) {
        int order = memcmp(x->bytes, y->bytes, x->lo);
        if (order) return order;
    }
    return (x->span.begin > y->span.begin) - (x->span.begin < y->span.begin);
}

/** @brief Present a key using its source signedness. */
static const char *regionName(Checker *c, const MatchDomain *d, uint64_t key) {
    if (d->kind == MATCH_BOOLEAN) return key ? "true" : "false";
    return d->bias ? arenaPrintf(c->arena, "%lld", (long long)(key ^ d->bias)) :
                     arenaPrintf(c->arena, "%llu", (unsigned long long)key);
}

/** @brief Resolve literals or named constants without evaluating user code at runtime. */
static bool patternKey(Checker *c, Type *type, MatchDomain *d, PatternBound b, uint64_t *key) {
    Expr *e = b.value;
    int line = e->line;
    uint64_t magnitude = 0;
    bool negative = b.negative;
    if (e->kind == EX_IDENT) {
        Sym *s = lookup(c, e->u.ident.name);
        if (!s || !s->declConst || !s->moduleSlot || !s->moduleSlot->init) {
            ckErrorAt(c, line, b.span, NULL, "pattern `%s` must be a compile-time constant", e->u.ident.name);
            return false;
        }
        Type *t = checkExpr(c, e);
        if (!t || ttIsError(t)) return false;
        Expr *init = s->moduleSlot->init;
        if (type->scalarBase || t->scalarBase) {
            if (!ttEquals(type, t) || negative) goto incompatible;
            while (init->kind == EX_CONV && init->type && init->type->scalarBase && !planCallee(init))
                init = init->u.conv.operand;
            t = t->scalarBase;
        }
        if (ttIs(t, "bool")) {
            CxFoldEnv env = planStaticEnv(c->arena);
            long double value;
            if (d->kind != MATCH_BOOLEAN || negative || cxStaticNumber(&env, init, &value))
                goto incompatible;
            *key = !!value;
            return true;
        }
        if (!ttIsInteger(t)) goto incompatible;
        if (init->kind == EX_INT) e = init;
        else {
            CxFold f = planFoldInteger(c->arena, init);
            if (f.status != CXF_OK) {
                ckErrorAt(c, line, b.span, NULL, "cannot evaluate integer pattern at compile time");
                return false;
            }
            uint64_t n = cxNormalizeValue(f.value.v, ttIntBits(t), ttIntSigned(t));
            bool signedNegative = ttIntSigned(t) && (int64_t)n < 0;
            negative ^= signedNegative;
            magnitude = signedNegative ? 0 - n : n;
        }
    }
    if (d->kind == MATCH_BOOLEAN) {
        if (b.negative || e->kind != EX_BOOL) goto incompatible;
        *key = e->u.bval;
        return true;
    }
    if (e->kind == EX_INT) magnitude = (uint64_t)e->u.ival;
    else if (e->kind != EX_IDENT) goto incompatible;
    if (magnitude > (negative ? d->bias - d->first : d->last - d->bias)) {
        ckErrorAt(c, line, b.span, NULL, "pattern constant is outside the range of %s", typeStr(c, type));
        return false;
    }
    *key = negative ? d->bias - magnitude : d->bias + magnitude;
    return true;
incompatible:
    ckErrorAt(c, line, b.span, NULL, "expected a %s pattern", typeStr(c, type));
    return false;
}

/** @brief Validate the entire domain before any dispatch optimizations. */
static bool checkRegions(Checker *c, MatchDomain *d, KeySet allowed, int line) {
    MatchRegion *regions = (MatchRegion *)d->regions.data;
    if (d->regions.len > 1) qsort(regions, d->regions.len, sizeof *regions, regionOrder);
    if (d->kind == MATCH_BYTES) {
        for (size_t j = 1; j < d->regions.len; j++) {
            MatchRegion *r = regions + j;
            if (r->lo != r[-1].lo || memcmp(r->bytes, r[-1].bytes, r->lo)) continue;
            ckErrorAt(c, r->line, r->span, arenaPrintf(c->arena, "First matched on line %d.", r[-1].line),
                      "duplicate byte string pattern");
            return false;
        }
        if (d->fallback == SIZE_MAX) ckError(c, line, NULL, "byte patterns require a final wildcard");
        return d->fallback != SIZE_MAX;
    }
    /* The interval planner only sees real gaps. Fill a gap containing
     * no valid key into an adjacent arm, after checking each pattern for
     * an inhabited lower endpoint. No fictitious fallthrough is needed. */
    bool complete = false, gap = false;
    uint64_t next = d->first, missing = 0;
    for (size_t j = 0; j < d->regions.len; j++) {
        MatchRegion *r = regions + j;
        if (j && r->lo <= r[-1].hi) {
            MatchRegion *later = r->span.begin > r[-1].span.begin ? r : r - 1;
            MatchRegion *prior = later == r ? r - 1 : r;
            ckErrorAt(c, later->line, later->span,
                      arenaPrintf(c->arena, "The pattern on line %d also covers this value.", prior->line),
                      "overlapping patterns at %s", regionName(c, d, r->lo));
            return false;
        }
        if (r->lo > next) {
            uint64_t key = next;
            if (allowed && !keysFirst(allowed, next, r->lo - 1, &key)) r->lo = next;
            else if (!gap) { gap = true; missing = key; }
        }
        if (r->hi == d->last) complete = true;
        else next = r->hi + 1;
    }
    if (!complete) {
        uint64_t key = next;
        if (allowed && d->regions.len && !keysFirst(allowed, next, d->last, &key))
            regions[d->regions.len - 1].hi = d->last;
        else if (!gap) { gap = true; missing = key; }
    }
    if (gap && d->fallback == SIZE_MAX) {
        ckError(c, line, "Add the missing cases or a final `_` arm.",
                "`match` does not handle %s", regionName(c, d, missing));
        return false;
    }
    return true;
}

/** @brief Only a byte view supplies a sequence of raw byte keys. */
static bool byteSubject(Type *t) {
    return t && ttIsViewType(t) && t->targs.len == 1 && ttIs(*(Type **)vecAt(&t->targs, 0), "u8");
}

/** @brief Only a checked, forwarded equality permits byte dispatch.
 * An arbitrary user comparison may normalize, observe state or trap. */
static bool byteEquality(Type *t) {
    if (!t || !t->sdef || !t->sdef->derived || t->sdef->typeParams.len) return false;
    for (size_t k = 0; k < t->sdef->methods.len; ++k) {
        FuncDef *f = *(FuncDef **)vecAt(&t->sdef->methods, k);
        if (f->fromRepresentation && !f->isPrivate && !strcmp(f->name, "==")) return true;
    }
    return false;
}

/** @brief Keep exact bytes for coverage and the original literal for MIR. */
static bool bytePattern(Checker *c, PatternAtom *a, MatchRegion *r) {
    Expr *e = a->lo.value;
    if (e->kind == EX_IDENT) {
        Sym *s = lookup(c, e->u.ident.name);
        if (s && s->declConst && s->moduleSlot && s->moduleSlot->init && byteSubject(checkExpr(c, e)))
            e = s->moduleSlot->init;
    }
    if (e->kind != EX_STR || a->lo.negative || a->hi.value) {
        ckErrorAt(c, r->line, r->span, NULL, "expected an exact byte string pattern");
        return false;
    }
    r->literal = e->u.str.text;
    unsigned char *data = arenaAlloc(c->arena, strlen(r->literal) + 1);
    r->lo = r->hi = lexStringBytes(c->ctx, r->literal, data);
    r->bytes = data;
    return true;
}

/** @brief Only fold side-effect-free subjects, after checking even the unreachable arms. */
static size_t constantArm(Checker *c, MatchDomain *d, Expr *e) {
    uint64_t key;
    unsigned char *data = NULL;
    if (e->kind == EX_IDENT && d->kind != MATCH_BYTES) {
        Sym *s = lookup(c, e->u.ident.name);
        if (!s || !s->declConst || !s->moduleSlot || !s->moduleSlot->init) return SIZE_MAX;
        e = s->moduleSlot->init;
    }
    while (e->kind == EX_CONV && e->type && e->type->scalarBase && !planCallee(e))
        e = e->u.conv.operand;
    if (d->kind == MATCH_BYTES && e->kind == EX_STR) {
        data = arenaAlloc(c->arena, strlen(e->u.str.text) + 1);
        key = lexStringBytes(c->ctx, e->u.str.text, data);
    } else if (d->kind == MATCH_BOOLEAN && e->kind == EX_BOOL) key = e->u.bval;
    else if (d->kind == MATCH_INTEGER && e->kind == EX_INT) key = (uint64_t)e->u.ival ^ d->bias;
    else if (d->kind == MATCH_INTEGER && e->kind == EX_UN && !strcmp(e->u.un.op, "-") &&
             e->u.un.operand->kind == EX_INT && !planCallee(e) && !planNeedOp(e))
        key = (0 - (uint64_t)e->u.un.operand->u.ival) ^ d->bias;
    else return SIZE_MAX;
    for (size_t j = 0; j < d->regions.len; j++) {
        MatchRegion *r = vecAt(&d->regions, j);
        if (key >= r->lo && key <= r->hi && (!data || !memcmp(r->bytes, data, key))) return r->arm;
    }
    return d->fallback;
}

typedef struct PendingPatterns {
    struct PendingPatterns *next;
    MatchDomain *domain;
    Type *type;
    KeySet allowed;
    Ctx *ctx;
    Expr *subject;
    int line;
} PendingPatterns;

/* Keep source tokens intact. A shared generic match may need a different
 * literal parser in each specialization. */
static int frozenKey(Checker *c, Type *type, PatternBound b) {
    if (b.negative && !exprNumberToken(b.value)) return -1;
    if (b.value->kind == EX_IDENT) {
        Sym *s = lookup(c, b.value->u.ident.name);
        if (!s || !s->moduleSlot || !s->moduleSlot->isComptime || s->mut ||
            !ttEquals(s->type, type)) return -1;
        return planCtBinding(s->moduleSlot);
    }
    if (b.value->kind != EX_STR && !exprNumberToken(b.value)) return -1;
    Expr *site = exprClone(c->arena, b.value);
    if (b.negative) site = exprAtUse(exprUnNew(c->arena, "-", site, site->line), b.value);
    bool outer = c->inComptime;
    c->inComptime = false;
    Type *result = ckParseLiteral(c, type, site, site);
    c->inComptime = outer;
    if (!result || ttIsError(result)) return -1;
    return planCtSite(site);
}

/* The language-level key order is independent of host signedness. */
static bool readKey(int job, uint64_t bias, uint64_t *out) {
    size_t size = 0;
    const unsigned char *bytes = planCtResult(job, &size);
    if (!bytes || !size || size > 8) return false;
    uint64_t bits = 0;
    for (size_t j = 0; j < size; ++j) bits |= (uint64_t)bytes[j] << (8*j);
    *out = cxNormalizeValue(bits, (int)size * 8, bias != 0) ^ bias;
    return true;
}

/* Normalize once, regardless of which endpoints required build jobs.
 * Compare before subtracting to keep zero and UINT64_MAX well-defined. */
static bool closeRegion(Checker *c, Type *type, MatchRegion *r, KeySet allowed) {
    if (!r->range) r->hi = r->lo;
    if (r->hi < r->lo || (r->upperOpen && r->hi == r->lo)) {
        ckErrorAt(c, r->line, r->span, NULL, "empty or reversed pattern range");
        return false;
    }
    if (r->upperOpen) r->hi--;
    r->upperOpen = false;
    if (allowed && !keysFirst(allowed, r->lo, r->hi, &r->lo)) {
        ckErrorAt(c, r->line, r->span, NULL, "pattern matches no value of '%s'", typeStr(c, type));
        return false;
    }
    return true;
}

/** @brief A direct byte-sequence value has one length and one payload.
 * Reuse the validated buffer until the program has been emitted. */
static bool readByteKey(int job, uint64_t *length, const unsigned char **value) {
    size_t n = 0;
    const unsigned char *p = planCtResult(job, &n);
    if (!p || n < 4) return false;
    uint32_t size = 0;
    for (unsigned j = 0; j < 4; ++j) size |= (uint32_t)p[j] << (8*j);
    if (n - 4 != size) return false;
    *value = p + 4;
    *length = size;
    return true;
}

Ctx *checkFrozenPatterns(TypeTable *tt) {
    for (PendingPatterns *p = tt->patterns; p; p = p->next) {
        Checker c = {.ctx = p->ctx, .arena = tt->arena, .tt = tt};
        MatchDomain *d = p->domain;
        for (size_t k = 0; k < d->regions.len; ++k) {
            MatchRegion *r = vecAt(&d->regions, k);
            if (!r->frozen && !r->frozenHi) continue;
            if (d->kind == MATCH_BYTES) {
                if (!readByteKey(r->frozen - 1, &r->lo, &r->bytes)) {
                    ckErrorAt(&c, r->line, r->span, NULL, "invalid byte pattern key");
                    return c.ctx;
                }
                r->hi = r->lo;
                continue;
            }
            if ((r->frozen && !readKey(r->frozen - 1, d->bias, &r->lo)) ||
                (r->frozenHi && !readKey(r->frozenHi - 1, d->bias, &r->hi))) {
                ckErrorAt(&c, r->line, r->span, NULL, "invalid pattern key for '%s'", typeStr(&c, p->type));
                return c.ctx;
            }
            if (!closeRegion(&c, p->type, r, p->allowed)) return c.ctx;
            r->frozen = r->frozenHi = 0;
        }
        if (!checkRegions(&c, d, p->allowed, p->line)) return c.ctx;
        d->pending = false;
        int source = planCtSite(p->subject);
        if (p->subject->kind == EX_IDENT) {
            GlobalDef *binding = planStaticBinding(p->subject).moduleSlot;
            if (binding && binding->isComptime && !binding->mut) source = planCtBinding(binding);
        }
        uint64_t key;
        const unsigned char *bytes = NULL;
        if (source >= 0 && (d->kind == MATCH_BYTES ? readByteKey(source, &key, &bytes)
                                                    : readKey(source, d->bias, &key))) {
            d->selected = d->fallback;
            for (size_t k = 0; k < d->regions.len; ++k) {
                MatchRegion *r = vecAt(&d->regions, k);
                if (r->lo <= key && key <= r->hi && (!bytes || !memcmp(bytes, r->bytes, key))) {
                    d->selected = r->arm;
                    break;
                }
            }
        } else if (p->subject->kind != EX_IDENT && p->subject->kind != EX_CONV)
            d->selected = constantArm(&c, d, p->subject);
    }
    tt->patterns = NULL;
    return NULL;
}

/** @brief Produce a checked domain. Only the producer needs to understand the source type. */
bool ckMatchInstance(Checker *c, Expr *subject, Vec *arms, Type *type, int line) {
    Type *base = type && type->scalarBase ? type->scalarBase : type;
    if (type && type->scalarBase && !ckDerivedUse(c, type, subject, line, DERIVE_MATCH)) return false;
    bool nominalBytes = byteEquality(type);
    bool bytes = nominalBytes || byteSubject(type);
    if (!bytes && (!base || base->kind != TY_BUILTIN || (!ttIsInteger(base) && !ttIs(base, "bool")))) {
        ckError(c, line, NULL, "expected an integer, boolean or slice<u8> match subject");
        return false;
    }
    MatchDomain *d = arenaAllocZero(c->arena, sizeof *d);
    vecInit(&d->regions, c->arena, sizeof(MatchRegion));
    d->fallback = SIZE_MAX;
    d->kind = bytes ? MATCH_BYTES : ttIs(base, "bool") ? MATCH_BOOLEAN : MATCH_INTEGER;
    KeySet allowed = NULL;
    if (d->kind != MATCH_BYTES) {
        ValueDomain full = ttIntegerSpace(base);
        d->bias = full.bias;
        d->first = full.first;
        d->last = full.last;
        if (type->scalarBase && type->valueDomain) allowed = type->valueDomain->allowed;
    }
    for (size_t j = 0; j < arms->len; j++) {
        MatchArm *arm = *(MatchArm **)vecAt(arms, j);
        if (arm->invalidImport) {
            ckErrorAt(c, arm->line, arm->nameSpan, "Use a qualified public constant.",
                      "pattern constant is private or ambiguous in opened modules");
            return false;
        }
        if (arm->variantOnly) {
            ckErrorAt(c, arm->line, arm->nameSpan, NULL, "`if let` and `while let` require an enum variant");
            return false;
        }
        if (arm->wildcard) {
            if (j + 1 != arms->len) {
                ckErrorAt(c, arm->line, arm->nameSpan, NULL, "`_` must be the last arm");
                return false;
            }
            d->fallback = j;
            continue;
        }
        if (arm->binds.len) {
            ckErrorAt(c, arm->line, arm->nameSpan, NULL, "a scalar pattern has no payload");
            return false;
        }
        PatternAtom name = {0};
        if (!arm->patterns.len) {
            if (!arm->constant) {
                ckErrorAt(c, arm->line, arm->nameSpan, NULL, "expected a constant pattern");
                return false;
            }
            name.lo = (PatternBound){arm->constant, arm->nameSpan, false};
        }
        size_t count = arm->patterns.len ? arm->patterns.len : 1;
        for (size_t k = 0; k < count; k++) {
            PatternAtom *atom = arm->patterns.len ? vecAt(&arm->patterns, k) : &name;
            MatchRegion r = {.arm = j, .line = atom->lo.value->line, .span = atom->lo.span};
            if (d->kind == MATCH_BYTES) {
                if (nominalBytes) {
                    if (atom->hi.value || atom->lo.negative) {
                        ckErrorAt(c, r.line, r.span, NULL, "expected an exact byte string pattern");
                        return false;
                    }
                    r.frozen = frozenKey(c, type, atom->lo) + 1;
                    if (r.frozen) d->pending = true;
                    else if (!ckDerivedUse(c, type, subject, r.line, DERIVE_MATCH)) return false;
                }
                if (!r.frozen && !bytePattern(c, atom, &r)) return false;
                *(MatchRegion *)vecPush(&d->regions) = r;
                continue;
            }
            if (type->scalarBase) r.frozen = frozenKey(c, type, atom->lo) + 1;
            if (!r.frozen && !patternKey(c, type, d, atom->lo, &r.lo)) return false;
            if (atom->hi.value) {
                r.range = true;
                r.upperOpen = !atom->inclusive;
                r.span.end = atom->hi.span.end;
                if (d->kind == MATCH_BOOLEAN) {
                    ckErrorAt(c, r.line, r.span, NULL, "boolean patterns cannot be ranges");
                    return false;
                }
                if (type->scalarBase) r.frozenHi = frozenKey(c, type, atom->hi) + 1;
                if (!r.frozenHi && !patternKey(c, type, d, atom->hi, &r.hi)) return false;
            }
            if (r.frozen || r.frozenHi) d->pending = true;
            else if (!closeRegion(c, type, &r, allowed)) return false;
            *(MatchRegion *)vecPush(&d->regions) = r;
        }
    }
    if (d->pending && bytes && d->fallback == SIZE_MAX) {
        ckError(c, line, NULL, "byte patterns require a final wildcard");
        return false;
    }
    if (d->pending) {
        PendingPatterns *p = arenaAlloc(c->arena, sizeof *p);
        *p = (PendingPatterns){c->tt->patterns, d, type, allowed, c->ctx, subject, line};
        c->tt->patterns = p;
        d->selected = SIZE_MAX;
    } else {
        if (!checkRegions(c, d, allowed, line)) return false;
        d->selected = constantArm(c, d, subject);
    }
    d->keyType = type->name;
    d->next = planMatchDomain(subject);
    planSetMatchDomain(subject, d);
    return true;
}
