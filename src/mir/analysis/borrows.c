/* Lifetime checks use caller-local site ids. A borrowed address is fixed
 * to its binding, while a fresh allocation can satisfy a longer deadline. */
#include "analysis_internal.h"

/** @brief Find a reachable publication of the offending borrow for diagnostics.
 *
 * Recover the instruction which published this edge. Only walk the body
 * on failure. Match both endpoints, including substituted field paths. */
static void witness(MirAnalyses *a, MirBody *fn, const MirFacts *f, MirBorrow *issue) {
    size_t src = issue->source, dst = issue->holder;
    issue->uid = f->sites[src].uid;
    issue->line = mirLine(a->origins, issue->uid);
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (!a->values[i->uid].reached) continue;
            if (i->opcode == MIR_STORE && mirHas(a->values[i->value->uid].sources, src) &&
                ((i->place.base && mirHas(a->values[i->place.base->uid].sources, dst)) ||
                 (i->place.kind == MP_GLOBAL && f->sites[dst].uid == i->uid))) {
                issue->line = mirLine(a->origins, i->uid);
                issue->uid = i->uid;
                return;
            }
            if (i->opcode != MIR_CALL) continue;
            const MirCallRegions *map = mirFlowCall(a, i->callId);
            if (!map) continue;
            const MirFacts *target = &a->facts[map->targetBody];
            for (MirSet h = target->historyOwners; h; h = h->rest) {
                if (h->id >= map->sourceCount || !mirHas(map->arguments[h->id], dst)) continue;
                for (MirSet v = target->history[h->id]; v; v = v->rest) {
                    if (v->id >= map->sourceCount || !mirHas(map->arguments[v->id], src)) continue;
                    issue->line = mirLine(a->origins, i->uid);
                    issue->uid = i->uid;
                    issue->callee = i->name;
                    issue->argument = 1 + (mirHas(target->projectionSites, v->id)
                                           ? target->projections[v->id].parameter : v->id);
                    if (issue->argument <= i->inputs.len)
                        issue->uid = (*(MirInst **)vecAt(&i->inputs, issue->argument-1))->uid;
                    return;
                }
            }
        }
    }
}

/** @brief Record a violated lifetime edge and locate its source for diagnostic output. */
static MirBorrow *failure(MirAnalyses *a, MirBody *fn, MirBorrow *issue, size_t src,
                          size_t dst, const char *reason) {
    issue->source = src;
    issue->holder = dst;
    issue->kind = mirHas(a->facts[fn->id].program, dst) ? BORROW_STATIC : BORROW_RETAIN;
    issue->reason = reason;
    witness(a, fn, &a->facts[fn->id], issue);
    return issue;
}

/** @brief Select the borrowed sources stored in a reference, view or aggregate.
 *
 * Borrow checking and allocation validation must inspect the same
 * snapshot. Nested records and variants store their borrowed leaves. */
MirSet mirBindingSources(MirAnalyses *a, const MirFacts *f, MirInst *store) {
    if (store->opcode != MIR_STORE) return NULL;
    MirSet sources = a->values[store->value->uid].sources;
    if (mirBorrowedAggregate(a->moduleIR, store->typeId)) {
        MirSet leaves = NULL;
        for (MirSet s = sources; s; s = s->rest) mirInclude(&leaves, f->writes[s->id]);
        return leaves;
    }
    return store->isRef || mirIsView(mirType(a->moduleIR, store->typeId)) ? sources : NULL;
}

/** @brief Find the first lifetime violation in results, bindings or retained references. */
MirBorrow *mirCheckBorrow(MirAnalyses *a, MirBody *fn, const MirConstraints *solution) {
    MirModule *m = a->moduleIR;
    const MirRegions *r = solution->regions;
    const MirFacts *f = r->facts;
    MirBorrow *issue = arenaAllocZero(m->arena, sizeof *issue);
    issue->holder = issue->source = SIZE_MAX;
    const MirType *ret = mirType(m, fn->decl->returnType);
    bool ref = ret && ret->kind == MT_REF;
    /* Keep the exit that actually exposes the address, even when the
     * same local was harmlessly used at another return. */
    if (ref || mirIsView(ret) || mirBorrowedAggregate(m, fn->decl->returnType)) {
        for (size_t k = 0; k < f->exitCount; k++) {
            for (MirSet s = r->exits[k].viaResult; s; s = s->rest) {
                MirOp op = f->sites[s->id].producer;
                if (mirHas(f->program, s->id) || mirHas(f->params, s->id) ||
                    mirHas(f->projectionSites, s->id) || op == MIR_ALLOC || op == MIR_CALL ||
                    (!ref && op != MIR_ADDR)) continue;
                MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, f->exits[k].blockId);
                issue->uid = b->value ? b->value->uid : SIZE_MAX;
                issue->line = b->line;
                issue->source = s->id;
                issue->reason = ref ? "local storage escapes through reference"
                                    : "local storage escapes through aggregate";
                return issue;
            }
        }
    }

    /* Check borrowed leaves of each by-value snapshot at the binding,
     * before a subsequent overwrite can erase the exit evidence. */
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode != MIR_STORE) continue;
            const MirProvenance *v = mirProvenance(a, i->uid);
            if (!v || v->bindingScope == SIZE_MAX) continue;
            MirSet sources = mirBindingSources(a, f, i);
            for (; sources; sources = sources->rest) {
                const MirSite *site = &f->sites[sources->id];
                if (site->producer != MIR_ADDR || mirOutlives(fn, site->originScope, v->bindingScope)) continue;
                issue->line = mirLine(a->origins, i->uid);
                issue->uid = i->uid;
                issue->source = sources->id;
                issue->kind = BORROW_BINDING;
                issue->reason = mirEnumRefs(m, i->typeId) ? "enum stored outside backing scope" :
                    mirBorrowedAggregate(m, i->typeId) ? "record stored outside backing scope" :
                    mirIsView(mirType(m, i->typeId)) ? "view stored outside backing scope" : "reference stored outside backing scope";
                return issue;
            }
        }
    }

    /* Static storage can outlive even the caller's S0. */
    MirSet pending = f->program, seen = NULL;
    while (pending) {
        size_t id = pending->id;
        pending = pending->rest;
        if (mirHas(seen, id)) continue;
        mirInclude(&seen, mirOne(f->pool, id));
        for (MirSet s = f->writes[id]; s; s = s->rest) {
            const MirSite *v = &f->sites[s->id];
            if (mirHas(f->params, s->id) || mirHas(f->projectionSites, s->id) ||
                solution->sites[s->id].fresh || (v->producer == MIR_ADDR && !mirHas(f->program, s->id)))
                return failure(a, fn, issue, s->id, id, arenaPrintf(m->arena,
                    "static holder %s cannot retain shorter storage %s", f->sites[id].name, v->name));
        }
        mirInclude(&pending, mirWithout(f->writes[id], seen));
    }
    /* History already includes transitive calls, loop iterations and
     * aliases. Formal sources stay symbolic until a caller supplies them. */
    for (size_t j = 0; j < f->siteCount; j++) {
        const MirSite *site = &f->sites[j];
        if (site->producer != MIR_ADDR || mirHas(f->program, j)) continue;
        for (MirSet h = solution->sites[j].holders; h; h = h->rest) {
            const MirRequirement *owner = &solution->sites[h->id];
            if (owner->roots || owner->result || !mirOutlives(fn, site->originScope, owner->lexical))
                return failure(a, fn, issue, j, h->id, arenaPrintf(m->arena,
                    "backing storage does not outlive holder %s (%s in S%zu)",
                    f->sites[h->id].name, site->name, site->originScope));
        }
    }
    return issue;
}

/** @brief A concrete lifetime violation precludes both planning and emission. */
const char *mirBorrowError(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    MirOrigins *o = a->origins;
    for (size_t j = 0; j < m->bodies.len; j++) {
        const MirBorrow *issue = mirBorrow(a, j);
        if (!issue || !issue->reason) continue;
        const char *file = *(const char **)vecAt(&o->files, j);
        MirBody *fn = vecAt(&m->bodies, j);
        if (issue->argument)
            return arenaPrintf(m->arena, "%s:%d:1: error: argument %zu of %s: %s",
                               file, issue->line, issue->argument,
                               issue->callee ? issue->callee : "call", issue->reason);
        return arenaPrintf(m->arena, "%s:%d:1: error: %s: %s",
                           file, issue->line, fn->decl->name, issue->reason);
    }
    return NULL;
}
