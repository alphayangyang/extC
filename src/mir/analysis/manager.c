#include "analysis_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/** @brief Allocate an initially empty analysis cache owned by the MIR module. */
MirAnalyses *mirAnalyses(MirModule *unit, MirOrigins *origins) {
    MirAnalyses *a = arenaAllocZero(unit->arena, sizeof *a);
    a->moduleIR = unit;
    a->origins = origins;
    a->revision = unit->revision;
    return a;
}

/** @brief Discard all cached results when the module revision changes. */
static void refresh(MirAnalyses *a) {
    if (a->revision != a->moduleIR->revision) {
        a->facts = NULL;
        a->paths = NULL;
        a->values = NULL;
        a->regions = NULL;
        a->constraints = NULL;
        a->calls = NULL;
        a->layouts = NULL;
        a->capabilities = NULL;
        a->globalEffects = NULL;
        a->control = NULL;
        a->controlComplete = false;
        a->validity = NULL;
        a->activity = NULL;
        a->suspension = NULL;
        a->execution = NULL;
        a->completed = NULL;
        a->outcomes = NULL;
        a->borrows = NULL;
        a->storage = NULL;
        a->valueCaps = NULL;
        a->contracts = NULL;
        a->bounds = NULL;
        a->transfers = NULL;
        a->inlining = NULL;
        a->reclamation = NULL;
        a->revision = a->moduleIR->revision;
    }
}

/** @brief Share one reclamation decision across the current module revision. */
const MirReclamation *mirReclamation(MirAnalyses *a) {
    refresh(a);
    if (!a->reclamation) {
        bool timing = getenv("EXTC_DBG_TIME") != NULL;
        clock_t t = timing ? clock() : 0;
        a->reclamation = mirInferReclamation(a);
        if (timing) fprintf(stderr, "[gc-time] plan %.6f s\n", (double)(clock() - t) / CLOCKS_PER_SEC);
    }
    return a->reclamation;
}

/** @brief Cache module-wide inlining decisions and reject invalid body indices. */
const MirInlineAdvice *mirInlineAdvice(MirAnalyses *a, MirBodyId id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    if (!a->inlining) a->inlining = mirInferInlining(a);
    return a->inlining + id;
}

/** @brief Cache immutable type decisions independently of body flow. */
const MirValueCapabilities *mirValueCapabilities(MirAnalyses *a, MirTypeId id) {
    refresh(a);
    MirModule *m = a->moduleIR;
    if (!mirType(m, id)) return NULL;
    if (!a->valueCaps)
        a->valueCaps = arenaAllocZero(m->arena, m->types.len * sizeof *a->valueCaps);
    if (!a->valueCaps[id]) {
        a->valueCaps[id] = arenaAlloc(m->arena, sizeof **a->valueCaps);
        *a->valueCaps[id] = mirClassifyValue(m, id);
    }
    return a->valueCaps[id];
}

/** @brief Resolve use-site semantics after resolving parameter contracts. */
const MirTransfers *mirTransfers(MirAnalyses *a, MirBodyId id) {
    refresh(a);
    MirModule *m = a->moduleIR;
    if (id >= m->bodies.len) return NULL;
    if (!a->transfers)
        a->transfers = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->transfers);
    if (!a->transfers[id])
        a->transfers[id] = mirResolveTransfers(a, vecAt(&m->bodies, id));
    return a->transfers[id];
}

/** @brief Share the same normal exits between heap flow and full control queries. */
static void ensureReturns(MirAnalyses *a) {
    if (!a->control) a->control = mirInferReturns(a);
}

/** @brief Compute heap exits after return reachability and before access checks. */
static void ensureFlow(MirAnalyses *a) {
    if (!a->facts) {
        MirModule *m = a->moduleIR;
        a->values = arenaAllocZero(m->arena, (m->instructionCount + 1) * sizeof *a->values);
        ensureReturns(a);
        a->facts = mirSolve(a);
    }
}

/** @brief Cache the conjunction of independent summaries at a stable call id. */
const MirCallContract *mirCallContract(MirAnalyses *a, const MirInst *i) {
    refresh(a);
    MirModule *m = a->moduleIR;
    if (!i || !mirCallSite(m, i)) return NULL;
    if (!a->bounds) a->bounds = arenaAllocZero(m->arena, m->calls.len * sizeof *a->bounds);
    if (!a->bounds[i->callId]) a->bounds[i->callId] = mirResolveCall(a, i);
    return a->bounds[i->callId];
}

/** @brief Cache parameter proofs for one module revision. */
const MirParamContract *mirParamContract(MirAnalyses *a, MirBodyId id, size_t index) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    MirBody *fn = vecAt(&a->moduleIR->bodies, id);
    if (index >= fn->params.len) return NULL;
    ensureFlow(a);
    if (!a->contracts) mirInferContracts(a);
    return &a->contracts[id][index];
}

/** @brief Solve module flow lazily and return the requested body's summary. */
const MirFacts *mirFacts(MirAnalyses *a, size_t id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    ensureFlow(a);
    return &a->facts[id];
}

/** @brief Generate diagnostic retention paths only for bodies that request them. */
const MirPaths *mirPaths(MirAnalyses *a, size_t id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    if (!a->paths)
        a->paths = arenaAllocZero(a->moduleIR->arena, a->moduleIR->bodies.len * sizeof *a->paths);
    if (!a->paths[id])
        a->paths[id] = mirCollectPaths(a->moduleIR, a->origins, vecAt(&a->moduleIR->bodies, id));
    return a->paths[id];
}

/** @brief Return flow evidence only for a reached instruction in this revision. */
const MirProvenance *mirProvenance(MirAnalyses *a, size_t uid) {
    refresh(a);
    if (uid >= a->moduleIR->instructionCount) return NULL;
    ensureFlow(a);
    return a->values[uid].reached ? &a->values[uid] : NULL;
}

/** @brief Cache exit-specific regions only when the site's flow analysis completed. */
const MirRegions *mirRegions(MirAnalyses *a, size_t id) {
    const MirFacts *facts = mirFacts(a, id);
    if (!facts || facts->limit) return NULL;
    MirModule *m = a->moduleIR;
    if (!a->regions)
        a->regions = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->regions);
    if (!a->regions[id])
        a->regions[id] = mirInferRegions(a, vecAt(&m->bodies, id), facts);
    return a->regions[id];
}

/** @brief Solve a body's placement requirements once its regions are available. */
const MirConstraints *mirConstraints(MirAnalyses *a, MirBodyId id) {
    const MirRegions *r = mirRegions(a, id);
    if (!r) return NULL;
    MirModule *m = a->moduleIR;
    if (!a->constraints)
        a->constraints = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->constraints);
    if (!a->constraints[id])
        a->constraints[id] = mirSolveConstraints(a, vecAt(&m->bodies, id), r);
    return a->constraints[id];
}

/** @brief Share propagated capability demands among all body queries. */
const MirCapabilities *mirCapabilities(MirAnalyses *a, size_t id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    if (!a->capabilities) a->capabilities = mirInferCapabilities(a);
    return &a->capabilities[id];
}

/** @brief Access summaries are mutually dependent across calls and back edges. */
const MirValidity *mirValidity(MirAnalyses *a, MirBodyId id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    if (!a->validity) a->validity = mirInferValidity(a);
    return &a->validity[id];
}

/** @brief Share one global-effect solution across callers for this revision. */
const MirGlobalEffects *mirGlobalEffects(MirAnalyses *a, MirBodyId id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    if (!a->globalEffects) a->globalEffects = mirInferGlobals(a);
    return &a->globalEffects[id];
}

/** @brief Recompute all control summaries after any callee changes. */
const MirControl *mirControl(MirAnalyses *a, MirBodyId id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    if (!a->controlComplete) {
        ensureReturns(a);
        mirInferControl(a);
        a->controlComplete = true;
    }
    return &a->control[id];
}

/** @brief Solve explicit owner activity separately from physical storage. */
const MirActivity *mirActivity(MirAnalyses *a, MirBodyId id) {
    refresh(a);
    MirModule *m = a->moduleIR;
    if (id >= m->bodies.len) return NULL;
    if (!a->activity) a->activity = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->activity);
    if (!a->activity[id]) a->activity[id] = mirInferActivity(a, vecAt(&m->bodies, id));
    return a->activity[id];
}

/** @brief Cache a body's lifetime check against its current placement solution. */
const MirBorrow *mirBorrow(MirAnalyses *a, MirBodyId id) {
    const MirConstraints *solution = mirConstraints(a, id);
    if (!solution) return NULL;
    MirModule *m = a->moduleIR;
    if (!a->borrows)
        a->borrows = arenaAllocZero(m->arena, m->bodies.len * sizeof *a->borrows);
    if (!a->borrows[id])
        a->borrows[id] = mirCheckBorrow(a, vecAt(&m->bodies, id), solution);
    return a->borrows[id];
}

/** @brief Compute storage decisions for all bodies together after validating the body id. */
const MirStorage *mirStorage(MirAnalyses *a, size_t id) {
    refresh(a);
    if (id >= a->moduleIR->bodies.len) return NULL;
    if (!a->storage) a->storage = mirInferStorage(a);
    return &a->storage[id];
}

/** @brief Match reached direct calls to callee parameters and projected field arguments. */
static void mapCalls(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    a->calls = arenaAllocZero(m->arena, m->calls.len * sizeof *a->calls);
    for (size_t j = 0; j < m->calls.len; j++) a->calls[j].targetBody = SIZE_MAX;
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        if (!mirRegions(a, j)) continue;
        for (size_t k = 0; k < fn->blocks.len; k++) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < b->code.len; n++) {
                MirInst *i = *(MirInst **)vecAt(&b->code, n);
                if (i->opcode != MIR_CALL || !a->values[i->uid].reached) continue;
                MirBodyId target = mirCallee(m, i);
                if (!mirRegions(a, target)) continue;
                MirBody *callee = vecAt(&m->bodies, target);
                if (i->inputs.len != callee->params.len) continue;
                const MirSet *args = a->values[i->uid].fieldArguments;
                size_t count = i->inputs.len;
                if (args) count += mirCount(a->facts[target].projectionSites);
                else if (count) {
                    MirSet *plain = arenaAlloc(m->arena, count * sizeof *plain);
                    for (size_t t = 0; t < count; t++) {
                        MirInst *arg = i->inputs.data[t];
                        plain[t] = a->values[arg->uid].sources;
                    }
                    args = plain;
                }
                a->calls[i->callId] = (MirCallRegions){
                    .caller = j, .targetBody = target,
                    .home = b->scope, /* non-escaping calls borrow the current activation */
                    .argumentCount = i->inputs.len,
                    .sourceCount = count, .arguments = args, .result = a->values[i->uid].sources};
            }
        }
    }
}

/** @brief Resolve a call's source mapping before the caller's placement is known. */
MirCallRegions *mirFlowCall(MirAnalyses *a, MirCallSiteId id) {
    refresh(a);
    if (id >= a->moduleIR->calls.len) return NULL;
    if (!a->calls) mapCalls(a);
    return a->calls[id].targetBody == SIZE_MAX ? NULL : &a->calls[id];
}

/** @brief Complete a valid call mapping by solving the caller's placement constraints. */
const MirCallRegions *mirCallRegions(MirAnalyses *a, MirCallSiteId id) {
    MirCallRegions *map = mirFlowCall(a, id);
    if (map) mirConstraints(a, map->caller);
    return map;
}

/** @brief Cache hidden Arena, reuse and indirect-read slots for each declared ABI. */
const MirAbiLayout *mirAbiLayout(MirAnalyses *a, MirDeclId id) {
    refresh(a);
    MirModule *m = a->moduleIR;
    const MirDecl *d = mirDecl(m, id);
    if (!d) return NULL;
    if (!a->layouts)
        a->layouts = arenaAllocZero(m->arena, m->declarations.len * sizeof *a->layouts);
    if (a->layouts[id]) return a->layouts[id];
    MirAbiLayout *l = arenaAllocZero(m->arena, sizeof *l);
    *l = (MirAbiLayout){.abi = d->abi, .home = SIZE_MAX, .paramCount = d->parameterTypes.len};
    if (d->abi == MIR_ABI_NATIVE && d->bodyId != SIZE_MAX) {
        MirBody *fn = vecAt(&m->bodies, d->bodyId);
        const MirCapabilities *caps = mirCapabilities(a, fn->id);
        if (caps->missingHome || (caps->unresolved & MIR_CAP_ALLOC) || !mirRegions(a, fn->id) ||
            mirFacts(a, fn->id)->effects.unknown) l->blocked = "unknown allocation demand";
        else {
            if (caps->abiScopes[0]) l->home = 0;
            l->ownerHomes = caps->ownerHomes;
            const MirConstraints *solution = mirConstraints(a, fn->id);
            const MirFacts *f = solution->regions->facts;
            for (size_t j = 0; f->reusable && j < f->siteCount; j++) {
                const MirSite *site = &f->sites[j];
                if (site->producer == MIR_ALLOC && !solution->sites[j].selected &&
                    mirHas(f->reusable, site->uid))
                    mirInclude(&l->reuse, mirOne(f->pool, site->uid));
            }
            l->firstParam = (l->home != SIZE_MAX) + mirCount(l->ownerHomes) + mirCount(l->reuse);
        }
    } else if (d->abi != MIR_ABI_C) l->blocked = "unknown calling convention or body";
    if (!l->blocked && d->abi == MIR_ABI_NATIVE && l->paramCount) {
        bool *slots = arenaAllocZero(m->arena, l->paramCount * sizeof *slots);
        for (size_t j = 0; j < l->paramCount; j++) {
            const MirParamContract *c = mirParamContract(a, d->bodyId, j);
            slots[j] = c && c->readProven;
        }
        l->indirectRead = slots;
    }
    a->layouts[id] = l;
    return l;
}

/** @brief Check the final storage demand for both check-only clients and C export wrappers. */
const char *mirExportError(MirAnalyses *a, const MirBody *fn) {
    if (!mirAbiLayout(a, fn->decl->id)->firstParam &&
        mirStorage(a, fn->id)->scopes[0] == MIR_STORAGE_OMIT) return NULL;
    return arenaPrintf(a->moduleIR->arena, "`@export` on `%s`, which takes a hidden arena parameter"
                       " that C callers cannot supply", fn->decl->boundary->symbol);
}
