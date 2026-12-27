#include "analysis_internal.h"

/** @brief Read the lexical parent of a known scope in this body.
 *
 * Parents precede children, including across sibling subtrees. S0 is the
 * supplied home, S1 the activation, and deeper scopes are lexical blocks. */
static size_t parentOf(MirBody *fn, size_t s) {
    return *(size_t *)vecAt(&fn->parents, s);
}

/** @brief Test lexical ancestry without conflating siblings at the same depth. */
bool mirOutlives(MirBody *fn, size_t outer, size_t inner) {
    if (outer >= fn->parents.len || inner >= fn->parents.len) return false;
    while (inner > outer) inner = parentOf(fn, inner);
    return inner == outer;
}

/** @brief Join two optional storage deadlines at their nearest common ancestor. */
size_t mirCommonScope(MirBody *fn, size_t x, size_t y) {
    if (x == SIZE_MAX) return y;
    if (y == SIZE_MAX) return x;
    while (x != y) {
        if (x > y) x = parentOf(fn, x);
        else y = parentOf(fn, y);
    }
    return x;
}

/** @brief Close one exit's heap graph before merging its result and parameter paths.
 *
 * Keep the roots separate for each exit. Close the heap graph before
 * merging exits so that mutually exclusive edges never compose here. */
static void inferExit(Arena *mem, const MirFacts *f, const MirExit *x,
                      MirRegion *sites, MirRegionExit *out) {
    MirSet *reach = arenaAllocZero(mem, (f->siteCount + 1) * sizeof *reach);
    for (MirSet s = x->live; s; s = s->rest) {
        size_t j = s->id;
        reach[j] = mirOne(f->pool, j);
        for (size_t k = 0; k < f->width; k++)
            mirInclude(&reach[j], x->edges[j * f->width + k]);
    }
    for (MirSet s = x->live; s; s = s->rest) {
        size_t k = s->id;
        for (MirSet t = x->live; t; t = t->rest) {
            size_t j = t->id;
            if (mirHas(reach[j], k)) mirInclude(&reach[j], reach[k]);
        }
    }
    MirSet *owners = arenaAllocZero(mem, (1 + f->siteCount) * sizeof *owners);
    out->viaParams = owners;
    for (MirSet s = x->result; s; s = s->rest)
        mirInclude(&out->viaResult, reach[s->id]);
    for (MirSet s = mirIntersect(mirUnion(f->params, f->projectionSites), x->live); s; s = s->rest) {
        size_t j = s->id;
        size_t root = mirHas(f->params, j) ? j : f->projections[j].parameter;
        for (MirSet t = mirWithout(reach[j], mirOne(f->pool, j)); t; t = t->rest)
            mirInclude(&owners[t->id], mirOne(f->pool, root));
    }
    for (size_t j = 0; j < f->siteCount; j++) {
        sites[j].viaResult |= mirHas(out->viaResult, j);
        mirInclude(&sites[j].viaParams, owners[j]);
    }
}

/** @brief Combine per-exit ownership with lexical uses and optional placement comparisons. */
MirRegions *mirInferRegions(MirAnalyses *a, MirBody *fn, const MirFacts *f) {
    Arena *mem = a->moduleIR->arena;
    MirRegions *r = arenaAlloc(mem, sizeof *r);
    MirRegion *sites = arenaAllocZero(mem, (1 + f->siteCount) * sizeof *sites);
    MirRegionExit *exits = arenaAllocZero(mem, (1 + f->exitCount) * sizeof *exits);
    *r = (MirRegions){f, sites, exits};
    for (size_t j = 0; j < f->siteCount; j++) {
        const MirSite *s = &f->sites[j];
        sites[j].useScope = SIZE_MAX;
        sites[j].placement = SIZE_MAX;
        if (a->origins->comparePlan && (s->producer == MIR_ALLOC || s->producer == MIR_CALL))
            sites[j].placement = mirArenaOperand(fn, a->origins, s->originScope, s->uid);
    }
    /* Values are block-local. Every operand has a defining instruction
     * in the same scope, including the read of a cross-block binding. */
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const MirCallSite *call = mirCallSite(a->moduleIR, i);
            /* The group consumes its saved inputs at a later join, even
             * if this registration took place inside an inner loop. */
            if (call && call->group) {
                for (size_t n = 0; n < i->inputs.len; n++) {
                    const MirInst *arg = *(MirInst **)vecAt(&i->inputs, n);
                    for (MirSet s = a->values[arg->uid].sources; s; s = s->rest) {
                        MirRegion *site = &sites[s->id];
                        site->useScope = mirCommonScope(fn, site->useScope, call->group);
                    }
                }
            }
            for (MirSet used = a->values[i->uid].sources; used; used = used->rest) {
                MirRegion *site = &sites[used->id];
                site->useScope = mirCommonScope(fn, site->useScope, b->scope);
            }
        }
    }
    for (size_t j = 0; j < f->exitCount; j++)
        inferExit(mem, f, &f->exits[j], sites, &exits[j]);
    return r;
}
