/* Direct call frequency estimates from reachable MIR, independent of C spelling. */
#include "analysis_internal.h"

typedef struct Edge {
    size_t to;
    struct Edge *next;
} Edge;

typedef struct {
    Edge *next;
    size_t index, low;
    bool active, cyclic, otherUse, onPath, loopTarget;
} Vertex;

/** @brief Add a directed adjacency entry owned by the graph's arena. */
static void connectVertex(Arena *arena, Vertex *from, size_t to) {
    Edge *edge = arenaAlloc(arena, sizeof *edge);
    *edge = (Edge){to, from->next};
    from->next = edge;
}

/** @brief Identify cyclic components in a block or call graph without recursive traversal.
 *
 * Iterative Tarjan traversal. Use it on both block and direct call graphs:
 * block numbering alone cannot distinguish a loop from a backwards merge.
 * Consumes the adjacency lists. */
static void markCycles(Arena *arena, Vertex *v, size_t n) {
    size_t *path = arenaAlloc(arena, n * sizeof *path);
    size_t *open = arenaAlloc(arena, n * sizeof *open);
    size_t serial = 0, depth = 0, count = 0;
    for (size_t root = 0; root < n; ++root) {
        if (v[root].index) continue;
        path[depth++] = root;
        while (depth) {
            size_t id = path[depth - 1];
            Vertex *p = v + id;
            if (!p->index) {
                p->index = p->low = ++serial;
                p->active = p->onPath = true;
                open[count++] = id;
            }
            if (p->next) {
                size_t to = p->next->to;
                p->next = p->next->next;
                if (to == id) p->cyclic = true;
                /* Count each distinct DFS ancestor once, regardless of the
                 * number of continue edges. A backwards merge is not a loop. */
                if (v[to].onPath) v[to].loopTarget = true;
                if (!v[to].index) path[depth++] = to;
                else if (v[to].active && v[to].index < p->low) p->low = v[to].index;
                continue;
            }
            if (p->index == p->low) {
                bool multi = open[count - 1] != id;
                size_t member;
                do {
                    member = open[--count];
                    v[member].active = false;
                    v[member].cyclic |= multi;
                } while (member != id);
            }
            p->onPath = false;
            --depth;
            if (depth && v[path[depth - 1]].low > p->low)
                v[path[depth - 1]].low = p->low;
        }
    }
}

typedef struct {
    size_t caller, callee;
    bool inLoop;
} Use;

/** @brief Estimate reachable body cost and collect direct calls with their loop context. */
static void scan(MirAnalyses *a, MirBody *fn, Vertex *calls, MirInlineAdvice *out, Vec *uses) {
    MirModule *m = a->moduleIR;
    const MirControl *control = mirControl(a, fn->id);
    Vertex *blocks = arenaAllocZero(m->arena, fn->blocks.len * sizeof *blocks);
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        if (!control->blocks[k].reached || control->blocks[k].stop) continue;
        if (b->yes) connectVertex(m->arena, blocks + k, b->yes->id);
        if (b->no) connectVertex(m->arena, blocks + k, b->no->id);
    }
    markCycles(m->arena, blocks, fn->blocks.len);
    MirInlineAdvice *info = out + fn->id;
    bool loopTarget = false;
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        if (!control->blocks[k].reached) continue;
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        info->hasLoop |= blocks[k].cyclic;
        if (blocks[k].loopTarget) {
            info->multipleLoopTargets |= loopTarget;
            loopTarget = true;
        }
        for (size_t j = 0; j < b->code.len; ++j) {
            MirInst *i = *(MirInst **)vecAt(&b->code, j);
            ++info->cost;
            if (i->opcode == MIR_CALL) {
                MirBodyId to = mirCallee(m, i);
                const MirCallSite *s = mirCallSite(m, i);
                if (to < m->bodies.len &&
                    (s->kind != MIR_CALL_DIRECT || s->abi != MIR_ABI_NATIVE || s->boxedFrame ||
                     s->implicitCopy || s->group || s->partition || s->deferScope))
                    calls[to].otherUse = true;
                if (to < m->bodies.len && !s->group && !s->partition) {
                    connectVertex(m->arena, calls + fn->id, to);
                    ++out[to].sites;
                    out[to].loopSites += blocks[k].cyclic;
                    *(Use *)vecPush(uses) = (Use){fn->id, to, blocks[k].cyclic};
                }
            }
            if (control->blocks[k].stop == i) break;
        }
    }
}

enum { EXPANSION_LIMIT = 160, SMALL_HELPER = 24 };

/** @brief A local function reached only through ordinary, direct native calls. */
static bool privateBody(const MirBody *fn, const Vertex *calls) {
    const MirDecl *d = fn->decl;
    return !calls[fn->id].otherUse && !calls[fn->id].cyclic && !fn->groups.len &&
           d->kind == MIR_DECL_FUNCTION && d->abi == MIR_ABI_NATIVE && !d->command && !d->dispatch &&
           !d->addressed && !d->closure && !d->resourceHook && !d->yieldType && !d->resumes &&
           !(d->boundary && (d->boundary->exported || d->boundary->body));
}

/** @brief Find the one call in a small wrapper, rejecting branches before it.
 *
 * A conditional slow path is not necessarily hot. A branch inspecting the
 * result, e.g. converting the callee's status to a boolean, is harmless.
 */
static MirBodyId forwardedTarget(MirModule *m, MirBody *fn) {
    MirBodyId target = SIZE_MAX;
    if (fn->blocks.len > SMALL_HELPER) return SIZE_MAX;
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        if (b->code.len > SMALL_HELPER) return SIZE_MAX;
        for (size_t j = 0; j < b->code.len; ++j) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, j);
            if (i->opcode != MIR_CALL) continue;
            if (target != SIZE_MAX) return SIZE_MAX;
            target = mirCallee(m, i);
            if (target >= m->bodies.len) return SIZE_MAX;
        }
        if (target == SIZE_MAX &&
            (b->term != MIR_JUMP || k + 1 == fn->blocks.len ||
             b->yes != *(MirBlock **)vecAt(&fn->blocks, k + 1))) return SIZE_MAX;
    }
    return target;
}

/** @brief Reconsider an otherwise cold helper behind single-use loop wrappers.
 *
 * Only walk wrappers already selected by the two rounds below. Their cost
 * limit is smaller than the separation threshold, so selecting a target
 * cannot extend another chain. Charge the whole path to the original loop.
 */
static void expandForwarder(MirModule *m, const Vertex *calls, MirInlineAdvice *out,
                            const Use *use, size_t *spent) {
    MirBodyId id = use->callee;
    if (!use->inLoop || !out[id].preferInline) return;
    const MirBody *loop = vecAt(&m->bodies, use->caller);
    if (!privateBody(loop, calls) || loop->decl->inlinePolicy == MIR_INLINE_ALWAYS) return;
    size_t cost = spent[use->caller];
    while (out[id].preferInline && out[id].cost <= SMALL_HELPER) {
        MirBody *fn = vecAt(&m->bodies, id);
        if (out[id].sites != 1 || !privateBody(fn, calls)) return;
        id = forwardedTarget(m, fn);
        if (id >= m->bodies.len) return;
        MirInlineAdvice *target = out + id;
        if (target->cost > EXPANSION_LIMIT - cost) return;
        cost += target->cost;
        if (!target->keepSeparate) continue;
        if (target->sites != 1 || target->hasLoop ||
            !privateBody(vecAt(&m->bodies, id), calls)) return;
        spent[use->caller] = cost;
        target->keepSeparate = false;
        target->preferInline = true;
        return;
    }
}

/** @brief Budget repeated expansion per caller. Leave general inlining to the target. */
MirInlineAdvice *mirInferInlining(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    size_t n = m->bodies.len;
    MirInlineAdvice *out = arenaAllocZero(m->arena, n * sizeof *out);
    Vertex *calls = arenaAllocZero(m->arena, n * sizeof *calls);
    Vec uses;
    vecInit(&uses, m->arena, sizeof(Use));
    for (size_t j = 0; j < n; ++j) scan(a, vecAt(&m->bodies, j), calls, out, &uses);
    markCycles(m->arena, calls, n);
    for (size_t j = 0; j < n; ++j) out[j].recursive = calls[j].cyclic;

    /* A forced expansion must have only one direct site. Bound the extra
     * work even in loops containing many small calls. A loop body itself
     * is never forced, so the second round only considers one helper layer. */
    size_t *spent = arenaAllocZero(m->arena, n * sizeof *spent);
    for (unsigned round = 0; round < 2; ++round) {
        for (size_t k = 0; k < uses.len; ++k) {
            const Use *use = vecAt(&uses, k);
            const MirBody *body = vecAt(&m->bodies, use->callee);
            const MirDecl *d = body->decl;
            MirInlineAdvice *callee = out + use->callee;
            /* A validated copy or clone has ordinary call/return semantics.
             * This hint still expands a single direct site and never moves
             * the call across a branch or duplicates the source evaluation. */
            if (d->inlinePolicy != MIR_INLINE_DEFAULT || d->abi != MIR_ABI_NATIVE ||
                d->addressed || d->command || d->closure || (d->resourceHook && !d->readHook) ||
                d->yieldType || d->resumes || body->groups.len || callee->recursive) continue;
            const MirInlineAdvice *caller = out + use->caller;
            if (!round && !use->inLoop && !callee->loopSites && callee->cost >= 64 &&
                caller->cost < callee->cost && !caller->hasLoop)
                callee->keepSeparate = true;
            if (callee->sites != 1 || callee->hasLoop || callee->keepSeparate) continue;
            if (callee->preferInline) continue;
            size_t charge = callee->cost;
            if (!round) {
                if (!use->inLoop || charge > 96) continue;
            } else {
                if (!caller->loopSites || charge > SMALL_HELPER) continue;
                if (!caller->preferInline) {
                    /* Explicitly inlined wrappers can hide a loop from their
                     * leaf helper. Charge every direct expansion of the wrapper. */
                    MirBody *parent = vecAt(&m->bodies, use->caller);
                    if (parent->decl->inlinePolicy != MIR_INLINE_ALWAYS || caller->recursive ||
                        charge > EXPANSION_LIMIT / caller->sites) continue;
                    charge *= caller->sites;
                }
            }
            if (spent[use->caller] + charge > EXPANSION_LIMIT) continue;
            spent[use->caller] += charge;
            callee->preferInline = true;
        }
    }
    for (size_t k = 0; k < uses.len; ++k)
        expandForwarder(m, calls, out, vecAt(&uses, k), spent);
    return out;
}
