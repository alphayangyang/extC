/* A live Arena proves storage lifetime, not the right to keep using an old
 * descriptor. Carry the latter separately, over the same symbolic paths. */
#include "analysis_internal.h"
#include <string.h>

typedef MirInvalidation Ends;
/** @brief Cache whether an ordinary native call preserves the current borrow. */
typedef enum { READ_UNKNOWN, READ_BARRIER, READ_PASSIVE } ReadProof;
typedef struct {
    const MirFacts *facts;
    Ends *in;
    MirSet receiver, aliasSites;
    MirSet renewal; /* exact outgoing field, distinct from an entry invalidation */
    MirSet *aliases;
    const char **bindings;
    size_t formalCount;
    bool checkedForwarder, called, open, passiveCopy;
    ReadProof reader;
} State;

typedef struct {
    MirAnalyses *a;
    MirValidity *result;
    State *states;
    bool *guard, *tracked, *embedded;
    Vec projections; /* temporary reverse path, reused between use sites */
    MirBlock *storeBlock;
    MirInst **stores; /* local load id -> nearest store across passive operations */
    size_t storeCapacity;
} Solver;

/** @brief Control-flow joins retain both policies. Strict always wins. */
static bool mergeEnds(Ends *dst, Ends from) {
    bool grew = mirInclude(&dst->strict, from.strict);
    grew |= mirInclude(&dst->checked, from.checked);
    grew |= mirInclude(&dst->retired, from.retired);
    grew |= mirInclude(&dst->embedded, from.embedded);
    return grew;
}

/** @brief Translate a callee effect back to the backing sites at this call. */
static MirSet substitute(const State *target, const MirCallRegions *map, MirSet mask) {
    const MirFacts *f = target->facts;
    MirSet formal = mirUnion(f->params, f->projectionSites);
    MirSet result = mirSubstituteSites(mirIntersect(mask, formal), map->arguments, 0);
    /* A returned aggregate may forward a locally allocated, already
     * invalidated descriptor behind the caller's fresh proxy. */
    MirSet local = mirWithout(mask, formal);
    for (size_t k = 0; local && k < f->exitCount; k++)
        if (mirOverlaps(f->exits[k].live, local)) mirInclude(&result, map->result);
    return result;
}

/** @brief Expand a set of formal sites using witnesses from actual calls.
 * An exposed entry has no closed set of callers, so retain all candidates. */
static MirSet aliasSet(const State *s, MirSet mask) {
    MirSet result = mask;
    for (; mask && mask->id < s->formalCount; mask = mask->rest) {
        if (s->open) return mirUnion(result, s->aliasSites);
        mirInclude(&result, s->aliases[mask->id]);
    }
    return result;
}

/** @brief Transfer the relation between two formal paths only when some
 * invocation can supply them from the same site. A table of references
 * is separate from what those references point to. */
static void solveAliases(Solver *solver) {
    MirAnalyses *a = solver->a;
    MirModule *m = a->moduleIR;
    for (size_t j = 0; j < m->calls.len; j++) {
        const MirCallRegions *map = mirFlowCall(a, j);
        if (map) solver->states[map->targetBody].called = true;
    }
    for (size_t j = 0; j < m->bodies.len; j++) {
        State *s = &solver->states[j];
        if (!s->in) continue;
        MirBody *fn = vecAt(&m->bodies, j);
        s->open = !s->called || fn->decl->addressed || fn->decl->boundary || fn->decl->completeRelease;
        s->formalCount = fn->params.len + mirCount(s->facts->projectionSites);
        s->aliases = arenaAllocZero(m->arena, (1 + s->formalCount) * sizeof *s->aliases);
    }
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < m->calls.len; j++) {
            const MirCallRegions *map = mirFlowCall(a, j);
            if (!map) continue;
            State *s = &solver->states[map->caller], *target = &solver->states[map->targetBody];
            if (target->open || !target->in) continue;
            if (!s->in || map->sourceCount != target->formalCount) {
                target->open = true;
                changed = true;
                continue;
            }
            /* aliasSites already enumerates the candidates in ascending
             * order. Walk its tails directly instead of rescanning from
             * the head for every possible pair of projections. */
            for (MirSet left = target->aliasSites; left; left = left->rest) {
                size_t k = left->id;
                MirSet actual = aliasSet(s, map->arguments[k]);
                if (!actual) continue;
                for (MirSet right = left->rest; right; right = right->rest) {
                    size_t n = right->id;
                    if (!mirOverlaps(actual, map->arguments[n])) continue;
                    changed |= mirInclude(&target->aliases[k], mirOne(target->facts->pool, n));
                    changed |= mirInclude(&target->aliases[n], mirOne(target->facts->pool, k));
                }
            }
        }
    } while (changed);
}

/** @brief Include indirect damage only at compatible aliases. */
static Ends withAliases(const State *s, Ends effect) {
    effect.strict = aliasSet(s, effect.strict);
    effect.checked = aliasSet(s, effect.checked);
    effect.retired = aliasSet(s, effect.retired);
    effect.embedded = aliasSet(s, effect.embedded);
    return effect;
}

/* A direct renewal of an addressable owner is precise within a block.
 * Never extend this proof to copies of that owner or through a join. */
typedef struct { const char *owner, *field; size_t after; } Renewal;

/** @brief Match a subsequent projection of exactly the renewed local. */
static bool sameOwner(Renewal r, MirInst *arg) {
    return r.owner && arg && arg->id > r.after && arg->place.kind == MP_LOCAL &&
           !strcmp(arg->place.key, r.owner);
}

/**
 * @brief Map one renewed owner to its immediate field in the callee.
 *
 * Scalar inputs cannot introduce a second descriptor. Their evaluations
 * still run through the ordinary write and invalidation transfer first.
 * Recheck the address against the resulting renewal at the call, since
 * computing a later bound can itself invalidate an earlier argument.
 */
static MirSet renewedArgument(Solver *solver, Renewal r, MirInst *call, const MirCallRegions *map) {
    if (!r.owner) return 0;
    size_t owner = SIZE_MAX;
    for (size_t n = 0; n < call->inputs.len; n++) {
        MirInst *arg = call->inputs.data[n];
        if (arg->opcode == MIR_ADDR && sameOwner(r, arg) && owner == SIZE_MAX) {
            owner = n;
            continue;
        }
        const MirType *type = mirType(solver->a->moduleIR, arg->typeId);
        if (!type || type->kind != MT_BUILTIN) return 0;
    }
    if (owner == SIZE_MAX) return 0;
    const MirFacts *f = solver->states[map->targetBody].facts;
    for (MirSet bits = f->projectionSites; bits; bits = bits->rest) {
        const MirProjection *p = &f->projections[bits->id];
        if (p->parent == owner && p->parameter == owner && !strcmp(p->field, r.field))
            return mirOne(f->pool, bits->id);
    }
    return 0;
}

/** @brief A write into a newly constructed value cannot change a live
 * owner. Only MIR_AGGREGATE itself qualifies, never an address or a load. */
static bool initializingField(const MirInst *v) {
    return v->opcode == MIR_STORE && v->place.kind == MP_FIELD &&
           v->place.base && v->place.base->opcode == MIR_AGGREGATE;
}

/**
 * @brief Recognize leaf operations that cannot change another binding.
 *
 * Copy hooks may initialize fresh aggregate fields. A reader may only
 * store scalars in its own frame, with no aggregate construction or
 * address-to-number conversions.
 * Control summaries depend on validity, so prove the body directly here.
 */
static bool passiveBody(MirModule *m, MirBody *fn, bool copy) {
    if (fn->decl->invalidatedField || fn->decl->releaseHook) return false;
    if (!copy) {
        for (size_t j = 0; j < fn->params.len; ++j) {
            const MirType *t = mirType(m, ((MirParam *)vecAt(&fn->params, j))->typeId);
            if (!t || (t->kind != MT_BUILTIN && (t->writable || (t->kind != MT_REF && !mirIsView(t)))))
                return false;
        }
    }
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (mirResumableReturn(b)) return false;
        for (size_t k = 0; k < b->code.len; ++k) {
            const MirInst *v = *(MirInst **)vecAt(&b->code, k);
            if (v->place.kind == MP_GLOBAL) return false;
            if (copy && initializingField(v)) continue;
            if (mirScopeDrain(v)) return false;
            switch (mirOperation(v->opcode)) {
            case MIR_CONST: case MIR_COMPUTE: case MIR_ADDR:
            case MIR_SCOPE_EVENT: break;
            case MIR_STORE: {
                /* A conditional expression binds its result on each edge.
                 * Like a scalar local it cannot replace caller storage.
                 * Keep field, index and indirect writes as barriers. */
                if (copy || v->place.kind != MP_LOCAL) return false;
                const MirType *t = mirType(m, v->typeId);
                if (!t || t->kind != MT_BUILTIN) return false;
                break;
            }
            case MIR_LOAD:
                if (!copy) {
                    const MirType *t = mirType(m, v->typeId);
                    if (!t || (t->kind != MT_BUILTIN && t->kind != MT_REF && !mirIsView(t))) return false;
                }
                break;
            case MIR_CAST:
                if (!copy) {
                    if (v->inputs.len != 1) return false;
                    MirInst *from = v->inputs.data[0];
                    const MirType *source = mirType(m, from->typeId), *dest = mirType(m, v->typeId);
                    if (!source || !dest || source->kind != MT_BUILTIN || dest->kind != MT_BUILTIN)
                        return false;
                }
                break;
            case MIR_CONSTRUCT:
                if (v->opcode != MIR_AGGREGATE || !copy) return false;
                break;
            default: return false;
            }
        }
    }
    return true;
}

/** @brief Only an ordinary synchronous native call can carry a local renewal through another body. */
static bool immediateNative(const MirCallSite *site) {
    return site && site->kind == MIR_CALL_DIRECT && site->abi == MIR_ABI_NATIVE &&
           !site->group && !site->deferScope && !site->implicitCopy;
}

/**
 * @brief Require a non-retaining native reader with no global or concurrent access.
 *
 * The result type alone says nothing about effects. Check both the site's
 * delivery and the typed body, caching a decision only when a renewal
 * lookup actually meets a call. Intrinsic print operations already have a
 * verified synchronous non-retaining contract.
 */
static bool preservesView(Solver *solver, const MirInst *i) {
    MirModule *m = solver->a->moduleIR;
    const MirCallSite *site = mirCallSite(m, i);
    if (site && site->kind == MIR_CALL_INTRINSIC && !site->group && !site->deferScope && !site->implicitCopy)
        return site->output == MIR_IO_PRINT;
    if (!immediateNative(site)) return false;
    MirBodyId id = mirCallee(m, i);
    if (id >= m->bodies.len) return false;
    State *target = &solver->states[id];
    if (!target->in) return false;
    if (target->reader == READ_UNKNOWN) {
        MirBody *fn = vecAt(&m->bodies, id);
        const MirEffects *e = &target->facts->effects;
        const MirType *result = mirType(m, fn->decl->returnType);
        bool safe = result && (result->kind == MT_BUILTIN || result->kind == MT_VOID) &&
                    !fn->decl->resourceHook && !fn->decl->closure && !fn->decl->unchecked &&
                    !fn->decl->threadUnsafe && !fn->groups.len && !e->external && !e->writes &&
                    !e->retained && !e->result && !e->allocates && !e->activates &&
                    !e->escapesAllocation && !e->unknown && passiveBody(m, fn, false);
        target->reader = safe ? READ_PASSIVE : READ_BARRIER;
    }
    return target->reader == READ_PASSIVE;
}

/**
 * @brief Reuse reaching stores within one block, independent of the renewal time.
 *
 * Consecutive reads of the same view can cross passive calls. Remember the
 * exact store found for a load so later searches need only check the gap
 * since that load. The caller rechecks the time and source at every use.
 */
static MirInst **localStores(Solver *solver, MirBlock *b) {
    if (solver->storeBlock != b) {
        if (solver->storeCapacity < b->code.len) {
            size_t count = solver->storeCapacity * 2;
            if (count < b->code.len) count = b->code.len;
            solver->stores = arenaAlloc(solver->a->moduleIR->arena, count * sizeof *solver->stores);
            solver->storeCapacity = count;
        }
        memset(solver->stores, 0, b->code.len * sizeof *solver->stores);
        solver->storeBlock = b;
    }
    return solver->stores;
}

/** @brief A descriptor made after renewal can be used until the next effect.
 * Follow an exact path through local copies, aggregate initializers and
 * subslices. The time cursor is the instruction just before publication.
 * It decreases even when the field value was computed after its container
 * was created. Never merge evidence for different fields or predecessors. */
static bool renewedValue(Solver *solver, Renewal r, MirBlock *b, MirInst *arg) {
    if (!r.owner || arg->id <= r.after) return false;
    Vec *path = &solver->projections;
    path->len = 0;
    size_t before = arg->id;
    while (arg && arg->id > r.after) {
        if (arg->opcode == MIR_VIEW && arg->inputs.len && !path->len) {
            before = arg->id;
            arg = arg->inputs.data[0];
            continue;
        }
        if (arg->opcode == MIR_LOAD && arg->place.kind == MP_FIELD) {
            if (sameOwner(r, arg->place.base))
                return !path->len && !strcmp(r.field, arg->place.key);
            *(const char **)vecPush(path) = arg->place.key;
            before = arg->id;
            arg = arg->place.base;
            continue;
        }
        bool field = arg->opcode == MIR_AGGREGATE && path->len;
        bool local = arg->opcode == MIR_LOAD && arg->place.kind == MP_LOCAL;
        if (!field && !local) break;
        const char *key = field ? *(const char **)vecAt(path, path->len - 1) : arg->place.key;
        if (local) before = arg->id;
        size_t stop = field ? arg->id : r.after;
        MirInst **stores = local ? localStores(solver, b) : NULL;
        MirInst *store = stores ? stores[arg->id] : NULL;
        while (!store && before > stop + 1) {
            MirInst *v = *(MirInst **)vecAt(&b->code, --before);
            if (stores && v->opcode == MIR_LOAD && stores[v->id] && !strcmp(v->place.key, key)) {
                store = stores[v->id];
                break;
            }
            if (v->opcode == MIR_CALL && !mirCompletesAccess(v) && (mirIndependentCall(v) || !preservesView(solver, v))) return false;
            if (v->opcode != MIR_STORE) continue;
            if (initializingField(v)) {
                if (!field || v->place.base != arg) continue;
            } else {
                if (v->place.kind != MP_LOCAL) return false;
                if (field) continue;
            }
            if (!strcmp(v->place.key, key)) store = v;
        }
        if (!store || store->id <= stop) return false;
        if (stores) stores[arg->id] = store;
        if (field) --path->len;
        before = store->id;
        arg = store->value;
    }
    if (!arg || arg->id <= r.after || path->len) return false;
    if (arg->opcode != MIR_CALL || !mirIsView(mirType(solver->a->moduleIR, arg->typeId))) return false;
    const MirCallRegions *map = mirFlowCall(solver->a, arg->callId);
    if (!map) return false;
    const MirFacts *f = solver->states[map->targetBody].facts;
    MirSet key = renewedArgument(solver, r, arg, map);
    return key && f->resultProjections == key && !f->effects.escapesAllocation && !f->effects.unknown;
}

/** @brief A descriptor read directly from the owning object is current.
 * A pointer projected from it or another checked descriptor inherits the
 * check at .data only while no intervening action can invalidate it.
 * A strict use additionally needs an exact renewed source descriptor. */
static bool currentStorage(Solver *solver, MirBlock *b, MirInst *i, MirInst *arg, Renewal r, bool strict) {
    if (strict && !r.owner) return false;
    MirModule *m = solver->a->moduleIR;
    /* Taking an address within a by-value record preserves the address
     * of its backing element. A load of a pointer or a view stored in
     * that field starts a separate lifetime. Only walk address steps. */
    bool projected = false;
    while (arg->opcode == MIR_ADDR && arg->place.kind == MP_FIELD) {
        MirInst *parent = arg->place.base;
        const MirType *type = mirType(m, parent->typeId);
        if (!type || type->kind != MT_REF || !mirRecord(m, type->element)) return false;
        arg = parent;
        projected = true;
    }
    /* Indexing validates the descriptor before constructing the element
     * address. Do not extend this guarantee to a stored or returned pointer. */
    bool element = arg->opcode == MIR_ADDR && arg->place.kind == MP_INDEX;
    if (projected && !element) return false;
    if (!element && (arg->opcode != MIR_LOAD || arg->place.kind != MP_FIELD)) return false;
    const MirType *base = mirType(m, arg->place.base->typeId);
    bool data = mirIsView(base) && (element || !strcmp(arg->place.key, "data"));
    const MirRecord *record = base && base->kind == MT_REF ? mirRecord(m, base->element) : NULL;
    if (!data && !(record && record->ownsStorage && mirIsView(mirType(m, arg->typeId)))) return false;
    for (size_t k = arg->id + 1; k < i->id; k++) {
        MirInst *v = *(MirInst **)vecAt(&b->code, k);
        /* A derived copy writes earlier fields into its new result before
         * projecting the next source field. Only a fresh aggregate created
         * after this address was checked is known to be independent. */
        if (element && initializingField(v) && v->place.base->id > arg->id) continue;
        if (v->opcode == MIR_CALL && preservesView(solver, v)) continue;
        if (element && v->opcode == MIR_CALL) {
            const MirCallSite *site = mirCallSite(m, v);
            MirBodyId target = mirCallee(m, v);
            if (site && site->implicitCopy && !site->deferScope && !site->group &&
                target < m->bodies.len && solver->states[target].passiveCopy) continue;
        }
        if ((v->opcode == MIR_CALL && !mirCompletesAccess(v)) || v->opcode == MIR_STORE ||
            mirScopeExit(v) || mirScopeDrain(v)) return false;
    }
    return !strict || (data && renewedValue(solver, r, b, arg->place.base));
}

/** @brief Translate each invalidation class from callee sites to caller-local sources. */
static Ends mappedEffects(const State *target, const MirCallRegions *map, Ends summary) {
    return (Ends){substitute(target, map, summary.strict), substitute(target, map, summary.checked),
                  substitute(target, map, summary.retired), substitute(target, map, summary.embedded)};
}

/** @brief Collect embedded storage invalidated by replacing a binding or its projected base. */
static Ends replacement(const State *s, MirInst *i, MirAnalyses *a) {
    Ends replaced = {0};
    if (i->place.kind == MP_LOCAL) {
        for (size_t n = 0; n < s->facts->siteCount; n++)
            if (s->bindings[n] && !strcmp(s->bindings[n], i->place.key))
                mirInclude(&replaced.embedded, mirOne(s->facts->pool, n));
    } else if (i->place.base) {
        const MirProvenance *p = mirProvenance(a, i->place.base->uid);
        if (p) replaced.embedded = p->sources;
    }
    return replaced;
}

/** @brief Walk a rejected use backwards for a matching invalidation in its block.
 *
 * Recover a possible invalidation only on a rejected use. Replay the
 * actual call and replacement summaries in caller-local site space.
 * Do not guess a source on another branch or from opaque provenance. */
static const MirInst *priorInvalidation(Solver *solver, MirBodyId id, MirBlock *b,
                                       MirInst *consumer, MirSet sites, bool reference, bool embedded) {
    State *s = &solver->states[id];
    const bool *layout = solver->result[id].inlineStorage;
    for (size_t k = consumer->id; k;) {
        MirInst *i = *(MirInst **)vecAt(&b->code, --k);
        if (!mirProvenance(solver->a, i->uid)) continue;
        Ends ended = {0};
        if (i->opcode == MIR_CALL) {
            const MirCallRegions *map = mirFlowCall(solver->a, i->callId);
            if (map) {
                ended = mappedEffects(&solver->states[map->targetBody], map,
                                      solver->result[map->targetBody].effects);
            } else {
                const MirBoundary *boundary = mirForeign(solver->a->moduleIR, i);
                if (!boundary || !boundary->ends || !i->inputs.len) continue;
                MirInst *base = i->inputs.data[0];
                const MirProvenance *p = mirProvenance(solver->a, base->uid);
                if (p) ended.retired = p->sources;
            }
        } else if (i->opcode == MIR_STORE && !i->declaration && layout && layout[i->value->typeId]) {
            ended = replacement(s, i, solver->a);
        } else continue;
        ended = withAliases(s, ended);
        if (mirOverlaps(sites, ended.strict) ||
            (reference && (mirOverlaps(sites, ended.checked) || mirOverlaps(sites, ended.retired))) ||
            (embedded && mirOverlaps(sites, ended.embedded))) return i;
    }
    return NULL;
}

/** @brief Record a use at the consumer, after any side effects in later operands. */
static void use(Solver *solver, MirBodyId id, Ends dirty, Renewal r, MirBlock *b, MirInst *i, MirInst *arg) {
    if (!arg || !(dirty.strict || dirty.checked || dirty.retired || dirty.embedded)) return;
    MirAnalyses *a = solver->a;
    const MirType *t = mirType(a->moduleIR, arg->typeId);
    if (!t || (!mirIsView(t) && t->kind != MT_REF)) return;
    const MirProvenance *p = mirProvenance(a, arg->uid);
    if (t->kind == MT_REF) mirInclude(&dirty.checked, dirty.retired);
    /* An inline generation retires element addresses, not the enclosing
     * receiver. Direct field addresses are produced from the current slot. */
    if (t->kind == MT_REF && arg->opcode != MIR_ADDR && solver->embedded[t->element])
        mirInclude(&dirty.checked, dirty.embedded);
    MirSet sites = p && !p->opaque ? p->sources : mirUnion(dirty.strict, dirty.checked);
    MirValidity *v = &solver->result[id];
    bool strict = mirOverlaps(dirty.strict, sites);
    if ((!strict && !mirOverlaps(dirty.checked, sites)) || renewedValue(solver, r, b, arg)) return;
    if (currentStorage(solver, b, i, arg, r, strict)) return;
    if (strict || t->kind == MT_REF) {
        if (!v->blocked) {
            v->failure = i;
            v->operand = arg;
            if (p && !p->opaque)
                v->invalidator = priorInvalidation(solver, id, b, i, sites, t->kind == MT_REF,
                    t->kind == MT_REF && arg->opcode != MIR_ADDR && solver->embedded[t->element]);
            v->blocked = arenaPrintf(a->moduleIR->arena, "L%d: possibly invalidated %s",
                                    mirLine(a->origins, i->uid), mirIsView(t) ? "view" : "reference");
        }
        return;
    }
    solver->tracked[t->element] = true;
    if (!solver->guard[i->uid]) v->guards++;
    solver->guard[i->uid] = true;
}

/** @brief Send stale inputs down, and newly invalidated paths back up. */
static bool callEffects(Solver *solver, MirBodyId id, MirBlock *b, MirInst *i, Ends *dirty, Renewal *r) {
    const MirCallRegions *map = mirFlowCall(solver->a, i->callId);
    if (!map) {
        /* Ending a signed external reservation also invalidates projections
         * that have already discarded their view descriptor (.data). */
        const MirBoundary *boundary = mirForeign(solver->a->moduleIR, i);
        if (!boundary || !boundary->ends || !i->inputs.len) return false;
        MirInst *base = i->inputs.data[0];
        const MirProvenance *p = mirProvenance(solver->a, base->uid);
        if (!p || !p->sources) return false;
        Ends ended = {.retired = p->sources};
        *r = (Renewal){0};
        mergeEnds(dirty, withAliases(&solver->states[id], ended));
        return mergeEnds(&solver->result[id].effects, ended);
    }
    State *target = &solver->states[map->targetBody];
    if (!target->in) return false;
    MirSet renewed = renewedArgument(solver, *r, i, map);
    Ends incoming = {0};
    for (size_t k = 0; k < map->sourceCount; k++) {
        if (mirHas(renewed, k)) continue;
        bool strict = mirOverlaps(map->arguments[k], dirty->strict);
        bool embedded = mirOverlaps(map->arguments[k], dirty->embedded);
        bool checked = mirOverlaps(map->arguments[k], dirty->checked);
        bool retired = mirOverlaps(map->arguments[k], dirty->retired);
        if (strict || embedded || checked || retired) {
            /* Require the same evidence here and at the consuming use.
             * Strict history needs a proven renewal even for a pointer
             * obtained directly from a view. */
            MirInst *arg = k < i->inputs.len ? i->inputs.data[k] : NULL;
            const MirType *t = arg ? mirType(solver->a->moduleIR, arg->typeId) : NULL;
            if (r->owner && mirIsView(t) && renewedValue(solver, *r, b, arg)) continue;
            if (t && t->kind == MT_REF && currentStorage(solver, b, i, arg, *r, strict)) continue;
            if (strict) mirInclude(&incoming.strict, mirOne(target->facts->pool, k));
            if (embedded) mirInclude(&incoming.embedded, mirOne(target->facts->pool, k));
            if (checked) mirInclude(&incoming.checked, mirOne(target->facts->pool, k));
            if (retired) mirInclude(&incoming.retired, mirOne(target->facts->pool, k));
        }
    }
    bool changed = mergeEnds(target->in, incoming);
    Ends summary = solver->result[map->targetBody].effects;
    Ends ended = mappedEffects(target, map, summary);
    if (target->facts->effects.writes) *r = (Renewal){0};
    if (summary.strict || summary.checked || summary.retired || summary.embedded) {
        *r = (Renewal){0};
        if (target->renewal && !summary.embedded && !summary.retired && i->inputs.len &&
            immediateNative(mirCallSite(solver->a->moduleIR, i))) {
            MirInst *arg = i->inputs.data[0];
            if (arg->opcode == MIR_ADDR && arg->place.kind == MP_LOCAL) {
                const MirProjection *p = &target->facts->projections[target->renewal->id];
                *r = (Renewal){arg->place.key, p->field, i->id};
            }
        }
    }
    changed |= mergeEnds(&solver->result[id].effects, ended);
    mergeEnds(dirty, withAliases(&solver->states[id], ended));
    return changed;
}

/** @brief A bare array reference has no slot for the enclosing generation.
 * Indexing and direct slicing keep the field visible to the emitter. */
static bool detachedArray(MirModule *m, MirInst *arg) {
    if (!arg || arg->opcode != MIR_ADDR || arg->place.kind != MP_FIELD) return false;
    const MirType *base = mirType(m, arg->place.base->typeId);
    const MirRecord *r = base && base->kind == MT_REF ? mirRecord(m, base->element) : NULL;
    size_t field = mirFieldIndex(r, arg->place.key);
    return field != SIZE_MAX && r->checkedArrays && r->checkedArrays[field];
}

/** @brief Entry renews the designated owner only. Copies keep their old stamp. */
static bool propagate(Solver *solver, MirBody *fn) {
    State *s = &solver->states[fn->id];
    if (!s->in) return false;
    bool changed = false;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        MirValidity *access = &solver->result[fn->id];
        if (access->inlineStorage && detachedArray(solver->a->moduleIR, b->value)) {
            access->operand = access->invalidator = NULL;
            access->failure = b->value;
            access->blocked = "checked array reference needs a slice";
        }
        Renewal r = {0};
        Ends dirty = s->in[j];
        if (!j && s->receiver) {
            MirValidity *v = &solver->result[fn->id];
            if (!v->blocked && mirOverlaps(dirty.strict, s->receiver)) v->blocked = "possibly invalidated receiver";
            if (mirOverlaps(dirty.checked, s->receiver)) {
                const MirType *self = mirType(solver->a->moduleIR, ((MirParam *)fn->params.data)->typeId);
                MirTypeId field = mirRecord(solver->a->moduleIR, self->element)->fields[v->receiverField].type;
                solver->tracked[mirType(solver->a->moduleIR, field)->element] = true;
            }
            Ends entry = fn->decl->validateAccess ? (Ends){.checked = s->receiver} : (Ends){.strict = s->receiver};
            mergeEnds(&dirty, withAliases(s, entry));
            dirty.checked = mirWithout(dirty.checked, s->receiver);
            dirty.strict = mirWithout(dirty.strict, s->receiver);
        }
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (!mirProvenance(solver->a, i->uid)) continue;
            if (access->inlineStorage && i->opcode != MIR_VIEW) {
                bool detached = detachedArray(solver->a->moduleIR, i->value);
                for (size_t n = 0; n < i->inputs.len; n++)
                    detached |= detachedArray(solver->a->moduleIR, i->inputs.data[n]);
                if (detached) {
                    access->operand = access->invalidator = NULL;
                    access->failure = i;
                    access->blocked = "checked array reference needs a slice";
                }
            }
            use(solver, fn->id, dirty, r, b, i, i->place.base);
            if ((i->opcode == MIR_CALL && !mirCompletesAccess(i)) || i->opcode == MIR_VIEW ||
                mirReadsBytes(solver->a->moduleIR, i))
                for (size_t n = 0; n < i->inputs.len; n++)
                    use(solver, fn->id, dirty, r, b, i, i->inputs.data[n]);
            if (i->opcode == MIR_CALL && !mirProviderCall(i)) changed |= callEffects(solver, fn->id, b, i, &dirty, &r);
            if (i->opcode == MIR_STORE && !i->declaration && access->inlineStorage &&
                access->inlineStorage[i->value->typeId]) {
                Ends replaced = replacement(s, i, solver->a);
                changed |= mergeEnds(&access->effects, replaced);
                mergeEnds(&dirty, withAliases(s, replaced));
            }
            if ((i->opcode == MIR_STORE && (sameOwner(r, i) ||
                 (i->place.kind != MP_LOCAL && !initializingField(i) &&
                  (i->isRef || mirIsView(mirType(solver->a->moduleIR, i->typeId)))))) ||
                mirIndependentCall(i)) r = (Renewal){0};
        }
        if (b->term == MIR_TRAP)
            use(solver, fn->id, dirty, r, b, b->value, b->value);
        if (b->yes) changed |= mergeEnds(&s->in[b->yes->id], dirty);
        if (b->no) changed |= mergeEnds(&s->in[b->no->id], dirty);
    }
    return changed;
}

/**
 * @brief Match an unconditional native wrapper that only forwards its formals.
 *
 * The first argument is the sole writable owner. Every other input must
 * be a scalar. Require exact parameter identities and order at the one
 * synchronous call, with no hidden stores, alternate path or cleanup.
 */
static const MirCallRegions *forwardedCall(Solver *solver, MirBody *fn) {
    MirModule *m = solver->a->moduleIR;
    const State *s = &solver->states[fn->id];
    if (!s->in || !s->facts->projectionSites || !fn->params.len || fn->groups.len ||
        fn->decl->abi != MIR_ABI_NATIVE || fn->decl->closure || fn->decl->resourceHook ||
        fn->decl->unchecked || fn->decl->invalidatedField || fn->decl->yieldType) return NULL;
    const MirType *result = mirType(m, fn->decl->returnType);
    if (!result || result->kind != MT_VOID) return NULL;
    const MirEffects *e = &s->facts->effects;
    if (e->retained || e->external || e->allocates || e->activates || e->escapesAllocation) return NULL;
    const MirType *self = mirType(m, ((MirParam *)fn->params.data)->typeId);
    if (!self || self->kind != MT_REF || !self->writable || self->nullable) return NULL;
    MirInst *call = NULL;
    size_t loads = 0;
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        if (k + 1 == fn->blocks.len) {
            if (!mirFinalReturn(b) || b->value) return NULL;
        } else if (b->term != MIR_JUMP || b->yes != *(MirBlock **)vecAt(&fn->blocks, k + 1)) return NULL;
        for (size_t n = 0; n < b->code.len; ++n) {
            MirInst *v = *(MirInst **)vecAt(&b->code, n);
            if (mirScopeChange(v)) continue;
            if (v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL && !call) {
                ++loads;
                continue;
            }
            if (v->opcode != MIR_CALL || call) return NULL;
            call = v;
        }
    }
    if (!call || call->inputs.len != fn->params.len || loads != fn->params.len) return NULL;
    if (!immediateNative(mirCallSite(m, call))) return NULL;
    for (size_t k = 0; k < fn->params.len; k++) {
        const MirParam *param = vecAt(&fn->params, k);
        const MirInst *arg = call->inputs.data[k];
        const MirType *t = mirType(m, param->typeId);
        if (!param->binding || !t || (k && t->kind != MT_BUILTIN) || arg->typeId != param->typeId ||
            arg->opcode != MIR_LOAD || arg->place.kind != MP_LOCAL || strcmp(arg->place.key, param->binding))
            return NULL;
    }
    return mirFlowCall(solver->a, call->callId);
}

/**
 * @brief Map a known renewal back through exact wrapper chains before solving uses.
 *
 * A may-invalidation alone does not imply renewal. Start only from a
 * proven direct receiver and require its exact immediate field at every
 * call. A cycle has no seed. A wrapper changes the outgoing effect only,
 * never the entry policy or the runtime generation of its own receiver.
 */
static void seedForwardedRenewals(Solver *solver) {
    MirModule *m = solver->a->moduleIR;
    Vec chain;
    vecInit(&chain, m->arena, sizeof(const MirCallRegions *));
    for (size_t k = 0; k < m->bodies.len; k++) {
        chain.len = 0;
        MirBodyId id = k;
        while (!solver->states[id].renewal && !solver->states[id].checkedForwarder) {
            solver->states[id].checkedForwarder = true;
            const MirCallRegions *map = forwardedCall(solver, vecAt(&m->bodies, id));
            if (!map) break;
            *(const MirCallRegions **)vecPush(&chain) = map;
            id = map->targetBody;
        }
        while (chain.len) {
            const MirCallRegions *map = *(const MirCallRegions **)vecAt(&chain, chain.len - 1);
            --chain.len;
            State *from = &solver->states[map->targetBody], *to = &solver->states[map->caller];
            if (!from->renewal || from->renewal->id >= map->sourceCount) break;
            MirSet field = map->arguments[from->renewal->id];
            if (!mirSingle(field) || !mirHas(to->facts->projectionSites, field->id)) break;
            const MirProjection *p = &to->facts->projections[field->id];
            const MirProjection *target = &from->facts->projections[from->renewal->id];
            if (p->parent || p->parameter || strcmp(p->field, target->field)) break;
            Ends effect = solver->result[map->targetBody].effects;
            if (effect.embedded || effect.retired) break;
            if (effect.strict == from->renewal) solver->result[map->caller].effects.strict = field;
            else if (effect.checked == from->renewal) solver->result[map->caller].effects.checked = field;
            else break;
            to->renewal = field;
        }
    }
}

/** @brief Finite may analysis over CFG and call edges including recursive calls. */
MirValidity *mirInferValidity(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    Arena *arena = m->arena;
    Solver solver = {.a = a};
    vecInit(&solver.projections, arena, sizeof(const char *));
    solver.result = arenaAllocZero(arena, m->bodies.len * sizeof *solver.result);
    solver.states = arenaAllocZero(arena, m->bodies.len * sizeof *solver.states);
    solver.guard = arenaAllocZero(arena, m->instructionCount * sizeof(bool));
    solver.tracked = arenaAllocZero(arena, m->types.len * sizeof(bool));
    solver.embedded = arenaAllocZero(arena, m->types.len * sizeof(bool));
    bool *epoch = arenaAllocZero(arena, m->instructionCount * sizeof *epoch);
    bool *required = arenaAllocZero(arena, m->types.len * sizeof *required);
    /* A slice can be forwarded through any number of native calls. Mark
     * compatible layouts once for the unit, independently of the GC tier. */
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                if (i->opcode != MIR_ALLOC || !i->inputs.len) continue;
                const MirType *t = mirType(m, i->typeId);
                if (mirIsView(t) && mirCheckedElement(m, t->element)) required[t->element] = true;
            }
        }
    }
    bool active = false, external = false;
    bool *layout = NULL;
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirBoundary *c = mirDecl(m, j)->boundary;
        if (c && c->ownedResult) external = true;
        if (c && c->ends) active = true;
    }
    for (size_t j = 0; j < m->records.len; j++) {
        const MirRecord *rec = vecAt(&m->records, j);
        if (!rec->checkedArrays) continue;
        for (size_t k = 0; k < rec->count; k++) {
            if (!rec->checkedArrays[k]) continue;
            MirTypeId el = mirType(m, rec->fields[k].type)->element;
            solver.tracked[el] = solver.embedded[el] = true;
            if (!layout) layout = arenaAllocZero(arena, m->types.len * sizeof *layout);
            layout[j] = true;
        }
    }
    /* A whole-object store replaces every inline position below it. */
    if (layout) {
        bool grew;
        do {
            grew = false;
            for (size_t j = 0; j < m->types.len; j++) {
                if (layout[j]) continue;
                const MirRecord *rec = mirRecord(m, j);
                const MirType *t = mirType(m, j);
                if (t && t->kind == MT_ARRAY) layout[j] = layout[t->element];
                for (size_t k = 0; rec && k < rec->count; k++)
                    layout[j] |= layout[rec->fields[k].type];
                grew |= layout[j];
            }
        } while (grew);
    }
    /* A signed external provider can retire storage independently of Arena
     * lifetime. Carry its version through all views of a compatible layout. */
    if (external) for (size_t j = 0; j < m->declarations.len; j++) {
        const MirDecl *d = mirDecl(m, j);
        if (d->primitive != PRIM_VIEW && d->primitive != PRIM_BYTE_VIEW) continue;
        const MirType *view = mirType(m, d->returnType);
        if (mirIsView(view)) solver.tracked[view->element] = true;
    }
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        active |= fn->decl->invalidatedField != NULL || fn->groups.len != 0;
        solver.result[j] = (MirValidity){.receiverField = SIZE_MAX, .guard = solver.guard,
                                        .required = required, .tracked = solver.tracked, .epoch = epoch, .inlineStorage = layout, .external = external};
    }
    if (!active && !layout) return solver.result;
    bool hasRenewal = false;
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        State *s = &solver.states[j];
        MirValidity *v = &solver.result[j];
        s->facts = mirFacts(a, j);
        if (s->facts->limit || s->facts->effects.unknown || !fn->blocks.len) {
            v->blocked = "missing access facts";
            continue;
        }
        s->in = arenaAllocZero(arena, fn->blocks.len * sizeof *s->in);
        s->passiveCopy = fn->decl->readHook && passiveBody(m, fn, true);
        if (layout) {
            s->bindings = arenaAllocZero(arena, s->facts->siteCount * sizeof *s->bindings);
            for (size_t k = 0; k < fn->blocks.len; k++) {
                MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
                for (size_t n = 0; n < b->code.len; n++) {
                    MirInst *i = *(MirInst **)vecAt(&b->code, n);
                    if (i->opcode != MIR_ADDR || i->place.kind != MP_LOCAL) continue;
                    const MirProvenance *p = mirProvenance(a, i->uid);
                    if (p && mirSingle(p->sources)) s->bindings[p->sources->id] = i->place.key;
                }
            }
        }
        s->aliasSites = s->facts->projectionSites;
        for (size_t k = 0; k < fn->params.len; k++) {
            MirParam *param = vecAt(&fn->params, k);
            const MirType *t = mirType(m, param->typeId);
            if (mirIsView(t) || (t && t->kind == MT_REF && mirShape(m, t->element) == MIR_PLAIN))
                mirInclude(&s->aliasSites, mirOne(s->facts->pool, k));
        }
        /* Releasing a record also ends access to its checked inline arrays.
         * They do not have a separate external lease that can retire them. */
        if (layout && fn->decl->releaseHook && fn->params.len) {
            const MirType *self = mirType(m, ((MirParam *)fn->params.data)->typeId);
            if (self && self->kind == MT_REF && layout[self->element])
                v->effects.embedded = mirOne(s->facts->pool, 0);
        }
        const char *field = fn->decl->invalidatedField;
        if (!field) continue;
        for (MirSet bits = s->facts->projectionSites; bits; bits = bits->rest) {
            size_t k = bits->id;
            const MirProjection *p = &s->facts->projections[k];
            if (!p->parent && !strcmp(p->field, field)) s->receiver = mirOne(s->facts->pool, k);
        }
        const MirType *self = mirType(m, ((MirParam *)fn->params.data)->typeId);
        const MirRecord *rec = mirRecord(m, self->element);
        v->receiverField = mirFieldIndex(rec, field);
        if (v->receiverField != SIZE_MAX && rec->checkedArrays && rec->checkedArrays[v->receiverField]) {
            v->effects.embedded = mirOne(s->facts->pool, 0);
            MirTypeId array = rec->fields[v->receiverField].type;
            solver.tracked[mirType(m, array)->element] = true;
            continue;
        }
        if (!s->receiver) {
            v->blocked = "missing invalidation projection";
            continue;
        }
        s->renewal = s->receiver;
        for (size_t k = 0; k < fn->blocks.len; k++) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < b->code.len; n++) {
                MirInst *i = *(MirInst **)vecAt(&b->code, n);
                if (i->opcode == MIR_CALL || (i->opcode == MIR_STORE && i->isRef)) s->renewal = NULL;
            }
        }
        if (s->renewal) hasRenewal = true;
        if (fn->decl->validateAccess) v->effects.checked = s->receiver;
        else v->effects.strict = s->receiver;
    }
    if (hasRenewal) seedForwardedRenewals(&solver);
    solveAliases(&solver);
    for (size_t j = 0; j < m->bodies.len; j++) {
        State *s = &solver.states[j];
        MirValidity *v = &solver.result[j];
        v->formalCount = s->formalCount;
        v->aliases = s->aliases;
        if (s->open) {
            for (MirSet p = s->aliasSites; p; p = p->rest)
                s->aliases[p->id] = s->aliasSites;
        }
    }
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < m->bodies.len; j++)
            changed |= propagate(&solver, vecAt(&m->bodies, j));
    } while (changed);
    /* A checked invalidation in a caller can also affect an exported
     * allocation. Private unrelated arrays never need a generation cell. */
    for (size_t j = 0; j < m->bodies.len; j++) {
        const MirFacts *f = solver.states[j].facts;
        MirSet invalidated = solver.result[j].effects.checked;
        for (size_t k = 0; k < f->siteCount; k++) {
            const MirSite *site = &f->sites[k];
            if (site->producer == MIR_ALLOC && (mirHas(invalidated, k) || f->effects.escapesAllocation))
                epoch[site->uid] = true;
        }
    }
    return solver.result;
}
