/* Region demands are computed after the points-to fixed point. Use the same
 * selected targets as storage, including independently solved allocations. */
#include "analysis_internal.h"

typedef struct {
    const MirRegions *regions;
    const MirConstraints *constraints;
    unsigned *scopes, *params;
    bool *abiScopes;
    MirCapabilities *out;
} Demands;

typedef struct {
    Demands *caller, *callee;
    const MirCallRegions *map;
} CallEdge;

/** @brief Union permission or gap bits and report whether the mask grew. */
static bool add(unsigned *mask, unsigned bits) {
    unsigned old = *mask;
    *mask |= bits;
    return old != *mask;
}

/** @brief Route permissions to formal paths or concrete storage scopes, recording unresolved homes. */
static bool requireSites(Demands *d, MirSet sources, unsigned bits) {
    const MirFacts *f = d->regions->facts;
    bool changed = false;
    for (; sources && bits; sources = sources->rest) {
        size_t j = sources->id;
        const MirSite *s = &f->sites[j];
        if (mirHas(f->params, j) || mirHas(f->projectionSites, j)) {
            changed |= add(&d->params[j], bits);
            continue;
        }
        size_t scope = s->producer == MIR_ADDR || s->producer == MIR_ENV || s->producer == MIR_AGGREGATE ?
                       s->originScope : d->constraints->sites[j].selected;
        if (scope < d->out->scopeCount) changed |= add(&d->scopes[scope], bits);
        else {
            changed |= add(&d->out->unresolved, bits);
            changed |= add(&d->out->reasons, MIR_GAP_PLACEMENT);
        }
    }
    return changed;
}

/** @brief Record allocation authority on the owner slot or physical Arena
 * actually used. A forwarded owner slot does not demand a second S0. */
static bool requireArena(Demands *d, MirArenaArg arg) {
    if (arg.ownerSlot) {
        size_t owner = arg.ownerSlot - 1;
        if (owner < d->out->paramCount) {
            bool changed = mirInclude(&d->out->ownerHomes, mirOne(d->regions->facts->pool, owner));
            return add(&d->params[owner], MIR_CAP_ALLOC) || changed;
        }
    } else if (arg.scope < d->out->scopeCount) {
        bool changed = !d->abiScopes[arg.scope];
        d->abiScopes[arg.scope] = true;
        return add(&d->scopes[arg.scope], MIR_CAP_ALLOC) || changed;
    }
    d->out->missingHome = true;
    add(&d->out->reasons, MIR_GAP_PLACEMENT);
    return add(&d->out->unresolved, MIR_CAP_ALLOC);
}

/** @brief Collect local demands and mapped call edges for later interprocedural propagation. */
static void collect(MirAnalyses *a, Demands *all, MirBody *fn, Vec *calls) {
    Demands *d = &all[fn->id];
    const MirRegions *r = d->regions;
    if (!r) return;
    const MirFacts *f = r->facts;
    for (size_t j = 0; j < f->siteCount; j++) {
        if (r->sites[j].viaResult || r->sites[j].viaParams)
            requireSites(d, mirOne(f->pool, j), MIR_CAP_RETAIN);
        const MirSite *s = &f->sites[j];
        /* Only actual storage demand introduces a hidden Arena parameter. */
        if (s->producer == MIR_ALLOC && a->values[s->uid].reached)
            requireArena(d, mirArenaTarget(&d->constraints->sites[j]));
    }
    for (size_t j = 0; j < d->out->scopeCount; j++)
        if (d->scopes[j] & MIR_CAP_ALLOC) d->abiScopes[j] = true;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (!a->values[i->uid].reached) continue;
            if (i->place.base && (i->opcode == MIR_LOAD || i->opcode == MIR_STORE)) {
                unsigned bits = i->opcode == MIR_LOAD ? MIR_CAP_READ : MIR_CAP_WRITE;
                MirSet sources = a->values[i->place.base->uid].sources;
                if (!sources) {
                    d->out->unresolved |= bits;
                    d->out->reasons |= MIR_GAP_SOURCE;
                }
                requireSites(d, sources, bits);
            }
            if (i->opcode == MIR_SYNC) {
                for (size_t n = 0; n < i->inputs.len; n++) {
                    MirInst *arg = *(MirInst **)vecAt(&i->inputs, n);
                    unsigned bits = MIR_CAP_READ;
                    if (i->data.sync == MIR_SNAPSHOT_RELEASE) bits |= MIR_CAP_WRITE;
                    requireSites(d, a->values[arg->uid].sources, bits);
                }
            }
            if (i->opcode != MIR_CALL) continue;
            if (mirForeign(a->moduleIR, i) || mirMemoryOp(a->moduleIR, i)) {
                for (size_t n = 0; n < i->inputs.len; n++) {
                    Primitive op = mirMemoryOp(a->moduleIR, i);
                    unsigned x = op ? mirPrimitiveAccess(op, n) : mirForeignAccess(a->moduleIR, i, n);
                    unsigned bits = (x & MIR_ACCESS_READ ? MIR_CAP_READ : 0) |
                                    (x & MIR_ACCESS_WRITE ? MIR_CAP_WRITE : 0) |
                                    (x & MIR_ACCESS_RETAIN ? MIR_CAP_RETAIN : 0);
                    MirInst *arg = *(MirInst **)vecAt(&i->inputs, n);
                    if (bits) requireSites(d, a->values[arg->uid].sources, bits);
                }
                continue;
            }
            MirOutput output = mirCallSite(a->moduleIR, i)->output;
            if (output && i->inputs.len) {
                MirInst *arg = *(MirInst **)vecAt(&i->inputs, i->inputs.len - 1);
                if (mirIsView(mirType(a->moduleIR, arg->typeId)))
                    requireSites(d, a->values[arg->uid].sources, MIR_CAP_READ);
            }
            if (output == MIR_IO_OUT || output == MIR_IO_ERR) {
                MirInst *self = *(MirInst **)vecAt(&i->inputs, 0);
                requireSites(d, a->values[self->uid].sources, MIR_CAP_READ);
            }
            const MirCallRegions *map = mirCallRegions(a, i->callId);
            if (map) *(CallEdge *)vecPush(calls) = (CallEdge){d, &all[map->targetBody], map};
        }
        if (b->term == MIR_TRAP) requireSites(d, a->values[b->value->uid].sources, MIR_CAP_READ);
    }
}

/** @brief Translate a callee's Arena and access demands through a single call mapping.
 *
 * Retention is relative to an exit. A caller may discard a returned value
 * or overwrite a field, so only its own exit graph determines RETAIN. */
static bool propagate(CallEdge *edge) {
    Demands *d = edge->caller, *callee = edge->callee;
    const MirCallRegions *map = edge->map;
    unsigned home = callee->scopes[0] & (MIR_CAP_READ | MIR_CAP_WRITE | MIR_CAP_ALLOC);
    bool changed = false;
    if (map->home < d->out->scopeCount) {
        changed |= add(&d->scopes[map->home], home);
        if (callee->abiScopes[0] && !d->abiScopes[map->home]) {
            d->abiScopes[map->home] = true;
            changed = true;
        }
    } else if (home || callee->abiScopes[0]) {
        if (callee->abiScopes[0]) d->out->missingHome = true;
        changed |= add(&d->out->unresolved, home);
        changed |= add(&d->out->reasons, MIR_GAP_PLACEMENT);
    }
    for (MirSet s = callee->out->ownerHomes; s; s = s->rest)
        changed |= requireArena(d, mirCallTarget(d->constraints, map, s->id));
    for (size_t k = 0; k < map->sourceCount; k++) {
        unsigned bits = callee->params[k] & (MIR_CAP_READ | MIR_CAP_WRITE);
        if (!bits) continue;
        MirSet sources = map->arguments[k];
        if (!sources) {
            changed |= add(&d->out->unresolved, bits);
            changed |= add(&d->out->reasons, MIR_GAP_SOURCE);
        }
        changed |= requireSites(d, sources, bits);
    }
    changed |= add(&d->out->reasons, callee->out->reasons);
    return changed;
}

/** @brief Solve call dependencies before collapsing field paths to ABI parameters. */
MirCapabilities *mirInferCapabilities(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    size_t n = m->bodies.len;
    MirCapabilities *out = arenaAllocZero(m->arena, n * sizeof *out);
    Demands *all = arenaAllocZero(m->arena, n * sizeof *all);
    Vec calls;
    vecInit(&calls, m->arena, sizeof(CallEdge));
    for (size_t j = 0; j < n; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        Demands *d = &all[j];
        d->constraints = mirConstraints(a, j);
        d->regions = d->constraints ? d->constraints->regions : NULL;
        d->out = &out[j];
        d->abiScopes = arenaAllocZero(m->arena, fn->parents.len * sizeof(bool));
        d->scopes = arenaAllocZero(m->arena, fn->parents.len * sizeof(unsigned));
        const MirFacts *f = &a->facts[j];
        size_t slots = fn->params.len + mirCount(f->projectionSites);
        d->params = arenaAllocZero(m->arena, (1 + slots) * sizeof(unsigned));
        out[j] = (MirCapabilities){.scopeCount = fn->parents.len, .paramCount = fn->params.len,
                                   .abiScopes = d->abiScopes,
                                   .scopes = d->scopes, .params = d->params,
                                   .reasons = f->effects.reasons};
        /* Formal reference regions may overlap even when their names differ. */
        if (mirCount(f->params) > 1) out[j].reasons |= MIR_GAP_ALIAS;
        for (unsigned bit = MIR_CAP_READ; bit <= MIR_CAP_RETAIN; bit <<= 1)
            if (mirEffectEvidence(f, (MirCapability)bit).confidence == MIR_PROVEN_ABSENT)
                out[j].provenAbsent |= bit;
    }
    for (size_t j = 0; j < n; j++) collect(a, all, vecAt(&m->bodies, j), &calls);
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < calls.len; j++) changed |= propagate(vecAt(&calls, j));
    } while (changed);
    /* Only collapse field demands to ABI parameters after propagation.
     * The record and the pointed-to object can occupy different Arenas. */
    for (size_t j = 0; j < n; j++) {
        const MirFacts *f = &a->facts[j];
        for (MirSet s = f->projectionSites; s; s = s->rest) {
            size_t k = s->id;
            all[j].params[f->projections[k].parameter] |= all[j].params[k];
        }
        out[j].partial = out[j].reasons != 0;
    }
    return out;
}

/** @brief Report a known missing grant before considering incomplete demand information.
 *
 * Missing entries grant nothing. Report the first known gap, even when
 * the full set of demands cannot be determined. */
MirCapabilityCheck mirCheckCapabilities(const MirCapabilities *needs, MirGrants grants) {
    if (!needs) return (MirCapabilityCheck){.status = MIR_INCOMPLETE};
    for (size_t j = 0; j < needs->scopeCount; j++) {
        unsigned have = grants.scopes && j < grants.scopeCount ? grants.scopes[j] : 0;
        unsigned gap = needs->scopes[j] & ~have;
        if (gap) return (MirCapabilityCheck){MIR_MISSING_SCOPE, j, gap};
    }
    for (size_t j = 0; j < needs->paramCount; j++) {
        unsigned have = grants.params && j < grants.paramCount ? grants.params[j] : 0;
        unsigned gap = needs->params[j] & ~have;
        if (gap) return (MirCapabilityCheck){MIR_MISSING_PARAM, j, gap};
    }
    return (MirCapabilityCheck){
        .status = needs->partial || needs->unresolved ? MIR_INCOMPLETE : MIR_DEMANDS_COVERED};
}
