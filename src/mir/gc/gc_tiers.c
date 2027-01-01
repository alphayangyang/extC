/* Whole-unit refinements after placement. The event protocol counts every
 * persistent reference and bounds a synchronous zero-count cascade. */
#include "analysis_internal.h"
#include <string.h>

static MirInst *instruction(MirBlock *b, size_t k) { return *(MirInst **)vecAt(&b->code, k); }

/** @brief Prove that all allocated storage remains anchored until the entry region ends.
 *
 * Every allocation remains anchored until the entry Arena is released.
 * Reference fields may be initialized through a transparent helper only
 * when all calls prove the incoming slot empty. No local reference drops.
 */
static bool idle(MirAnalyses *a, MirReclamation *gc) {
    MirModule *m = a->moduleIR;
    if (gc->multi || gc->views || gc->arrays) return false;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirInlineAdvice *graph = mirInlineAdvice(a, j);
        if (graph->hasLoop || graph->recursive) return false;
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = instruction(b, l);
                if (i->opcode == MIR_ALLOC) {
                    MirInst *next = l + 1 < b->code.len ? instruction(b, l + 1) : NULL;
                    if (fn->dependency || strcmp(fn->decl->name, "main") || b->scope != fn->root ||
                        !next || next->opcode != MIR_STORE || next->place.kind != MP_LOCAL ||
                        !next->declaration || next->value != i || next->data.join) return false;
                }
                if (i->opcode == MIR_CALL && !mirProviderCall(i) && !mirCallSite(m, i)->output &&
                    mirCallee(m, i) >= m->bodies.len) return false;
                if (i->opcode != MIR_STORE || !gc->layouts[i->typeId].width) continue;
                if (i->place.kind == MP_LOCAL && i->declaration && !i->data.join &&
                    b->scope == fn->root) continue;
                if (!(gc->points[i->uid].edge & MIR_EDGE_FIRST)) return false;
            }
        }
    }
    return true;
}

enum { MAX_CASCADE = 256 };
typedef struct Child { MirTypeId to; struct Child *next; } Child;

/** @brief Check bounds for cascading releases and incoming counts over the type graph.
 *
 * A full slot can contain at most one child per reference field. Counting
 * every syntactic store (including duplicates) overestimates this fanout.
 * Resolve leaves first. Unresolved vertices are cyclic or depend on a cycle.
 * A sum over the unfolded DAG also bounds a shared child's incoming count.
 */
static const char *bound(MirModule *m, MirReclamation *gc, Child **edges, size_t roots) {
    size_t *weight = arenaAllocZero(m->arena, m->types.len * sizeof *weight);
    size_t pending = gc->pools, max = 0;
    while (pending) {
        size_t before = pending;
        for (size_t t = 1; t < m->types.len; ++t) {
            if (!gc->heapMaps[t].pool || weight[t]) continue;
            size_t sum = 1;
            for (Child *e = edges[t]; e; e = e->next) {
                if (!weight[e->to]) { sum = 0; break; }
                sum += weight[e->to];
                if (sum > MAX_CASCADE) return "cascade-bound";
            }
            if (!sum) continue;
            weight[t] = sum;
            if (max < sum) max = sum;
            --pending;
        }
        if (before == pending) return "possible-cycle";
    }
    /* One extra temporary holder during increment-before-decrement. */
    gc->eventBound = (roots + 1) * max;
    return gc->eventBound > MAX_CASCADE ? "holder-bound" : NULL;
}

/** @brief Return the first gap in the event-based reclamation proof, or NULL when all
 * obligations hold. */
static const char *event(MirAnalyses *a, MirReclamation *gc) {
    MirModule *m = a->moduleIR;
    if (m->bodies.len != 1 || gc->calls) return "call-ownership";
    if (gc->multi || gc->arrays || gc->views) return "region-or-view";
    MirBody *fn = vecAt(&m->bodies, 0);
    if (fn->params.len || gc->layouts[fn->decl->returnType].width) return "boundary";
    Child **edges = arenaAllocZero(m->arena, m->types.len * sizeof *edges);
    size_t roots = 0;
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        size_t borrowedUntil = 0;
        for (size_t l = 0; l < b->code.len; ++l) {
            MirInst *i = instruction(b, l);
            if (i->opcode == MIR_CALL && !mirProviderCall(i) && !mirCallSite(m, i)->output) return "call-ownership";
            if (i->opcode == MIR_ADDR || i->opcode == MIR_RESERVE || i->opcode == MIR_END)
                return "indirect-holder";
            if (mirScopeExit(i) && borrowedUntil > l) return "borrow-across-exit";
            if (!gc->layouts[i->typeId].width) continue;
            const MirType *t = mirType(m, i->typeId);
            if (t->kind != MT_REF || !gc->heapMaps[t->element].pool) return "aggregate-holder";
            if (i->opcode == MIR_ALLOC) {
                MirInst *next = l + 1 < b->code.len ? instruction(b, l + 1) : NULL;
                if (!next || next->opcode != MIR_STORE || next->place.kind != MP_LOCAL ||
                    next->value != i || gc->lastUse[i->uid] != l + 1) return "unanchored-result";
            } else if (i->opcode == MIR_LOAD) {
                if (gc->lastUse[i->uid] > borrowedUntil) borrowedUntil = gc->lastUse[i->uid];
            } else if (i->opcode == MIR_STORE) {
                /* Operands borrowed for this store are valid through the
                 * increment. No borrow may depend on a previous holder later. */
                if (borrowedUntil > l) return "borrow-across-release";
                if (i->place.kind == MP_LOCAL) {
                    roots += i->declaration;
                } else {
                    const MirInst *owner = gc->owners[i->uid];
                    if (i->place.kind != MP_FIELD || !owner || owner != i->place.base)
                        return "untracked-holder";
                    if (i->value->opcode == MIR_NULL) continue;
                    MirTypeId from = mirType(m, owner->typeId)->element;
                    Child *e = arenaAlloc(m->arena, sizeof *e);
                    *e = (Child){t->element, edges[from]};
                    edges[from] = e;
                }
            } else if (i->opcode != MIR_NULL) return "untracked-value";
        }
    }
    return bound(m, gc, edges, roots);
}

/** @brief Prefer a proven idle lifetime, then event reclamation, retaining sweep for the
 * remaining units. */
MirGcTier mirRefineTier(MirAnalyses *a, MirReclamation *gc) {
    if (idle(a, gc)) return MIR_GC_IDLE;
    gc->eventGap = event(a, gc);
    return gc->eventGap ? MIR_GC_SWEEP : MIR_GC_EVENT;
}
