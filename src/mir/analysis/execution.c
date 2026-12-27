/* Process permissions follow backing storage. Only the matching ticket
 * or its enclosing group can establish completion on an execution path. */
#include "analysis_internal.h"
#include <string.h>

typedef struct {
    MirAnalyses *a;
    MirModule *m;
    MirBody *fn;
    const MirFacts *facts;
    const MirControl *control;
    const MirValidity *validity;
    const MirExecution *execution;
    const char **addresses;
    bool *seen;
    MirBlock **queue;
} Execution;

/** @brief Find the declaration scope, independent of the block that last wrote the binding. */
static MirRegionId bindingScope(MirBody *fn, const char *name) {
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t n = 0; n < b->code.len; n++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, n);
            if (i->declaration && i->place.kind == MP_LOCAL && !strcmp(name, i->place.key)) return b->scope;
        }
    }
    return 0;
}

/** @brief Validate restricted use of a nursery-local array of task tickets.
 *
 * An indexed ticket may live in a nursery-local fixed array if the array
 * is never copied or lent. Only direct spawn stores and indexed reads are
 * allowed. An indexed await cannot discharge a particular worker's loan. */
static bool ticketArray(Execution *s, MirInst *use) {
    MirInst *base = use->place.base;
    if (!base || base->opcode != MIR_ADDR || base->place.kind != MP_LOCAL) return false;
    const MirType *ref = mirType(s->m,base->typeId);
    const MirType *array = ref && ref->kind == MT_REF ? mirType(s->m,ref->element) : NULL;
    if (!array || array->kind != MT_ARRAY || array->element != use->typeId) return false;
    const char *name = base->place.key;
    MirRegionId scope = bindingScope(s->fn,name);
    MirRegionId group = mirEnclosingGroup(s->fn,scope,MIR_GROUP_NURSERY);
    if (!scope || !group) return false;
    for (size_t j = 0; j < s->fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&s->fn->blocks,j);
        for (size_t n = 0; n < b->code.len; ++n) {
            MirInst *i = *(MirInst **)vecAt(&b->code,n);
            if (i->place.kind != MP_LOCAL || strcmp(name,i->place.key)) continue;
            if (i->declaration && i->opcode == MIR_STORE && i->value->opcode == MIR_AGGREGATE &&
                !i->value->inputs.len) continue;
            if (i->opcode != MIR_ADDR || b->value == i || !mirOutlives(s->fn,scope,b->scope)) return false;
            for (size_t k = n+1; k < b->code.len; ++k) {
                MirInst *v = *(MirInst **)vecAt(&b->code,k);
                if (v->value == i || v->calleeValue == i || v->place.subscript == i) return false;
                for (size_t x = 0; x < v->inputs.len; ++x)
                    if (*(MirInst **)vecAt(&v->inputs,x) == i) return false;
                if (v->place.base != i) continue;
                if (v->place.kind != MP_INDEX || v->typeId != use->typeId) return false;
                if (v->opcode == MIR_LOAD) continue;
                if (v->opcode != MIR_STORE || v->value->opcode != MIR_CALL ||
                    mirCallSite(s->m,v->value)->group != group) return false;
            }
        }
    }
    return true;
}

/** @brief A task is a nursery-local ticket. Only a join may extract a value
 * from it. Copies may shorten its lifetime and cannot move it into a parent. */
static bool ticket(Execution *s, MirBlock *b, MirInst *i) {
    MirModule *m = s->m;
    for (size_t n = 0; n < i->inputs.len; n++) {
        MirInst *v = *(MirInst **)vecAt(&i->inputs, n);
        if (i->opcode != MIR_AWAIT && mirHandleElement(m, v->typeId, MIR_ROLE_TASK)) return false;
    }
    const MirInst *base = i->place.base;
    if (base && mirHandleElement(m, base->typeId, MIR_ROLE_TASK)) return false;
    const MirType *type = mirType(m, i->typeId);
    if (type && type->kind == MT_REF && mirHandleElement(m, type->element, MIR_ROLE_TASK)) return false;
    if (!mirHandleElement(m, i->typeId, MIR_ROLE_TASK)) return true;
    if (b->value == i) return false;
    if (i->opcode == MIR_CALL) return mirGroup(s->fn, mirCallSite(m, i)->group) == MIR_GROUP_NURSERY;
    if (i->place.kind == MP_INDEX) return ticketArray(s,i);
    if (i->place.kind != MP_LOCAL) return false;
    MirRegionId dest = bindingScope(s->fn, i->place.key);
    if (!dest || !mirOutlives(s->fn, dest, b->scope)) return false;
    if (i->opcode == MIR_LOAD) return true;
    if (i->opcode != MIR_STORE || !i->value || i->value->typeId != i->typeId) return false;
    const MirInst *v = i->value;
    MirRegionId source = 0;
    if (v->opcode == MIR_CALL) source = mirCallSite(m, v)->group;
    if (v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL)
        source = mirEnclosingGroup(s->fn, bindingScope(s->fn, v->place.key), MIR_GROUP_NURSERY);
    return source && mirOutlives(s->fn, source, dest);
}

/** @brief Include indirect backing storage and compatible aliases witnessed
 * by actual callers. The formal alias relation is pairwise, not transitive. */
static MirSet backing(Execution *s, const MirInst *arg, bool aliases) {
    const MirProvenance *p = mirProvenance(s->a, arg->uid);
    MirSet roots = p ? p->sources : NULL;
    MirSet todo = roots;
    while (todo) {
        MirSet added = NULL;
        for (MirSet k = todo; k; k = k->rest) mirInclude(&added, s->facts->writes[k->id]);
        todo = mirWithout(added, roots);
        mirInclude(&roots, todo);
    }
    if (!aliases) return roots;
    MirSet result = roots;
    for (MirSet k = roots; k && k->id < s->validity->formalCount; k = k->rest)
        mirInclude(&result, s->validity->aliases[k->id]);
    return result;
}

/** @brief Find a unique local definition whose address cannot escape.
 *
 * Only a single definition with no address escape can carry an identity
 * across blocks without a phi. Rebinding loses this precision. */
static const MirInst *definition(Execution *s, const char *key) {
    const MirInst *value = NULL;
    for (size_t j = 0; j < s->fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&s->fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind != MP_LOCAL || strcmp(key, i->place.key)) continue;
            if (i->opcode == MIR_ADDR) return NULL;
            if (i->opcode != MIR_STORE) continue;
            if (value || !i->declaration) return NULL;
            value = i->value;
        }
    }
    return value;
}

/** @brief Follow a local load to its stable defining value, if known. */
static const MirInst *localSource(Execution *s, const MirInst *v) {
    return v && v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL ? definition(s, v->place.key) : NULL;
}

/** @brief Require a shared stable base before comparing projections for disjointness.
 *
 * Projection refinement is allowed only on the same direct record or the
 * same unmodified descriptor. Distinct view bindings may have shifted bases. */
static bool sameBase(Execution *s, const MirInst *a, const MirInst *b) {
    if (!a || !b || a->opcode != b->opcode || a->typeId != b->typeId ||
        a->place.kind != MP_LOCAL || b->place.kind != MP_LOCAL ||
        strcmp(a->place.key, b->place.key)) return false;
    if (a->opcode == MIR_ADDR) return true;
    const MirInst *init = localSource(s, a);
    return init && init->opcode == MIR_ALLOC && !init->data.reuse;
}

typedef struct {
    const MirInst *base;
    int64_t lo, hi;
} Range;

/** @brief Extract a fixed half-open range from literal slice endpoints or a constant index. */
static Range interval(const MirInst *i) {
    if (i->opcode == MIR_VIEW && i->inputs.len == 3) {
        MirInst **args = (MirInst **)i->inputs.data;
        if (args[1]->opcode == MIR_INT && args[2]->opcode == MIR_INT &&
            args[1]->data.integer >= 0 && args[2]->data.integer >= args[1]->data.integer)
            return (Range){args[0], args[1]->data.integer, args[2]->data.integer};
    }
    if (i->place.kind == MP_INDEX && i->place.subscript->opcode == MIR_INT) {
        int64_t k = i->place.subscript->data.integer;
        if (k >= 0 && k < INT64_MAX) return (Range){i->place.base, k, k+1};
    }
    return (Range){0};
}

/** @brief Prove two projections independent only for supported element and field layouts. */
static bool separate(Execution *s, const MirInst *a, const MirInst *b) {
    if (b->place.kind == MP_DEREF && b->place.base->opcode == MIR_ADDR) b = b->place.base;
    if (a->place.kind == MP_FIELD && b->place.kind == MP_FIELD &&
        sameBase(s, a->place.base, b->place.base)) {
        const MirType *t = mirType(s->m, a->place.base->typeId);
        if (t && t->kind == MT_REF && mirRecord(s->m, t->element) && mirPublishable(s->m, t->element))
            return strcmp(a->place.key, b->place.key) != 0;
    }
    Range x = interval(a), y = interval(b);
    if (!sameBase(s, x.base, y.base) || !(x.hi <= y.lo || y.hi <= x.lo)) return false;
    /* Disjoint descriptor slots can themselves contain overlapping views.
     * Refine the range only if all element storage is inline. */
    const MirType *t = mirType(s->m, x.base->typeId);
    if (t && t->kind == MT_REF) t = mirType(s->m, t->element);
    return t && (t->kind == MT_ARRAY || mirIsView(t)) && mirPublishable(s->m, t->element);
}

typedef struct {
    const MirInst *arg;
    MirSet held;
    bool exclusive;
    const MirInst *freshAt;
} Loan;

/** @brief Check whether this exact loan operand is freshly allocated before registration.
 *
 * A block-local allocation dominates each execution of the registration.
 * Only this exact operand is renewed. Other aliases of the site still
 * conflict, including aliases saved by a previous loop iteration. */
static bool renewed(Execution *s, MirBlock *begin, size_t start, const MirInst *arg) {
    const MirInst *v = arg;
    if (v->opcode == MIR_ADDR && v->place.kind == MP_DEREF) v = v->place.base;
    if (v->opcode == MIR_LOAD) v = localSource(s, v);
    if (!v || v->opcode != MIR_ALLOC || v->data.reuse) return false;
    for (size_t k = 0; k < start; k++)
        if (*(MirInst **)vecAt(&begin->code, k) == v) return true;
    return false;
}

/** @brief Check reads, writes and calls against a pending shared or exclusive loan. */
static bool conflicts(Execution *s, Loan loan, MirInst *i) {
    MirSet held = loan.held;
    if (i->opcode == MIR_STORE || (loan.exclusive && i->opcode == MIR_LOAD)) {
        /* Initializing a fresh allocation cannot affect loans registered by
         * prior iterations, even at the same static allocation site. */
        MirInst *base = i->place.base;
        if (base && !(base->opcode == MIR_ALLOC && !base->data.reuse) &&
            mirOverlaps(held, backing(s, base, false)) && !separate(s, loan.arg, i)) return true;
        if (i->place.kind == MP_LOCAL)
            for (MirSet k = held; k; k = k->rest)
                if (s->addresses[k->id] && !strcmp(s->addresses[k->id], i->place.key)) return true;
    }
    if (i->opcode == MIR_END)
        for (MirSet k = held; k; k = k->rest)
            if (s->addresses[k->id] && !strcmp(s->addresses[k->id], i->name)) return true;
    if (i->opcode == MIR_SYNC) {
        for (size_t k = 0; k < i->inputs.len; k++) {
            MirInst *v = *(MirInst **)vecAt(&i->inputs, k);
            if ((loan.exclusive || i->data.sync == MIR_SNAPSHOT_RELEASE ||
                ((i->data.sync == MIR_SEND || i->data.sync == MIR_ADOPT) && k &&
                 (mirValueObligations(s->m, v->typeId).effective & MIR_VALUE_RESOURCE))) &&
                mirOverlaps(held, backing(s, v, false))) return true;
        }
    }
    if (i->opcode != MIR_CALL) return false;
    const MirCallContract *c = mirCallContract(s->a, i);
    const MirCallSite *site = mirCallSite(s->m, i);
    for (size_t k = 0; k < i->inputs.len; k++) {
        const MirCallArgument *arg = c && k < c->count ? &c->args[k] : NULL;
        const MirType *t = arg ? mirType(s->m, arg->formal) : NULL;
        bool writer = site && site->group && t && t->writable;
        if (writer && t->kind == MT_REF) {
            const MirRecord *r = mirRecord(s->m, t->element);
            if (r && (r->role == MIR_ROLE_CHANNEL || r->role == MIR_ROLE_SHARED)) writer = false;
        }
        if (!loan.exclusive && !writer && arg && !arg->invalidated &&
            !(arg->passing.observed & (MIR_ACCESS_WRITE | MIR_ACCESS_CONSUME))) continue;
        MirInst *v = *(MirInst **)vecAt(&i->inputs, k);
        if (i == loan.freshAt && v == loan.arg) continue;
        if (mirOverlaps(held, backing(s, v, false)) && !separate(s, loan.arg, v)) return true;
    }
    return false;
}

/** @brief Follow a bounded chain of stable ticket copies to the originating call. */
static const MirInst *awaited(Execution *s, MirInst *i) {
    const MirInst *v = *(MirInst **)i->inputs.data;
    for (size_t k = 0; v && k <= s->m->instructionCount; k++) {
        if (v->opcode == MIR_CALL) return v;
        v = localSource(s, v);
    }
    return NULL;
}

/** @brief Check a task loan until a proven wait for that registration or its enclosing group join.
 *
 * Explore paths from each spawn until the exact ticket is joined or its
 * group closes. A backedge reaching the same launch with outstanding work
 * invalidates the singleton proof: keep those loans to the group boundary. */
static const char *checkLoan(Execution *s, MirBlock *begin, size_t start, MirLaunch *job,
                             Loan loan, bool individual) {
    int line = mirLine(s->a->origins, job->uid);
    if (mirOverlaps(loan.held, s->facts->program) && mirGlobalEffects(s->a, s->fn->id)->mutableAccess)
        return arenaPrintf(s->m->arena, "L%d: task loan may reach mutable program state", line);
    for (MirSet p = loan.held; p; p = p->rest) {
        const MirSite *site = &s->facts->sites[p->id];
        if (site->producer == MIR_ADDR && !mirOutlives(s->fn, site->originScope, job->group))
            return arenaPrintf(s->m->arena, "L%d: borrowed %s does not live until nursery S%zu joins",
                               line, site->name, job->group);
    }
    memset(s->seen, 0, s->fn->blocks.len * sizeof *s->seen);
    s->queue[0] = begin;
    size_t tail = 1;
    for (size_t head = 0; head < tail; head++) {
        MirBlock *b = s->queue[head];
        bool done = false;
        for (size_t k = head ? 0 : start; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode == MIR_QUIESCE && i->data.arenaId == job->group) { done = true; break; }
            if (individual && i->uid == job->uid)
                return checkLoan(s, begin, start, job, loan, false);
            if (individual && mirHas(job->joins, i->uid)) { done = true; break; }
            if (conflicts(s, loan, i))
                return arenaPrintf(s->m->arena, "L%d: %s from L%d until S%zu joins",
                                   mirLine(s->a->origins, i->uid), loan.exclusive ?
                                   "access may race an exclusive task loan" :
                                   "write may race a read-only task loan", line, job->group);
            if (i == s->control->blocks[b->id].stop) { done = true; break; }
        }
        if (done) continue;
        MirBlock *edges[] = {b->yes, b->no};
        for (size_t k = 0; k < 2; k++) {
            MirBlock *p = edges[k];
            if (!p || s->seen[p->id]) continue;
            s->seen[p->id] = true;
            s->queue[tail++] = p;
        }
    }
    return NULL;
}

/** @brief Test whether a resource wait is reachable without an earlier claim of this task.
 *
 * A claim is statically repeated only if every path from this registration
 * to the await crosses another claim. Ambiguous tickets keep the runtime guard. */
static bool firstClaimPossible(Execution *s, MirBlock *begin, size_t start,
                               const MirInst *spawn, const MirInst *wait) {
    memset(s->seen, 0, s->fn->blocks.len * sizeof *s->seen);
    s->queue[0] = begin;
    size_t tail = 1;
    for (size_t head = 0; head < tail; head++) {
        MirBlock *b = s->queue[head];
        bool stop = false;
        for (size_t k = head ? 0 : start; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i == wait) return true;
            if (i == spawn || (i->opcode == MIR_AWAIT && awaited(s, i) == spawn)) { stop = true; break; }
        }
        if (stop) continue;
        MirBlock *edges[] = {b->yes, b->no};
        for (size_t k = 0; k < 2; k++) {
            MirBlock *p = edges[k];
            if (!p || s->seen[p->id]) continue;
            s->seen[p->id] = true;
            s->queue[tail++] = p;
        }
    }
    return false;
}

/** @brief Record proven waits and reject repeated receipt of a resource result. */
static const char *joins(Execution *s, MirBlock *begin, size_t start, MirInst *spawn, MirLaunch *job) {
    for (size_t n = 0; n < s->execution->edgeCount; n++) {
        const MirProcessEdge *edge = &s->execution->edges[n];
        if (edge->origin != spawn) continue;
        const MirInst *i = edge->instruction;
        mirInclude(&job->joins, mirOne(s->facts->pool, i->uid));
        if ((mirValueObligations(s->m, i->typeId).effective & MIR_VALUE_RESOURCE) &&
            !firstClaimPossible(s, begin, start, spawn, i))
            return arenaPrintf(s->m->arena, "L%d: task result already received from L%d",
                               mirLine(s->a->origins, i->uid), mirLine(s->a->origins, spawn->uid));
    }
    return NULL;
}

/** @brief Classify arguments by their declared permissions and by what
 * the selected body actually does, including transitive global access. */
static const char *launch(Execution *s, MirBlock *begin, size_t start, MirInst *i, MirLaunch *job) {
    MirModule *m = s->m;
    const MirCallSite *site = mirCallSite(m, i);
    *job = (MirLaunch){.uid = i->uid, .group = site->group};
    int line = mirLine(s->a->origins, i->uid);
    const MirCallContract *c = mirCallContract(s->a, i);
    const MirGlobalEffects *effects = mirGlobalEffects(s->a, mirCallee(m, i));
    if (!c || c->count != i->inputs.len || !effects || effects->unknown ||
        effects->mutableAccess || effects->threadUnsafe)
        return arenaPrintf(m->arena, "L%d: worker may access mutable globals or unsigned thread effects", line);
    const char *error = joins(s, begin, start, i, job);
    if (error) return error;
    Loan *loans = arenaAllocZero(m->arena, c->count * sizeof *loans);
    for (size_t k = 0; k < c->count; k++) {
        const MirCallArgument *arg = &c->args[k];
        const MirType *t = mirType(m, arg->formal);
        if (!t) return "unresolved worker input";
        MirTypeId root = t->kind == MT_REF ? t->element : arg->formal;
        const MirRecord *r = mirRecord(m, root);
        if (r && (r->role == MIR_ROLE_CHANNEL || r->role == MIR_ROLE_SHARED)) {
            /* The provider serializes access to its state. A reference
             * still lends the handle slot itself to the worker. */
            if (t->kind == MT_REF) {
                if (arg->invalidated || arg->retainedBy ||
                    (arg->passing.observed & (MIR_ACCESS_WRITE | MIR_ACCESS_CONSUME)))
                    return arenaPrintf(m->arena, "L%d: worker may overwrite shared handle %zu", line, k+1);
                const MirInst *v = *(MirInst **)vecAt(&i->inputs, k);
                loans[k] = (Loan){v, backing(s, v, true), false, NULL};
                mirInclude(&job->borrowed, loans[k].held);
            }
            mirInclude(&job->shared, mirOne(s->facts->pool, k));
        } else if (t->kind == MT_REF || mirIsView(t)) {
            /* A view returned through join retains its original provenance.
             * Storage in another argument or via a foreign call has no such bound. */
            if (arg->invalidated || arg->retainedBy || !c->body ||
                c->body->limit || ((arg->passing.observed & MIR_ACCESS_RETAIN) && !arg->returned) ||
                (arg->passing.observed & MIR_ACCESS_CONSUME) ||
                (!t->writable && (arg->passing.observed & MIR_ACCESS_WRITE)) ||
                (t->writable && (!mirPublishable(m, t->element) || arg->returned)))
                return arenaPrintf(m->arena, "L%d: worker argument %zu requires a bounded loan", line, k+1);
            const MirInst *v = *(MirInst **)vecAt(&i->inputs, k);
            loans[k] = (Loan){v, backing(s, v, true), t->writable, NULL};
            if (t->writable && !loans[k].held)
                return arenaPrintf(m->arena, "L%d: missing exclusive storage origin", line);
            mirInclude(t->writable ? &job->exclusive : &job->borrowed, loans[k].held);
        } else if (mirHandleElement(m, arg->formal, MIR_ROLE_SNAPSHOT) &&
                   mirReceives(m, c->declaration, k)) {
            mirInclude(&job->transferred, mirOne(s->facts->pool, k));
        } else if (!mirSendable(m, arg->formal)) {
            return arenaPrintf(m->arena, "L%d: worker argument %zu has dependent storage", line, k+1);
        } else if (mirReceives(m, c->declaration, k)) {
            mirInclude(&job->transferred, mirOne(s->facts->pool, k));
        } else if (mirShape(m, arg->formal) != MIR_PLAIN || t->kind == MT_FUNCTION ||
                   (mirValueObligations(m, arg->formal).effective & MIR_VALUE_RESOURCE)) {
            return arenaPrintf(m->arena, "L%d: worker argument %zu needs explicit ownership transfer", line, k+1);
        }
    }
    for (size_t k = 0; k < c->count; k++) {
        if (!loans[k].held) continue;
        for (size_t n = 0; n < k; n++)
            if ((loans[k].exclusive || loans[n].exclusive) &&
                mirOverlaps(loans[k].held, loans[n].held) && !separate(s, loans[k].arg, loans[n].arg))
                return arenaPrintf(m->arena, "L%d: overlapping worker loans %zu and %zu", line, n+1, k+1);
        if (loans[k].exclusive && renewed(s, begin, start, loans[k].arg)) loans[k].freshAt = i;
        error = checkLoan(s, begin, start, job, loans[k], job->joins && !c->args[k].returned);
        if (error) return error;
    }
    return NULL;
}

/** @brief Associate the live control graph with activation boundaries.
 * Keep the call target, resume and close successors on their MIR nodes. */
static void processEdges(Execution *s, MirExecution *result) {
    Vec edges;
    vecInit(&edges, s->m->arena, sizeof(MirProcessEdge));
    for (size_t n = 0; n < s->fn->blocks.len; n++) {
        const MirBlockControl *path = &s->control->blocks[n];
        if (!path->reached) continue;
        MirBlock *b = *(MirBlock **)vecAt(&s->fn->blocks, n);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const MirCallSite *site = mirCallSite(s->m, i);
            MirProcessEdge edge = {.block=b, .instruction=i};
            if (site) {
                const MirDecl *d = mirDecl(s->m, site->declId);
                edge.group = site->group;
                if (site->group) edge.kind = mirGroup(s->fn, site->group) == MIR_GROUP_NURSERY ?
                                              MIR_PROCESS_SPAWN : MIR_PROCESS_REGISTER;
                else if (site->partition) edge.kind = MIR_PROCESS_PARTITION;
                else if (d && d->yieldType) edge.kind = MIR_PROCESS_CREATE;
                else if (d && d->resumes) edge.kind = MIR_PROCESS_RESUME;
                else goto next;
            } else if (i->opcode == MIR_AWAIT) {
                edge.kind = MIR_PROCESS_WAIT;
                edge.origin = awaited(s, i);
                if (edge.origin) edge.group = mirCallSite(s->m, edge.origin)->group;
            } else if (i->opcode == MIR_QUIESCE && mirGroup(s->fn, i->data.arenaId)) {
                edge.group = i->data.arenaId;
                edge.kind = i->data.cancel ? MIR_PROCESS_CANCEL : MIR_PROCESS_JOIN;
            } else if (i->opcode == MIR_SYNC) {
                if (i->data.sync == MIR_PUBLISH || i->data.sync == MIR_ADOPT) edge.kind = MIR_PROCESS_PUBLISH;
                else if (i->data.sync == MIR_SHARED_READ) edge.kind = MIR_PROCESS_READ;
                else if (i->data.sync == MIR_SNAPSHOT) edge.kind = MIR_PROCESS_HOLD;
                else goto next;
            } else goto next;
            *(MirProcessEdge *)vecPush(&edges) = edge;
next:
            if (i == path->stop) break;
        }
        if (!path->stop && b->term == MIR_SUSPEND)
            *(MirProcessEdge *)vecPush(&edges) = (MirProcessEdge){.block=b, .kind=MIR_PROCESS_SUSPEND};
    }
    result->edgeCount = edges.len;
    result->edges = (const MirProcessEdge *)edges.data;
}

/** @brief Discover each launch once. The resulting table is independent
 * of the native thread implementation and survives no change to the MIR. */
const MirExecution *mirExecution(MirAnalyses *a, MirBodyId id) {
    const MirControl *control = mirControl(a, id);
    if (!control) return NULL;
    MirModule *m = a->moduleIR;
    MirBody *fn = vecAt(&m->bodies, id);
    Arena *mem = m->arena;
    if (!a->execution) a->execution = arenaAllocZero(mem, m->bodies.len * sizeof *a->execution);
    if (a->execution[id]) return a->execution[id];
    MirExecution *result = a->execution[id] = arenaAllocZero(mem, sizeof *result);
    Execution s = {.a=a, .m=m, .fn=fn, .control=control, .execution=result};
    processEdges(&s, result);
    /* A partition call joins before returning. The provider guards physical
     * overlap, but cannot protect globals or references retained by helpers. */
    for (size_t k = 0; k < result->edgeCount; k++) {
        if (result->edges[k].kind != MIR_PROCESS_PARTITION) continue;
        const MirInst *i = result->edges[k].instruction;
        const MirCallContract *c = mirCallContract(a, i);
        const MirGlobalEffects *g = mirGlobalEffects(a, mirCallee(m, i));
        bool safe = c && c->body && !c->body->limit && c->count == i->inputs.len &&
                    g && !g->unknown && !g->mutableAccess && !g->threadUnsafe;
        for (size_t n = 3; safe && n < c->count; n++) {
            const MirCallArgument *arg = &c->args[n];
            const MirType *t = mirType(m, arg->formal);
            if (!mirIsView(t)) continue;
            if (!mirPublishable(m, t->element)) {
                result->blocked = arenaPrintf(mem, "L%d: parallel view %zu needs independent elements",
                                              mirLine(a->origins, i->uid), n-2);
                return result;
            }
            unsigned denied = MIR_ACCESS_RETAIN | MIR_ACCESS_CONSUME;
            if (!t->writable) denied |= MIR_ACCESS_WRITE;
            safe = !arg->invalidated && !arg->retainedBy && !(arg->passing.observed & denied);
        }
        if (!safe) {
            result->blocked = arenaPrintf(mem, "L%d: unsafe parallel worker effects or retained storage",
                                          mirLine(a->origins, i->uid));
            return result;
        }
    }
    bool nursery = false;
    for (size_t k = 0; k < fn->groups.len; k++)
        nursery |= ((MirGroup *)vecAt(&fn->groups, k))->kind == MIR_GROUP_NURSERY;
    if (!nursery) {
        for (size_t j = 0; j < fn->blocks.len; j++) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
            for (size_t k = 0; k < b->code.len; k++) {
                MirInst *i = *(MirInst **)vecAt(&b->code, k);
                if (!mirHandleElement(m, i->typeId, MIR_ROLE_TASK)) continue;
                result->blocked = arenaPrintf(mem, "L%d: task handle must stay in its nursery",
                                              mirLine(a->origins, i->uid));
                return result;
            }
        }
        return result;
    }
    const MirFacts *f = mirFacts(a, id);
    if (f->limit) { result->blocked = "missing task lifetime evidence"; return result; }
    s.facts = f;
    s.validity = mirValidity(a, id);
    s.addresses = arenaAllocZero(mem, (f->siteCount+1) * sizeof *s.addresses);
    s.seen = arenaAlloc(mem, fn->blocks.len * sizeof *s.seen);
    s.queue = arenaAlloc(mem, (fn->blocks.len+1) * sizeof *s.queue);
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode != MIR_ADDR || i->place.kind != MP_LOCAL) continue;
            const MirProvenance *p = mirProvenance(a, i->uid);
            if (p && mirSingle(p->sources)) s.addresses[p->sources->id] = i->place.key;
        }
    }
    Vec jobs;
    vecInit(&jobs, mem, sizeof(MirLaunch));
    for (size_t j = 0; j < fn->blocks.len && !result->blocked; j++) {
        if (!control->blocks[j].reached) continue;
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len && !result->blocked; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const MirCallSite *call = mirCallSite(m, i);
            if (!ticket(&s, b, i))
                result->blocked = arenaPrintf(mem, "L%d: task handle must stay in its nursery",
                                             mirLine(a->origins, i->uid));
            if (!result->blocked && call && call->group && mirGroup(fn, call->group) == MIR_GROUP_NURSERY) {
                MirLaunch *job = vecPush(&jobs);
                result->blocked = launch(&s, b, k+1, i, job);
            }
            if (i == control->blocks[j].stop) break;
        }
    }
    result->launches = (const MirLaunch *)jobs.data;
    result->count = jobs.len;
    return result;
}
