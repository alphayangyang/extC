/* Facts at snapshots and heap writes. Site sets used by placement describe
 * possible origins. A value token here denotes one execution of an allocation
 * within one block, including copies of that reference. Never carry that
 * identity around a back edge. */
#include "analysis_internal.h"
#include <string.h>

typedef struct {
    MirAnalyses *a;
    MirModule *m;
    MirReclamation *gc;
    MirSetPool *pool;
    MirSet *local; /* singleton binding for each use or definition */
    MirSet *pinned; /* by body */
    const MirInst **token;
} GcAnalysis;

static MirInst *at(MirBlock *b, size_t k) { return *(MirInst **)vecAt(&b->code, k); }
static MirBlock *block(MirBody *fn, size_t k) { return *(MirBlock **)vecAt(&fn->blocks, k); }

/** @brief Identify allocation and save operations that can require a root snapshot. */
static bool snapshot(MirGcOp op) {
    return op == MIR_GC_NEW || op == MIR_GC_ARRAY || op == MIR_GC_SAVE;
}

/* Only track traceable bindings, but count all declarations for the ABI.
 * Aggregates can be updated in place. Addresses can be retained by a view
 * or reloaded through a borrowed parameter during a forwarded call. */
typedef struct { const char *name; MirSet slot; } Binding;

/** @brief Find the root set associated with a resolved binding name, or the empty set. */
static MirSet lookup(Binding *names, size_t count, const char *name) {
    for (size_t k = 0; k < count; ++k)
        if (!strcmp(names[k].name, name)) return names[k].slot;
    return NULL;
}

static void bind(GcAnalysis *s, MirBody *fn, Binding *names, size_t *count, size_t index,
                 const char *name, MirTypeId id, MirSet *all) {
    const MirTraceLayout *layout = &s->gc->layouts[id];
    if (!layout->width) return;
    MirSet slot = mirOne(s->pool, index);
    names[(*count)++] = (Binding){name, slot};
    mirInclude(all, slot);
    if (layout->paths[0].length) mirInclude(&s->pinned[fn->id], slot);
}

/** @brief Decide if an operation depends on the value present before the write.
 *
 * A null assignment also reads the outgoing managed local for the adaptive
 * backoff notification. That hidden use must not observe a recycled slot.
 */
static bool usesOld(const MirInst *i) {
    return i->opcode != MIR_STORE ||
           (!i->declaration && i->value && i->value->opcode == MIR_NULL);
}

typedef struct {
    MirSet use, def, in, out;
    MirSet nonzero, gen;
    bool joined;
} Flow;

/** @brief Solve root liveness over the control flow graph, retaining pinned bindings at
 * snapshot points. */
static void roots(GcAnalysis *s, MirBody *fn) {
    Binding names[128];
    size_t count = 0, index = fn->params.len;
    MirSet all = NULL;
    for (size_t k = 0; k < index; ++k) {
        const MirParam *p = vecAt(&fn->params, k);
        bind(s, fn, names, &count, k, p->binding, p->typeId, &all);
    }
    size_t n = fn->blocks.len;
    Flow *flow = arenaAllocZero(s->m->arena, n * sizeof *flow);
    flow[0].nonzero = all; /* C initializes all other slots to zero. */
    for (size_t j = 0; j < n; ++j) {
        MirBlock *b = block(fn, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            if (!i->declaration) continue;
            if (i->opcode == MIR_STORE && i->data.join) {
                /* A continuation has a single result binding. */
                if (flow[i->data.join].joined) continue;
                flow[i->data.join].joined = true;
            }
            bind(s, fn, names, &count, index++, i->place.key, i->typeId, &all);
        }
    }
    for (size_t j = 0; j < n; ++j) {
        MirBlock *b = block(fn, j);
        Flow *f = flow + j;
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            const char *name = i->place.kind == MP_LOCAL ? i->place.key :
                               i->opcode == MIR_END || i->opcode == MIR_ACTIVE ? i->name : NULL;
            if (!name) continue;
            MirSet x = lookup(names, count, name);
            if (!x) continue;
            s->local[i->uid] = x;
            if (i->opcode != MIR_LOAD && i->opcode != MIR_STORE)
                mirInclude(&s->pinned[fn->id], x);
            if (usesOld(i) && !mirHas(f->def, x->id)) mirInclude(&f->use, x);
            if (i->opcode == MIR_STORE) {
                mirInclude(&f->def, x);
                if (i->value->opcode == MIR_NULL) f->gen = mirWithout(f->gen, x);
                else mirInclude(&f->gen, x);
            }
        }
        f->in = f->use;
    }
    /* Backward may-use and forward may-nonzero each grow monotonically.
     * Include both successors even when the other analysis knows a branch
     * is infeasible. A kill is only a definite whole binding write. */
    /* A traceable slot is a local ordinal, independent of instruction UIDs.
     * Recompute pins and per-safepoint facts against the current tier. */
    Buf layout;
    MirSet *states = NULL;
    bool restored = false;
    if (s->a->reuse) {
        bufInit(&layout, s->m->arena);
        MirSet slot = all;
        for (size_t j = 0; j < index; ++j) {
            bool traced = slot && slot->id == j;
            bufPutc(&layout, traced);
            if (traced) slot = slot->rest;
        }
        states = arenaAlloc(s->m->arena, n * 2 * sizeof *states);
        restored = mirReplayRoots(s->a, fn, false, s->pool, index, &layout, states, 2 * n);
    }
    if (restored) {
        for (size_t j = 0; j < n; ++j) {
            MirBlock *b = block(fn, j);
            flow[j].out = mirUnion(b->yes ? states[b->yes->id] : NULL,
                                   b->no ? states[b->no->id] : NULL);
            flow[j].nonzero = states[n + j];
        }
    } else {
        bool changed;
        do {
            changed = false;
            for (size_t j = n; j-- > 0;) {
                MirBlock *b = block(fn, j);
                Flow *f = flow + j;
                f->out = mirUnion(b->yes ? flow[b->yes->id].in : NULL, b->no ? flow[b->no->id].in : NULL);
                changed |= mirInclude(&f->in, mirWithout(f->out, f->def));
            }
            for (size_t j = 0; j < n; ++j) {
                MirBlock *b = block(fn, j);
                Flow *f = flow + j;
                MirSet after = mirUnion(f->gen, mirWithout(f->nonzero, f->def));
                if (b->yes) changed |= mirInclude(&flow[b->yes->id].nonzero, after);
                if (b->no) changed |= mirInclude(&flow[b->no->id].nonzero, after);
            }
        } while (changed);
        if (states) {
            for (size_t j = 0; j < n; ++j) {
                states[j] = flow[j].in;
                states[n + j] = flow[j].nonzero;
            }
            mirRecordRoots(s->a, fn, false, index, &layout, states, 2 * n);
        }
    }
    MirSet pinned = s->pinned[fn->id], direct = mirWithout(all, pinned);
    for (size_t j = 0; j < n; ++j) {
        MirBlock *b = block(fn, j);
        MirSet live = flow[j].out, nonzero = flow[j].nonzero;
        for (size_t k = b->code.len; k-- > 0;) {
            MirInst *i = at(b, k);
            MirSet x = s->local[i->uid];
            if (i->opcode == MIR_STORE) live = mirWithout(live, x);
            if (usesOld(i)) mirInclude(&live, x);
            if (snapshot(s->gc->ops[i->uid])) s->gc->points[i->uid].live = live;
        }
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            MirSet x = s->local[i->uid];
            if (snapshot(s->gc->ops[i->uid])) {
                MirGcPoint *p = &s->gc->points[i->uid];
                p->roots = true;
                p->pinned = pinned;
                p->empty = mirWithout(direct, nonzero);
                p->live = mirIntersect(p->live, mirIntersect(direct, nonzero));
                p->dead = mirWithout(mirIntersect(direct, nonzero), p->live);
            }
            if (i->opcode == MIR_STORE && x) {
                if (i->value->opcode == MIR_NULL) nonzero = mirWithout(nonzero, x);
                else mirInclude(&nonzero, x);
            }
        }
    }
}

/* A small ordered summary is enough for link(a,b) helpers. A normal-exit
 * replacement alone would miss a preceding write, including one through
 * another formal. Replay in source order after substituting actual tokens. */
typedef struct FieldWrite {
    const MirInst *store;
    size_t owner, value; /* SIZE_MAX for a literal null */
    struct FieldWrite *next;
} FieldWrite;

/** @brief Map a read of a parameter to its ordinal in the helper's signature. */
static size_t formal(MirBody *fn, const MirInst *v) {
    if (v && v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL)
        for (size_t k = 0; k < fn->params.len; ++k)
            if (!strcmp(((MirParam *)vecAt(&fn->params, k))->binding, v->place.key)) return k;
    return SIZE_MAX;
}

/** @brief Summarize ordered field stores in a simple helper only when every normal path agrees. */
static FieldWrite *helper(GcAnalysis *s, MirBody *fn) {
    FieldWrite *first = NULL, **tail = &first;
    MirBlock *b = block(fn, 0);
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        if (b != block(fn, j)) return NULL;
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            switch (i->opcode) {
            case MIR_SCOPE_EVENT: if (mirScopeDrain(i)) return NULL; break;
            case MIR_LOAD: case MIR_NULL: break;
            case MIR_STORE: {
                if (s->gc->ops[i->uid] != MIR_GC_BARRIER || i->place.kind != MP_FIELD ||
                    mirType(s->m, i->typeId)->kind != MT_REF) return NULL;
                size_t owner = formal(fn, i->place.base), value = formal(fn, i->value);
                if (owner == SIZE_MAX || (value == SIZE_MAX && i->value->opcode != MIR_NULL)) return NULL;
                *tail = arenaAlloc(s->m->arena, sizeof(FieldWrite));
                **tail = (FieldWrite){i, owner, value, NULL};
                tail = &(*tail)->next;
                break;
            }
            default: return NULL;
            }
        }
        if (mirFinalReturn(b) && j + 1 == fn->blocks.len) return first;
        if (b->term != MIR_JUMP) return NULL;
        b = b->yes;
    }
    return NULL;
}

typedef struct {
    GcAnalysis *s;
    const MirStorage *storage;
    const MirInst *black; /* most recent allocation, before the next possible round */
    uint64_t *dirty; /* possibly non-null fields of each allocation */
    uint64_t *written; /* distinguish the initial zero from a later clear */
    size_t count;
    const MirInst *allocations[128];
} BlockState;

/** @brief Forget initialization and write history for all allocation tokens tracked in this
 * block. */
static void clobber(BlockState *w) {
    for (size_t k = 0; k < w->count; ++k) {
        size_t uid = w->allocations[k]->uid;
        w->dirty[uid] = w->written[uid] = UINT64_MAX;
    }
}

/** @brief Require both the owning slot and the selected region to agree before using a common
 * allocation home. */
static bool sameHome(BlockState *w, const MirInst *a, const MirInst *b) {
    MirArenaArg x = w->storage->operands[a->uid].args[0];
    MirArenaArg y = w->storage->operands[b->uid].args[0];
    return x.scope == y.scope && x.ownerSlot == y.ownerSlot;
}

/* Slot numbers include untraced locals and need not fit in 128. The
 * compact-facts admission check bounds the number of traced bindings. */
typedef struct {
    size_t slot;
    const MirInst *sample;
    bool mixed;
} BindingHome;

/** @brief Meet every write to a private reference binding, including loop back edges.
 *
 * Carry only a physical home, never object identity or blackness. A
 * binding cannot survive exit from the home: placement covers its entire
 * lexical scope and mcClearExitedRoots clears the slot on exit. */
static void recordHome(BlockState *w, MirBody *fn, BindingHome *homes, size_t *count,
                       size_t slot, const MirInst *store, const MirInst *value) {
    if (slot < fn->params.len || (value && value->opcode == MIR_NULL)) return;
    size_t k = 0;
    while (k < *count && homes[k].slot != slot) ++k;
    if (k == *count) homes[(*count)++] = (BindingHome){.slot = slot};
    BindingHome *h = &homes[k];
    if (h->mixed) return;
    const MirProvenance *dest = mirProvenance(w->s->a, store->uid);
    if (!value || value->opcode != MIR_ALLOC || w->s->gc->ops[value->uid] != MIR_GC_NEW ||
        w->storage->operands[value->uid].count != 1 || !dest ||
        !mirOutlives(fn, w->storage->operands[value->uid].args[0].scope, dest->bindingScope) ||
        (h->sample && !sameHome(w, h->sample, value))) {
        h->mixed = true;
        return;
    }
    h->sample = value;
}

/** @brief Omit cross-region accounting only for direct stores with a proven empty old edge. */
static void resolveHomes(BlockState *w, MirBody *fn, const BindingHome *homes, size_t count) {
    GcAnalysis *s = w->s;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = block(fn, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            const MirInst *i = at(b, k);
            if (s->gc->ops[i->uid] != MIR_GC_BARRIER || i->value->opcode != MIR_LOAD) continue;
            MirGcPoint *p = &s->gc->points[i->uid];
            if ((p->edge & (MIR_EDGE_EMPTY | MIR_EDGE_LOCAL)) != MIR_EDGE_EMPTY || p->contexts != 1)
                continue;
            MirSet x = s->local[i->value->uid];
            const MirInst *owner = s->token[i->place.base->uid];
            if (!x || !owner || w->storage->operands[owner->uid].count != 1) continue;
            for (size_t n = 0; n < count; ++n) {
                const BindingHome *h = &homes[n];
                if (h->slot == x->id && !h->mixed && sameHome(w, owner, h->sample)) {
                    p->edge |= MIR_EDGE_LOCAL;
                    break;
                }
            }
        }
    }
}

/** @brief Record whether a field update needs the old value, shading or a cross-region
 * operation.
 *
 * Changing the round does not write fields. Conversely a possible write
 * destroys an initial-zero proof but cannot make a black object white.
 */
static void edge(BlockState *w, const MirInst *i, const MirInst *owner, const MirInst *value) {
    GcAnalysis *s = w->s;
    MirGcPoint *p = &s->gc->points[i->uid];
    unsigned bits = !s->gc->multi ? MIR_EDGE_LOCAL : 0;
    if (mirType(s->m, i->typeId)->kind == MT_REF) {
        if (value && value->opcode == MIR_NULL) bits |= MIR_EDGE_NULL;
        if (value && value == w->black) bits |= MIR_EDGE_BLACK;
        if (i->place.kind == MP_FIELD && s->gc->owners[i->uid] == i->place.base &&
            owner && owner->opcode == MIR_ALLOC && mirType(s->m, owner->typeId)->kind == MT_REF) {
            if (owner == value) bits |= MIR_EDGE_SELF;
            const MirRecord *r = mirRecord(s->m, mirType(s->m, owner->typeId)->element);
            size_t field = r ? mirFieldIndex(r, i->place.key) : SIZE_MAX;
            if (field < 64) {
                uint64_t mask = UINT64_C(1) << field;
                uint64_t *dirty = &w->dirty[owner->uid];
                if (!(w->written[owner->uid] & mask)) bits |= MIR_EDGE_FIRST;
                w->written[owner->uid] |= mask;
                if (!(*dirty & mask)) {
                    bits |= MIR_EDGE_EMPTY;
                    if ((bits & MIR_EDGE_NULL) || (value && value->opcode == MIR_ALLOC && sameHome(w, owner, value)))
                        bits |= MIR_EDGE_LOCAL;
                }
                if (bits & MIR_EDGE_NULL) *dirty &= ~mask;
                else *dirty |= mask;
            } else clobber(w);
        } else clobber(w);
    } else clobber(w);
    /* One emitted helper body must be valid at every call, even a call
     * reached with unknown arguments. Never union positive proofs here. */
    p->edge = p->contexts ? p->edge & bits : bits;
    ++p->contexts;
}

/** @brief Recover the allocation token passed for one parameter, or NULL if its origin is
 * unknown. */
static const MirInst *actual(GcAnalysis *s, const MirInst *call, size_t k) {
    if (k >= call->inputs.len) return NULL;
    const MirInst *arg = call->inputs.data[k];
    return s->token[arg->uid];
}

/** @brief Transfer a callee's field and collection effects to the caller's tracked allocations. */
static void apply(BlockState *w, const MirInst *i, FieldWrite **helpers) {
    GcAnalysis *s = w->s;
    MirGcPoint *p = &s->gc->points[i->uid];
    if (mirCallSite(s->m, i)->output) {
        p->preservesRound = p->preservesFields = true;
        return;
    }
    size_t callee = mirCallee(s->m, i);
    const MirFacts *f = callee < s->m->bodies.len ? mirFacts(s->a, callee) : NULL;
    FieldWrite *steps = f ? helpers[callee] : NULL;
    p->preservesRound = s->gc->ops[i->uid] != MIR_GC_SAVE &&
        (steps || mirEffectEvidence(f, MIR_CAP_ALLOC).confidence == MIR_PROVEN_ABSENT);
    if (!p->preservesRound) w->black = NULL;
    if (steps) {
        for (FieldWrite *step = steps; step; step = step->next)
            edge(w, step->store, actual(s, i, step->owner),
                 step->value == SIZE_MAX ? step->store->value : actual(s, i, step->value));
    } else {
        p->preservesFields = mirEffectEvidence(f, MIR_CAP_WRITE).confidence == MIR_PROVEN_ABSENT;
        if (!p->preservesFields) clobber(w);
    }
}

/** @brief Follow block-local allocation tokens across stores and calls, invalidating facts on
 * unknown effects. */
static void inspect(GcAnalysis *s, MirBody *fn, FieldWrite **helpers, uint64_t *dirty) {
    BlockState w = {.s = s, .storage = mirStorage(s->a, fn->id),
                    .dirty = dirty, .written = dirty + s->m->instructionCount};
    BindingHome homes[128];
    size_t homeCount = 0;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = block(fn, j);
        const MirInst *copies[128] = {0};
        size_t ids[128], count = 0, through[128] = {0};
        w.count = 0;
        w.black = NULL;
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            MirSet x = s->local[i->uid];
            if (x && !mirHas(s->pinned[fn->id], x->id)) {
                size_t pos = 0;
                while (pos < count && ids[pos] != x->id) ++pos;
                if (pos == count) ids[count++] = x->id;
                if (i->opcode == MIR_LOAD) {
                    s->token[i->uid] = copies[pos];
                    if (s->gc->layouts[i->typeId].width && through[pos] < s->gc->lastUse[i->uid])
                        through[pos] = s->gc->lastUse[i->uid];
                }
                if (i->opcode == MIR_STORE) {
                    copies[pos] = s->token[i->value->uid];
                    if (s->gc->multi)
                        recordHome(&w, fn, homes, &homeCount, x->id, i, copies[pos]);
                    through[pos] = 0;
                }
            }
            /* An unmodified direct binding copied into a live MIR temporary
             * is already represented in the snapshot. Never coalesce two
             * independently mutable locations or an address-exposed slot. */
            MirGcPoint *p = &s->gc->points[i->uid];
            if (p->roots && p->live) {
                for (size_t v = 0; v < count; ++v)
                    if (through[v] >= k && mirHas(p->live, ids[v]))
                        mirInclude(&p->covered, mirOne(s->pool, ids[v]));
                p->live = mirWithout(p->live, p->covered);
            }
            if (i->opcode == MIR_ALLOC) {
                s->token[i->uid] = w.black = i;
                w.allocations[w.count++] = i;
            } else if (i->opcode == MIR_NULL) s->token[i->uid] = i;
            else if (i->opcode == MIR_CALL) apply(&w, i, helpers);
            else if (s->gc->ops[i->uid] == MIR_GC_BARRIER)
                edge(&w, i, s->token[i->place.base->uid], s->token[i->value->uid]);
            else if (i->opcode == MIR_SCOPE_EVENT) {
                /* A lexical region key may designate a different activation. */
                memset(copies, 0, sizeof copies);
                memset(through, 0, sizeof through);
                clobber(&w);
                w.black = NULL;
            }
        }
    }
    if (homeCount) {
        resolveHomes(&w, fn, homes, homeCount);
        mirInferLocalBounds(s->a, fn, s->gc, s->local, s->pinned[fn->id]);
    }
}

/** @brief Populate snapshots and barriers from solved placement.
 * Return the local slots so subsequent proofs use the same root numbering. */
const MirSet *mirInferGcFacts(MirAnalyses *a, MirReclamation *gc) {
    MirModule *m = a->moduleIR;
    size_t n = m->bodies.len, u = m->instructionCount;
    GcAnalysis s = {.a = a, .m = m, .gc = gc, .pool = mirSetPool(m->arena)};
    s.pinned = arenaAllocZero(m->arena, n * sizeof *s.pinned);
    s.local = arenaAllocZero(m->arena, u * sizeof *s.local);
    s.token = arenaAllocZero(m->arena, u * sizeof *s.token);
    gc->points = arenaAllocZero(m->arena, u * sizeof *gc->points);
    FieldWrite **helpers = arenaAllocZero(m->arena, n * sizeof *helpers);
    uint64_t *dirty = arenaAllocZero(m->arena, 2 * u * sizeof *dirty);
    for (size_t j = 0; j < n; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        roots(&s, fn);
        helpers[j] = helper(&s, fn);
    }
    for (size_t j = 0; j < n; ++j)
        if (!helpers[j]) inspect(&s, vecAt(&m->bodies, j), helpers, dirty);
    return s.local;
}
