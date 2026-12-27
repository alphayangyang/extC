#include "analysis_internal.h"
#include <string.h>

enum { MAY_TRAP = 1, MAY_REPEAT = 2, QUEUE_ALLOC = 4 };

/** @brief Conservatively include checks emitted by the native backend. */
static unsigned localRisks(MirModule *m, MirBody *fn) {
    unsigned risks = 0;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
        if ((bb->yes && bb->yes->id <= j) || (bb->no && bb->no->id <= j)) risks |= MAY_REPEAT;
        for (size_t k = 0; k < bb->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            const MirCallSite *call = mirCallSite(m, i);
            if (call && call->deferScope) risks |= QUEUE_ALLOC;
        }
    }
    return risks;
}

/** @brief Reject a path that can return without touching a required position.
 * A set of possible sources cannot prove a write to any one of them. */
static bool writesOnReturn(MirAnalyses *a, MirBody *fn, unsigned required) {
    size_t count = fn->blocks.len;
    unsigned *missing = arenaAllocZero(a->moduleIR->arena, count * sizeof *missing);
    missing[0] = required;
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < count; j++) {
            unsigned mask = missing[j];
            if (!mask) continue;
            MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
            for (size_t k = 0; mask && k < bb->code.len; k++) {
                MirInst *i = *(MirInst **)vecAt(&bb->code, k);
                if (i->opcode != MIR_STORE || !i->place.base) continue;
                const MirProvenance *p = mirProvenance(a, i->place.base->uid);
                if (p && !p->opaque && mirSingle(p->sources) && p->sources->id < sizeof(mask) * 8)
                    mask &= ~(1u << p->sources->id);
            }
            if (mask && bb->term == MIR_RETURN) return false;
            MirBlock *next[] = {bb->yes, bb->no};
            for (size_t k = 0; k < 2; k++) {
                if (!next[k] || !(mask & ~missing[next[k]->id])) continue;
                missing[next[k]->id] |= mask;
                changed = true;
            }
        }
    } while (changed);
    return true;
}

/** @brief Propagate target checks and deferred snapshot costs alongside flow facts. */
const char *mirCheckProtocols(MirAnalyses *a, Vec *warnings, const char **incomplete, MirBodyId *failedBody) {
    MirModule *m = a->moduleIR;
    bool any = false;
    for (size_t j = 0; j < m->bodies.len; j++)
        if (((MirBody *)vecAt(&m->bodies, j))->decl->resourceHook) any = true;
    if (!any) return NULL;

    unsigned *risk = arenaAllocZero(m->arena, m->bodies.len * sizeof *risk);
    size_t count = m->bodies.len;
    size_t *remaining = arenaAllocZero(m->arena, count * sizeof *remaining);
    size_t *queue = arenaAlloc(m->arena, count * sizeof *queue);
    Vec *callers = arenaAlloc(m->arena, count * sizeof *callers);
    for (size_t j = 0; j < count; j++) {
        MirBody *body = vecAt(&m->bodies, j);
        risk[j] = localRisks(m, body);
        const MirControl *control = mirControl(a, j);
        if (control->mayTrap || control->neverReturns) risk[j] |= MAY_TRAP;
        vecInit(&callers[j], m->arena, sizeof(size_t));
    }
    for (size_t j = 0; j < m->calls.len; j++) {
        MirCallSite *site = vecAt(&m->calls, j);
        const MirDecl *d = mirDecl(m, site->declId);
        if (site->kind != MIR_CALL_DIRECT || !d || d->bodyId >= count) continue;
        remaining[site->caller]++;
        *(size_t *)vecPush(&callers[d->bodyId]) = site->caller;
    }
    /* A protocol reaching a cycle has no finite expansion proof. */
    size_t tail = 0;
    for (size_t j = 0; j < count; j++)
        if (!remaining[j]) queue[tail++] = j;
    for (size_t head = 0; head < tail; head++) {
        size_t id = queue[head];
        for (size_t k = 0; k < callers[id].len; k++) {
            size_t caller = *(size_t *)vecAt(&callers[id], k);
            risk[caller] |= risk[id];
            if (!--remaining[caller]) queue[tail++] = caller;
        }
    }
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirDecl *d = fn->decl;
        if (!d->resourceHook) continue;
        const MirFacts *f = mirFacts(a, j);
        const MirEffects *e = &f->effects;
        const char *why = NULL;
        if (remaining[j]) why = "recursive resource protocol dependency";
        else if (f->limit || e->unknown || (d->releaseHook && (mirControl(a, j)->mayTrap & MIR_TRAP_UNKNOWN))) {
            /* An unresolved import must still be visible in a diagnostic dump.
             * Never authorize emission with a missing proof. */
            if (!*incomplete) {
                if (failedBody) *failedBody = j;
                *incomplete = arenaPrintf(m->arena, "%s: incomplete effect proof", d->name);
            }
            continue;
        }
        else if (d->noalloc && (e->allocates || (risk[j] & QUEUE_ALLOC))) why = "@noalloc may allocate";
        else if (d->pure && (mirGlobalEffects(a, j)->mutableAccess || e->external || e->writes ||
                             e->retained || e->allocates || (risk[j] & QUEUE_ALLOC)))
            why = "@pure has observable effects";
        else if (d->readHook && (e->writes || e->retained || mirHas(e->result, 0)))
            why = "copy or clone may mutate or retain its source";
        else if (d->releaseHook && (e->retained || (risk[j] & MAY_TRAP)))
            why = "@release may retain or fail";
        else if (d->requiredWrites && (risk[j] & MAY_TRAP)) why = "transfer may fail";
        else if (d->requiredWrites && (e->retained || !writesOnReturn(a, fn, d->requiredWrites)))
            why = "transfer requires writes to all source positions on every return without retention";
        if (why) {
            if (failedBody) *failedBody = j;
            return arenaPrintf(m->arena, "%s: %s", d->name, why);
        }
    }
    for (size_t j = 0; warnings && j < m->calls.len; j++) {
        MirCallSite *site = vecAt(&m->calls, j);
        const MirDecl *d = mirDecl(m, site->declId);
        if (!site->implicitCopy || !d || d->bodyId >= m->bodies.len) continue;
        const MirEffects *e = &mirFacts(a, d->bodyId)->effects;
        bool observable = e->external || mirGlobalEffects(a, d->bodyId)->mutableAccess;
        if (e->allocates || observable || risk[d->bodyId]) {
            const char *cost = observable ? "external effects" :
                e->allocates || (risk[d->bodyId] & QUEUE_ALLOC) ? "allocation" : "control flow or checked operation";
            *(MirDiagnostic *)vecPush(warnings) = (MirDiagnostic){site->caller, site->uid,
                .diag={.line=mirLine(a->origins, site->uid), .code="W0401", .category="protocol", .warning=true,
                 .msg=arenaPrintf(m->arena, "implicit copy via %s may be expensive (%s)", d->name, cost)}};
        }
    }
    return NULL;
}
