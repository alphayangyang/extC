/* A small private graph can keep its original lexical Arena even in a
 * sweeping unit. Prove both an issue bound per physical activation and
 * disjointness from every collector-visible edge and root. Neither
 * placement alone nor the number of syntactic sites proves both. */
#include "analysis_internal.h"
#include <string.h>

/* Charge one double-word cell for each pair of scalar fields, rounding
 * up for Arena alignment. A single-site unit keeps its existing budget.
 * Multiple pools share one budget across all admitted sites, including
 * nested homes and nonrecursive callees. Bound issue count separately. */
enum { LOCAL_ISSUES = 64, LOCAL_FIELDS = 8, EXCLUSIVE_ISSUES = 1024,
       PRIVATE_CELLS = 1024, MIXED_CELLS = 2048 };

typedef struct {
    MirAnalyses *a;
    MirBody *fn;
    const MirStorage *storage;
    const MirReclamation *gc;
    const MirSet *local;
    MirSet aliases;
    MirBlock *body, *pre;
    const MirInst *site, *counter;
    MirRegionId home;
    bool exclusive; /* the only allocation site of this reference type */
} LocalLoop;

/** @brief Access a verified block. */
static MirBlock *block(MirBody *fn, size_t j) { return *(MirBlock **)vecAt(&fn->blocks, j); }
/** @brief Access a verified instruction. */
static MirInst *at(MirBlock *b, size_t k) { return *(MirInst **)vecAt(&b->code, k); }
/** @brief Access an operand of a verified instruction. */
static MirInst *arg(const MirInst *i, size_t k) { return ((MirInst *const *)i->inputs.data)[k]; }

/** @brief Bound an invariant initialized in the preheader. A negative
 * value only skips the loop because the signed counter starts at zero or above. */
static int64_t invariantEnd(const LocalLoop *l, const MirInst *end) {
    if (!l->exclusive || end->opcode != MIR_LOAD || end->place.kind != MP_LOCAL ||
        end->typeId != l->counter->typeId) return 0;
    const MirInst *init = NULL;
    for (size_t j = 0; j < l->fn->blocks.len; ++j) {
        MirBlock *b = block(l->fn, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            if (i->place.kind != MP_LOCAL || strcmp(i->place.key, end->place.key) || i->opcode == MIR_LOAD)
                continue;
            /* The destination is i64. mirIntegerUpper accepts only
             * signed integer expressions, so a narrower source widens exactly. */
            if (init || b != l->pre || i->opcode != MIR_STORE || !i->declaration || i->data.join ||
                i->typeId != end->typeId) return 0;
            init = i->value;
        }
    }
    int64_t high;
    return init && mirIntegerUpper(l->a->moduleIR, l->pre, init, &high) ? high : 0;
}

/** @brief Prove a single-entry loop, reset only on re-entry to its physical home. */
static int64_t loopEnd(LocalLoop *l, const MirIncoming *in) {
    MirBlock *b = l->body;
    MirInst *exit = at(b, b->code.len - 1);
    if (b->term != MIR_JUMP || exit->opcode != MIR_ARENA_EXIT || exit->data.arenaId != b->scope ||
        b->yes->scope != l->home || b->yes->code.len || b->yes->term != MIR_JUMP ||
        in[b->id].count != 1 || in[b->yes->id].count != 1) return 0;
    MirBlock *test = b->yes->yes;
    if (test->term != MIR_BRANCH || test->scope != l->home || test->code.len != 3 ||
        test->value != at(test, 2) || in[test->id].count != 2) return 0;
    MirBlock *enter = test->yes;
    if (enter->term != MIR_JUMP || enter->yes != b || enter->code.len != 1 ||
        at(enter, 0)->opcode != MIR_ARENA_ENTER || at(enter, 0)->data.arenaId != b->scope ||
        in[enter->id].count != 1) return 0;
    MirIncoming p = in[test->id];
    l->pre = p.first == b->yes ? p.second : p.first;
    if (l->pre->term != MIR_JUMP || l->pre->scope != l->home || in[l->pre->id].count != 1) return 0;
    MirBlock *outer = in[l->pre->id].first;
    if (!outer->code.len || outer->term != MIR_JUMP) return 0;
    MirInst *start = at(outer, outer->code.len - 1);
    if (start->opcode != MIR_ARENA_ENTER || start->data.arenaId != l->home) return 0;
    l->counter = at(test, 0);
    if (l->counter->opcode != MIR_LOAD || l->counter->place.kind != MP_LOCAL ||
        test->value->opcode != MIR_BINARY || strcmp(test->value->name, "<") ||
        arg(test->value, 0) != l->counter || arg(test->value, 1) != at(test, 1)) return 0;
    MirModule *m = l->a->moduleIR;
    const MirType *t = mirType(m, l->counter->typeId);
    int64_t end;
    if (t->kind != MT_BUILTIN || t->nominal || strcmp(t->name, "i64")) return 0;
    return mirFixedInteger(m, at(test, 1), &end) ? end : invariantEnd(l, at(test, 1));
}

/** @brief The only counter writes are a fixed start and a unit increment.
 * With 0 <= start < end <= INT64_MAX, the increment cannot overflow. */
static uint16_t issueBound(LocalLoop *l, const MirIncoming *in, size_t limit) {
    int64_t end = loopEnd(l, in), start = -1;
    if (end <= 0) return 0;
    const MirInst *counter = l->counter;
    bool step = false;
    for (size_t j = 0; j < l->fn->blocks.len; ++j) {
        MirBlock *b = block(l->fn, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            if (i->place.kind != MP_LOCAL || strcmp(i->place.key, counter->place.key)) continue;
            if (i->opcode == MIR_LOAD) continue;
            if (i->opcode != MIR_STORE || i->data.join || i->typeId != counter->typeId) return 0;
            MirInst *v = i->value;
            if (b == l->pre && i->declaration && start < 0) {
                if (!mirFixedInteger(l->a->moduleIR, v, &start) || start < 0) return 0;
            } else if (b == l->body && !i->declaration && !step) {
                int64_t n;
                if (v->opcode != MIR_BINARY || v->typeId != counter->typeId || strcmp(v->name, "+") ||
                    arg(v, 0)->opcode != MIR_LOAD || arg(v, 0)->place.kind != MP_LOCAL ||
                    strcmp(arg(v, 0)->place.key, counter->place.key) ||
                    !mirFixedInteger(l->a->moduleIR, arg(v, 1), &n) || n != 1) return 0;
                step = true;
            } else return 0; /* Includes address-taking and indirect mutation. */
        }
    }
    if (!step || start < 0 || start >= end) return 0;
    return (uint64_t)(end - start) <= limit ? (uint16_t)(end - start) : 0;
}

/** @brief Restrict local issues to small records without ownership or activation protocols. */
static bool simpleRecord(MirModule *m, MirTypeId id) {
    const MirRecord *r = mirRecord(m, id);
    if (!r || !r->count || r->count > LOCAL_FIELDS || r->role != MIR_ROLE_DATA || r->ownsStorage ||
        r->activation || r->closureEnv || r->nominalWrapper || mirValueObligations(m, id).effective) return false;
    for (size_t j = 0; j < r->count; ++j) {
        const MirType *t = mirType(m, r->fields[j].type);
        if (t->kind != MT_BUILTIN && !(t->kind == MT_REF && t->nullable && t->element == id)) return false;
    }
    return true;
}

/** @brief Check the whole-body retention relation, including overwritten edges. */
static bool privateSite(const LocalLoop *l) {
    const MirProvenance *p = mirProvenance(l->a, l->site->uid);
    const MirFacts *f = mirFacts(l->a, l->fn->id);
    if (!p || !p->exact || p->gaps || p->opaque || !mirSingle(p->sources) ||
        !f || f->limit || f->effects.unknown || !f->writes) return false;
    size_t id = p->sources->id;
    if (id >= f->siteCount || f->sites[id].uid != l->site->uid ||
        (f->writes[id] && !mirOnly(f->writes[id], id))) return false;
    const MirRegion *r = &mirRegions(l->a, l->fn->id)->sites[id];
    if (r->viaResult || r->viaParams) return false;
    for (size_t j = 0; j < f->siteCount; ++j)
        if (j != id && mirHas(f->writes[j], id)) return false;
    return true;
}

/** @brief Recognize direct copies only. All unclassified reference flows are rejected below. */
static bool direct(const LocalLoop *l, const MirInst *v) {
    return v && (v == l->site || (v->opcode == MIR_LOAD && mirOverlaps(l->local[v->uid], l->aliases)));
}

/** @brief An exclusive site may also traverse its own links. All its
 * reference fields are nullable self-references, initially null. */
static bool alias(const LocalLoop *l, const MirInst *v) {
    return direct(l, v) || (l->exclusive && v && v->opcode == MIR_LOAD && v->place.kind == MP_FIELD &&
                            direct(l, v->place.base) && mirType(l->a->moduleIR, v->typeId)->kind == MT_REF);
}

/** @brief No managed pointer can enter the subgraph and no private pointer can be published. */
static bool privateUse(const LocalLoop *l, MirBlock *b, const MirInst *i) {
    bool slot = mirOverlaps(l->local[i->uid], l->aliases);
    bool field = alias(l, i->place.base);
    if (slot) {
        if (!mirOutlives(l->fn, l->home, b->scope) || i->place.kind != MP_LOCAL) return false;
        if (i->opcode == MIR_STORE) {
            const MirProvenance *p = mirProvenance(l->a, i->uid);
            if (i->data.join || l->gc->lastUse[i->uid] || !p ||
                !mirOutlives(l->fn, l->home, p->bindingScope) ||
                (!alias(l, i->value) && !(i->declaration && i->value->opcode == MIR_NULL))) return false;
        } else if (i->opcode != MIR_LOAD) return false;
    }
    if (field) {
        if (i->place.kind != MP_FIELD || (i->opcode != MIR_LOAD && i->opcode != MIR_STORE)) return false;
        if (mirType(l->a->moduleIR, i->typeId)->kind != MT_BUILTIN && !alias(l, i) &&
            (b != l->body || i->opcode != MIR_STORE || l->gc->ops[i->uid] != MIR_GC_BARRIER ||
             l->gc->lastUse[i->uid] || (!alias(l, i->value) && i->value->opcode != MIR_NULL))) return false;
    }
    if ((!slot && !field && alias(l, i->value)) || alias(l, i->calleeValue) || alias(l, i->place.subscript))
        return false;
    for (size_t x = 0; x < i->inputs.len; ++x) {
        if (!alias(l, arg(i, x))) continue;
        if (i->opcode != MIR_BINARY || (strcmp(i->name, "==") && strcmp(i->name, "!=")) ||
            arg(i, 1 - x)->opcode != MIR_NULL) return false;
    }
    if (b == l->body) {
        if (!field && l->gc->ops[i->uid] == MIR_GC_BARRIER) return false;
        if (i->opcode == MIR_CALL && (!l->gc->points[i->uid].preservesFields ||
                                      !l->gc->points[i->uid].preservesRound)) return false;
    }
    return true;
}

/** @brief Propose direct copies. Missing an alias rejects its store in privateUse. */
static void copies(LocalLoop *l, MirBlock *b) {
    for (size_t k = 0; k < b->code.len; ++k) {
        const MirInst *i = at(b, k);
        if (i->opcode == MIR_STORE && i->place.kind == MP_LOCAL && alias(l, i->value))
            mirInclude(&l->aliases, l->local[i->uid]);
    }
}

/** @brief Disallow both live aliases and block-local temporary roots at every other poll. */
static bool isolated(LocalLoop *l, MirSet pinned) {
    copies(l, l->body);
    if (l->exclusive)
        for (size_t j = 0; j < l->fn->blocks.len; ++j) copies(l, block(l->fn, j));
    if (!l->aliases || mirOverlaps(l->aliases, pinned)) return false;
    bool managed = l->gc->sites == 1;
    for (size_t j = 0; j < l->fn->blocks.len; ++j) {
        MirBlock *b = block(l->fn, j);
        if (alias(l, b->value)) return false;
        bool temporary = false;
        for (size_t k = 0; k < b->code.len; ++k) {
            const MirInst *i = at(b, k);
            if (!privateUse(l, b, i)) return false;
            temporary |= alias(l, i);
            /* A saved caller frame is itself a snapshot. Even a private
             * pointer live only in a temporary must never be published. */
            bool save = l->gc->ops[i->uid] == MIR_GC_SAVE;
            if (i == l->site || (i->opcode != MIR_ALLOC && !save)) continue;
            MirArenaOperands row = l->storage->operands[i->uid];
            const MirGcPoint *p = &l->gc->points[i->uid];
            if (temporary || b == l->body || row.count != 1 || row.args[0].ownerSlot ||
                row.args[0].scope == l->home || !p->roots) return false;
            for (MirSet x = l->aliases; x; x = x->rest)
                if (!mirHas(p->dead, x->id) && !mirHas(p->empty, x->id)) return false;
            managed |= !save && row.args[0].scope == MIR_ROOT_REGION;
        }
    }
    return managed;
}

/** @brief Mark isolated loops whose total allocation fits one lexical Arena activation. */
void mirInferLocalBounds(MirAnalyses *a, MirBody *fn, MirReclamation *gc, const MirSet *local, MirSet pinned) {
    if (!gc->multi || gc->views || gc->repeats || gc->copies ||
        gc->lazyRoots || gc->externalOption || mirInlineAdvice(a, fn->id)->recursive) return;
    MirModule *m = a->moduleIR;
    bool entry = !fn->dependency && !m->runnerSlots && !strcmp(fn->decl->name, "main") &&
                 !mirInlineAdvice(a, fn->id)->sites;
    if (gc->calls && (!entry || gc->sites == 1)) return;
    size_t budget = gc->sites == 1 ? PRIVATE_CELLS : MIXED_CELLS;
    const MirStorage *s = mirStorage(a, fn->id);
    MirIncoming *in = NULL;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        if (gc->localCells >= budget) break;
        MirBlock *b = block(fn, j);
        if (b->scope <= MIR_ROOT_REGION || b->code.len < 3) continue;
        MirInst *site = at(b, 0), *bind = at(b, 1);
        if (gc->ops[site->uid] != MIR_GC_NEW || site->data.reuse || site->data.upgrade ||
            bind->opcode != MIR_STORE || !bind->declaration || bind->value != site || bind->data.join) continue;
        MirArenaOperands row = s->operands[site->uid];
        if (row.count != 1 || row.args[0].ownerSlot) continue;
        MirRegionId home = row.args[0].scope;
        MirTypeId id = mirType(m, site->typeId)->element;
        if (home <= MIR_ROOT_REGION || home != *(MirRegionId *)vecAt(&fn->parents, b->scope) ||
            s->scopes[home] != MIR_STORAGE_LOCAL || !simpleRecord(m, id)) continue;
        /* A private entry pool can coexist with saved T2 calls on other
         * types. A second constructor for the same type keeps the old,
         * smaller direct-copy proof, which excludes saved calls. */
        const MirHeapMap *map = &gc->heapMaps[id];
        bool exclusive = gc->sites == 1 || (entry && map->single && !map->multiple);
        if (gc->calls && !exclusive) continue;
        size_t cells = (mirRecord(m, id)->count + 1) / 2;
        size_t limit = (budget - gc->localCells) / cells;
        size_t ceiling = exclusive ? EXCLUSIVE_ISSUES : LOCAL_ISSUES;
        if (limit > ceiling) limit = ceiling;
        if (!limit) continue;
        if (!in) in = mirPredecessors(m->arena, fn);
        LocalLoop l = {.a = a, .fn = fn, .storage = s, .gc = gc, .local = local,
                       .body = b, .site = site, .home = home, .exclusive = exclusive};
        uint16_t bound = issueBound(&l, in, limit);
        if (!bound || !privateSite(&l) || !isolated(&l, pinned)) continue;
        gc->localCells += bound * cells;
        gc->points[site->uid].localBound = bound;
        for (size_t k = 0; k < b->code.len; ++k) {
            size_t uid = at(b, k)->uid;
            if (gc->ops[uid] == MIR_GC_BARRIER) gc->points[uid].localBound = bound;
        }
    }
}
