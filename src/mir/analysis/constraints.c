/* Solve lifetime requirements before consulting the legacy allocation plan.
 * Edges are may-writes over the entire body. In particular, an overwrite can
 * kill a reference in the exit graph without erasing its earlier store. */
#include "analysis_internal.h"
#include <string.h>

/** @brief Add each possible owner to the lifetime requirements of every retained value. */
static void retain(MirRequirement *q, MirSet owners, MirSet values) {
    for (; values; values = values->rest)
        mirInclude(&q[values->id].holders, owners);
}

/** @brief Validate substituted write destinations and record escaping fresh storage. */
static void checkCallStores(MirAnalyses *a, MirBody *fn, MirBlock *b, MirInst *i,
                            MirRequirement *q, const MirCallRegions *map,
                       size_t id, MirConstraints *out) {
    const MirFacts *callee = &a->facts[map->targetBody];
    q[id].fresh = callee->effects.escapesAllocation;
    q[id].reuse = q[id].fresh && callee->reusable;
    /* Flow already instantiated the write edges. A missing destination
     * leaves no edge on which to propagate this lifetime requirement. */
    for (MirSet s = callee->historyOwners; s && s->id != MIR_FRESH_SITE; s = s->rest) {
        size_t k = s->id;
        if (mirHas(callee->history[k], MIR_FRESH_SITE) && q[id].fresh)
            q[id].storedFresh = true;
        if (!map->arguments[k] && mirSubstituteSites(callee->history[k], map->arguments, mirOne(callee->pool, id))) {
            /* A write through an incoming null projection cannot target an
             * old object. Writes after rebinding have their own owner ids. */
            if (mirHas(callee->projectionSites,k)) {
                const MirProjection *path = &callee->projections[k];
                if (path->parent < i->inputs.len &&
                    mirEmptyField(a->moduleIR,fn,b,i,*(MirInst **)vecAt(&i->inputs,path->parent),path->field))
                    continue;
            }
            out->globalGaps |= MIR_GAP_SOURCE;
        }
    }
}

/** @brief Recognize a non-null reference to a record with a plain storage shape. */
static bool plainRecord(MirModule *m, MirTypeId type) {
    const MirType *ref = mirType(m, type);
    if (!ref || ref->kind != MT_REF || ref->nullable) return false;
    const MirType *record = mirType(m, ref->element);
    return record && record->kind == MT_RECORD && mirShape(m, ref->element) == MIR_PLAIN;
}

/** @brief Associate proof gaps with all potentially affected sites. */
static void mark(MirRequirement *q, MirSet sites, unsigned gaps) {
    for (; sites; sites = sites->rest) q[sites->id].gaps |= gaps;
}

/** @brief Restrict incomplete call evidence to exposed sites only when its effects are bounded.
 *
 * Localize only the lifetime question. A fresh object can cross a call
 * through an input, a reachable field, or the call's proxy. Formal roots
 * may alias each other. Missing operands cannot establish disjointness. */
static void callGaps(MirAnalyses *a, const MirFacts *f, MirRequirement *q,
                     MirConstraints *out, MirInst *i, size_t site, bool mapped) {
    unsigned gaps = a->values[i->uid].gaps;
    if (!mapped) gaps |= MIR_GAP_CALLEE;
    if (!gaps) return;
    out->gaps |= gaps;
    const MirCallSite *call = mirCallSite(a->moduleIR, i);
    const MirDecl *decl = mirDecl(a->moduleIR, call->declId);
    if (!mapped && !(call->kind == MIR_CALL_DIRECT && decl && decl->kind == MIR_DECL_EXTERN)) {
        out->globalGaps |= gaps;
        return;
    }
    /* An incomplete reference return can hide an alias after merging
     * with a known owner. Its later stores need not name the real owner. */
    const MirType *ret = mirType(a->moduleIR, i->typeId);
    if (!ret || (ret->kind != MT_VOID && ret->kind != MT_BUILTIN)) {
        out->globalGaps |= gaps;
        return;
    }
    MirSet exposed = mirUnion(mirUnion(f->params, f->projectionSites),
                              mirUnion(mirOne(f->pool, site), a->values[i->uid].sources));
    for (size_t j = 0; j < i->inputs.len; j++) {
        MirInst *arg = *(MirInst **)vecAt(&i->inputs, j);
        MirSet sources = a->values[arg->uid].sources;
        const MirType *type = mirType(a->moduleIR, arg->typeId);
        if (!sources && arg->opcode != MIR_NULL && (!type || type->kind != MT_BUILTIN)) {
            out->globalGaps |= gaps;
            return;
        }
        mirInclude(&exposed, sources);
    }
    mark(q, exposed, gaps);
}

/** @brief Build lifetime requirements from reached bindings, operations and call mappings.
 *
 * Record binding and retention edges before solving. No source placement
 * is consulted when selecting a scope or an owner slot. */
static void collect(MirAnalyses *a, MirBody *fn, const MirFacts *f,
                    MirRequirement *q, MirConstraints *out) {
    bool addressTaken = false;
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        if (p->kind == MIR_PARAM_OTHER) out->globalGaps |= MIR_GAP_PARAMETER;
    }
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const MirProvenance *v = &a->values[i->uid];
            if (!v->reached) continue;
            if (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL) {
                const MirType *ref = mirType(a->moduleIR, i->typeId);
                const MirType *slot = mirType(a->moduleIR, ref->element);
                /* A stream handle contains no references to Arena objects. */
                if (!slot || slot->kind != MT_STREAM) addressTaken = true;
            }
            if (i->opcode != MIR_CALL && v->gaps) {
                if (v->gaps == MIR_GAP_HEAP && i->place.base &&
                           a->values[i->place.base->uid].sources) {
                    MirSet touched = mirUnion(a->values[i->place.base->uid].sources, v->sources);
                    if (i->value) mirInclude(&touched, a->values[i->value->uid].sources);
                    MirSet formal = mirUnion(f->params, f->projectionSites);
                    if (mirOverlaps(touched, formal)) mirInclude(&touched, formal);
                    mark(q, touched, v->gaps);
                } else out->globalGaps |= v->gaps;
            }
            if (i->place.kind == MP_GLOBAL) continue;
            switch (i->opcode) {
            case MIR_ALLOC:
                if (i->data.payload)
                    for (MirSet set = v->sources; set; set = set->rest) q[set->id].payload = true;
                break;
            case MIR_STORE: {
                MirSet sources = a->values[i->value->uid].sources;
                /* A store through a projected field can still target a
                 * lexical slot. Keep the binding deadline even if a later
                 * overwrite kills the edge before the loop back-edge. */
                if (v->bindingScope != SIZE_MAX) {
                    for (MirSet src = sources; src; src = src->rest) {
                        MirRequirement *s = &q[src->id];
                        s->binding = mirCommonScope(fn, s->binding, v->bindingScope);
                    }
                } else if (i->place.kind == MP_LOCAL) out->globalGaps |= MIR_GAP_BINDING;
                if (i->place.kind != MP_LOCAL && (i->isRef || sources)) {
                    MirSet owners = a->values[i->place.base->uid].sources;
                    if (!owners) out->globalGaps |= MIR_GAP_SOURCE;
                    if (!i->isRef) retain(q, owners, sources);
                }
                break;
            }
            case MIR_CALL: {
                if (mirCallSite(a->moduleIR, i)->output) break;
                if (mirForeign(a->moduleIR, i) || mirMemoryOp(a->moduleIR, i)) {
                    out->globalGaps |= v->gaps;
                    break;
                }
                MirCallRegions *map = mirFlowCall(a, i->callId);
                for (size_t t = fn->params.len; t < f->siteCount; t++)
                    if (f->sites[t].uid == i->uid) {
                        callGaps(a, f, q, out, i, t, map != NULL);
                        if (map) {
                            map->firstSite = t;
                            while (t < f->siteCount && f->sites[t].uid == i->uid) {
                                q[t].callId = i->callId;
                                q[t].aggregateResult = mirBorrowedAggregate(a->moduleIR, i->typeId);
                                checkCallStores(a, fn, b, i, q, map, t, out);
                                map->siteCount++;
                                t++;
                            }
                        }
                        break;
                    }
                break;
            }
            default: break;
            }
        }
    }
    out->gaps |= out->globalGaps;
    /* Slot addresses and values in those slots have separate site ids.
     * Until the analysis tracks their alias edges, keep a whole-body gap. */
    if (addressTaken) out->globalGaps |= out->gaps;
    for (size_t j = 0; j < f->siteCount; j++) q[j].gaps |= out->globalGaps;
}

/** @brief Carry holder lifetimes and escape requirements to retained sites until stable. */
static void propagate(MirBody *fn, MirRequirement *q, size_t count) {
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < count; j++) {
            MirRequirement *s = &q[j];
            for (MirSet h = s->holders; h; h = h->rest) {
                MirRequirement *owner = &q[h->id];
                /* A hidden effect on an owner may expose its contents;
                 * a hidden effect on a value may change its owner graph. */
                if (s->gaps != owner->gaps) {
                    s->gaps |= owner->gaps;
                    owner->gaps = s->gaps;
                    changed = true;
                }
                size_t scope = mirCommonScope(fn, s->lexical, owner->lexical);
                changed |= scope != s->lexical || (owner->result && !s->result);
                s->lexical = scope;
                changed |= mirInclude(&s->roots, owner->roots);
                s->result |= owner->result;
            }
        }
    } while (changed);
}

/** @brief Classify the combined lexical, result and parameter lifetime requirements. */
static MirDomain domain(MirRequirement *s) {
    if (s->roots) {
        if (s->result || s->roots->rest)
            return (MirDomain){MIR_DOMAIN_MULTIPLE, SIZE_MAX};
        size_t k = s->roots->id;
        return (MirDomain){MIR_DOMAIN_PARAM, k};
    }
    if (s->result) return (MirDomain){MIR_DOMAIN_CALLER, 0};
    if (s->lexical == SIZE_MAX) return (MirDomain){MIR_DOMAIN_UNKNOWN, SIZE_MAX};
    return (MirDomain){MIR_DOMAIN_LOCAL, s->lexical};
}

/** @brief Require a plain referenced record composed entirely of built-in scalar fields.
 *
 * One call can supply storage for several allocations. A fresh return
 * alone says nothing about the others. Require a single producer from
 * the call through every forwarding body to a plain scalar record. */
static bool scalarRecord(MirModule *m, MirTypeId id) {
    if (!plainRecord(m, id)) return false;
    const MirRecord *record = mirRecord(m, mirType(m, id)->element);
    if (!record) return false;
    for (size_t j = 0; j < record->count; j++)
        if (mirType(m, record->fields[j].type)->kind != MT_BUILTIN) return false;
    return true;
}

/** @brief Require an effect-closed native producer with scalar inputs before forwarding storage. */
static const char *checkHomeBody(MirAnalyses *a, MirBody *fn, const MirFacts *f,
                                 MirInst **call) {
    MirModule *m = a->moduleIR;
    if (fn->decl->abi != MIR_ABI_NATIVE ||
        f->effects.unknown || f->effects.reasons || f->effects.external)
        return "open-body";
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        const MirType *type = mirType(m, p->typeId);
        if (p->kind != MIR_PARAM_SCALAR || !type || type->kind != MT_BUILTIN)
            return "non-scalar-input";
    }
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (!a->values[i->uid].reached || a->values[i->uid].gaps) return "incomplete";
            switch (i->opcode) {
            case MIR_ARENA_ENTER: case MIR_ARENA_EXIT: case MIR_QUIESCE: continue;
            case MIR_CALL:
                if (*call || !mirFlowCall(a, i->callId) || mirCallSite(m, i)->abi != MIR_ABI_NATIVE)
                    return "other-call";
                for (size_t t = 0; t < i->inputs.len; t++) {
                    MirInst *arg = *(MirInst **)vecAt(&i->inputs, t);
                    const MirType *type = mirType(m, arg->typeId);
                    if (!type || type->kind != MT_BUILTIN || a->values[arg->uid].sources)
                        return "non-scalar-input";
                }
                *call = i;
                /* fall through */
            case MIR_ALLOC:
                if (!scalarRecord(m, i->typeId)) return "non-scalar-record";
                continue;
            case MIR_LOAD: case MIR_STORE:
                if (i->place.kind == MP_LOCAL && scalarRecord(m, i->typeId)) continue;
                if (i->place.kind != MP_LOCAL && i->place.kind != MP_FIELD) return "indirect-access";
                break;
            case MIR_INT: case MIR_FLOAT: case MIR_BOOL: case MIR_BINARY: case MIR_UNARY:
                break;
            default: return "unsupported-operation";
            }
            const MirType *type = mirType(m, i->typeId);
            if (!type || type->kind != MT_BUILTIN) return "non-scalar-value";
        }
    }
    return NULL;
}

/** @brief Follow a unique producer chain to prove a caller-selected allocation home. */
static const char *selectHome(MirAnalyses *a, MirBody *fn, const MirFacts *f,
                              size_t id, MirRequirement *s) {
    MirModule *m = a->moduleIR;
    if (!fn->dependency && !strcmp(fn->decl->name, "main")) return "entry";
    if (s->candidate.kind != MIR_DOMAIN_LOCAL || s->candidate.index != fn->root ||
        f->sites[id].originScope != fn->root || s->selected != 0 || s->holders)
        return "nonlocal";
    const MirType *ret = mirType(m, fn->decl->returnType);
    if (!ret || ret->kind != MT_BUILTIN) return "non-scalar-return";
    MirInst *call = NULL;
    const char *reason = checkHomeBody(a, fn, f, &call);
    if (reason) return reason;
    if (!call || call->uid != f->sites[id].uid) return "unknown-call";
    MirCallRegions *outer = mirFlowCall(a, call->callId);
    if (!outer || !mirOnly(outer->result, id)) return "ambiguous-result";

    /* Walk iteratively, independent of declaration order. Each step
     * follows the only producer. A repeated body cannot lead to a leaf. */
    for (size_t n = 0; n < m->bodies.len; n++) {
        MirBodyId target = mirCallee(m, call);
        const MirRegions *r = mirRegions(a, target);
        if (!r) return "unknown-producer";
        MirBody *callee = vecAt(&m->bodies, target);
        const MirFacts *inner = r->facts;
        /* Formal slots precede local sites, even for scalar arguments. */
        size_t producer = callee->params.len;
        if (call->typeId != callee->decl->returnType ||
            inner->siteCount != producer + 1 || !inner->exitCount || !r->sites[producer].viaResult ||
            !inner->effects.escapesAllocation || !scalarRecord(m, callee->decl->returnType))
            return "unproven-producer";
        for (size_t j = 0; j < inner->exitCount; j++)
            if (!mirOnly(inner->exits[j].result, producer)) return "ambiguous-result";
        call = NULL;
        reason = checkHomeBody(a, callee, inner, &call);
        if (reason) return reason;
        if (!call) {
            if (inner->sites[producer].producer != MIR_ALLOC) return "unknown-producer";
            s->inferred = true;
            s->selected = fn->root;
            return "fresh-chain";
        }
        if (inner->sites[producer].uid != call->uid) return "other-call";
    }
    return "recursive";
}

/** @brief A single formal root admits a separate native home. Results and
 * shared demands use the common home, regardless of today's actual aliases. */
MirArenaArg mirArenaTarget(const MirRequirement *q) {
    if (q->inferred && !q->selected && mirSingle(q->roots) && !q->result)
        return (MirArenaArg){0, q->roots->id + 1};
    return (MirArenaArg){q->selected, 0};
}

/** @brief Translate the callee's symbolic owner into a caller scope or
 * symbolic owner. An unsplit proxy supplies every overlapping demand. */
MirArenaArg mirCallTarget(const MirConstraints *solution, const MirCallRegions *map, size_t formal) {
    const MirFacts *f = solution->regions->facts;
    for (size_t k = 0; k < map->siteCount; k++) {
        size_t id = map->firstSite + k;
        size_t owner = f->sites[id].ownerSlot;
        if (!owner || owner == formal + 1) {
            const MirRequirement *q = &solution->sites[id];
            if (q->storedFresh && q->inferred) return mirArenaTarget(q);
        }
    }
    return (MirArenaArg){map->home, 0};
}

/** @brief Compare a proposed Arena with the solved lifetime for diagnostics only. */
static MirPlanComparison comparePlacement(MirBody *fn, const MirRequirement *s, size_t plan) {
    if (s->gaps || s->candidate.kind == MIR_DOMAIN_UNKNOWN) return MIR_PLAN_PARTIAL;
    if (s->roots) return MIR_PLAN_SYMBOLIC;
    if (plan == SIZE_MAX) return MIR_PLAN_MISSING;
    if (s->candidate.index == plan) return MIR_PLAN_MATCH;
    return mirOutlives(fn, plan, s->candidate.index) ? MIR_PLAN_WIDER : MIR_PLAN_SHORT;
}

/** @brief Derive per-site storage choices and retain any unsolved obligations. */
MirConstraints *mirSolveConstraints(MirAnalyses *a, MirBody *fn, const MirRegions *r) {
    Arena *mem = a->moduleIR->arena;
    const MirFacts *f = r->facts;
    MirConstraints *out = arenaAlloc(mem, sizeof *out);
    MirRequirement *q = arenaAllocZero(mem, (1 + f->siteCount) * sizeof *q);
    *out = (MirConstraints){.regions = r, .sites = q, .gaps = f->effects.reasons};
    for (size_t j = 0; j < f->siteCount; j++) {
        q[j].binding = SIZE_MAX;
        q[j].fresh = f->sites[j].producer == MIR_ALLOC;
        q[j].reuse = q[j].fresh && mirHas(f->reusable, f->sites[j].uid);
        q[j].lexical = r->sites[j].useScope;
        /* Taking the address in an inner block does not shorten the
         * lifetime of the outer slot whose contents can be overwritten. */
        if (f->sites[j].producer == MIR_ADDR)
            q[j].lexical = mirCommonScope(fn, q[j].lexical, f->sites[j].originScope);
        /* A field store versions its enclosing record. Its snapshot can
         * own a borrow even when another write replaces it before a load.
         * Use the same lexical destination as the store in collect(). */
        if (f->sites[j].producer == MIR_AGGREGATE && f->sites[j].uid < a->moduleIR->instructionCount) {
            const MirProvenance *v = &a->values[f->sites[j].uid];
            if (v->reached) q[j].binding = v->bindingScope;
        }
        q[j].roots = mirUnion(r->sites[j].viaParams, mirHas(f->params, j) ? mirOne(f->pool, j) : NULL);
        if (mirHas(f->projectionSites, j)) mirInclude(&q[j].roots, mirOne(f->pool, f->projections[j].parameter));
        q[j].result = r->sites[j].viaResult;
    }
    /* Includes fields preserved by a by-value update, even when the
     * record being copied is unreachable at all exits. */
    for (size_t j = 0; j < f->siteCount; j++) retain(q, mirOne(f->pool, j), f->writes[j]);
    collect(a, fn, f, q, out);
    for (size_t j = 0; j < f->siteCount; j++) {
        q[j].lexical = mirCommonScope(fn, q[j].lexical, q[j].binding);
        /* Re-entering a loop must not invalidate storage still cached in
         * an activation-local cell, including a cell lent to its callee. */
        if (q[j].reuse) q[j].lexical = mirCommonScope(fn, q[j].lexical, fn->root);
    }
    propagate(fn, q, f->siteCount);
    for (size_t j = 0; j < f->siteCount; j++) {
        MirRequirement *s = &q[j];
        const MirSite *site = &f->sites[j];
        s->candidate = domain(s);
        s->selected = s->fresh ? SIZE_MAX : site->originScope;
        if (!s->fresh) continue;
        if (!a->values[site->uid].reached) continue;
        s->comparison = comparePlacement(fn, s, r->sites[j].placement);
        /* A parameter retains its own allocation authority. Multiple
         * owners or a return require the common caller lifetime. */
        size_t scope = s->roots || s->result ? MIR_CALLER_REGION : s->lexical;
        if (s->gaps || !mirOutlives(fn, scope, site->originScope)) continue;
        s->selected = scope;
        s->inferred = true;
        if (site->producer != MIR_CALL) continue;
        MirCallRegions *map = mirFlowCall(a, s->callId);
        /* A simple local result cannot rule out other escaping allocations
         * hidden behind the same ABI slot. Keep the caller home unless the
         * producer chain, owner edges or aggregate summary close that gap. */
        if (scope == fn->root && site->originScope == scope && !s->reuse && !s->storedFresh && !s->aggregateResult &&
            !s->holders && !s->payload && map->siteCount == 1 &&
            scalarRecord(a->moduleIR, ((MirBody *)vecAt(&a->moduleIR->bodies, map->targetBody))->decl->returnType) &&
            (fn->dependency || strcmp(fn->decl->name, "main"))) {
            s->selected = 0;
            s->homeReason = out->gaps ? "incomplete" : selectHome(a, fn, f, j, s);
        } else s->homeReason = s->reuse ? "reuse" : s->result ? "return" : "holder";
        map->home = map->firstSite == j ? s->selected : mirCommonScope(fn, map->home, s->selected);
    }
    return out;
}
