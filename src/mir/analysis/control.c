#include "analysis_internal.h"
#include <string.h>

/** @brief Count both branch edges, including any unproven or unreachable alternatives. */
MirIncoming *mirPredecessors(Arena *arena, MirBody *fn) {
    MirIncoming *in = arenaAllocZero(arena, fn->blocks.len * sizeof *in);
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        MirBlock *next[] = {b->yes, b->no};
        for (size_t k = 0; k < 2; ++k) {
            if (!next[k]) continue;
            MirIncoming *p = &in[next[k]->id];
            if (!p->count++) p->first = b;
            else p->second = b;
        }
    }
    return in;
}

/** @brief Retain fixed-operand proofs even when the interval budget is exhausted. */
static MirCheckProof constantArithmetic(MirModule *m, MirInst *i) {
    if (i->opcode != MIR_BINARY) return 0;
    int64_t n;
    if (!mirFixedInteger(m, i->inputs.data[1], &n)) return 0;
    const MirInst *lhs = i->inputs.data[0];
    const MirType *left = mirType(m, lhs->typeId);
    int width = mirIntegerWidth(left);
    if (!width) return 0;
    if (!strcmp(i->name, "/") || !strcmp(i->name, "%")) {
        MirCheckProof proof = n ? MIR_PROVEN_NONZERO : 0;
        if (n != -1 || left->name[0] == 'u' || width < 64) proof |= MIR_PROVEN_DIV_FITS;
        return proof;
    }
    if ((!strcmp(i->name, "<<") || !strcmp(i->name, ">>")) && n >= 0 && n < width)
        return MIR_PROVEN_SHIFT;
    return 0;
}

/** @brief A fixed index into a known array proves precisely one bounds check. */
static bool inBounds(MirModule *m, const MirPlace *p) {
    const MirType *t = mirType(m, p->base->typeId);
    if (t && t->kind == MT_REF) t = mirType(m, t->element);
    int64_t index;
    return t && t->kind == MT_ARRAY && mirFixedInteger(m, p->subscript, &index) &&
           index >= 0 && index < t->length;
}

/** @brief A nonnegative fixed integer also survives an explicit conversion to u64. */
static int64_t naturalBound(MirModule *m, MirInst *i) {
    if (i->opcode == MIR_CAST && i->inputs.len == 1 && mirIntegerWidth(mirType(m, i->typeId)) == 64 &&
        mirType(m, i->typeId)->name[0] == 'u')
        i = i->inputs.data[0];
    int64_t n;
    return mirFixedInteger(m, i, &n) && n >= 0 ? n : -1;
}

/** @brief Only these instructions preserve the identity of a loaded local and
 * the validity of a checked descriptor. All other instructions end a proof. */
static bool readOnly(MirCode op) {
    switch (op) {
    case MIR_LOAD: case MIR_ADDR: case MIR_INT: case MIR_FLOAT: case MIR_BOOL:
    case MIR_STRING: case MIR_BINARY: case MIR_UNARY: case MIR_CAST:
    case MIR_IS_VARIANT: case MIR_PAYLOAD: case MIR_NULL:
        return true;
    default:
        return false;
    }
}

/** @brief On the true edge of u64 i < N, prove i and N-1-i on fixed
 * arrays of length at least N. Only follow the unique scope entry. */
static void proveRange(MirModule *m, MirBlock *prev, MirBlock *to, MirBlock **from, MirCheckProof *safe) {
    MirInst *test = prev->value;
    if (strcmp(test->name, "<")) return;
    MirInst *subject = test->inputs.data[0];
    const MirType *word = mirType(m, subject->typeId);
    if (subject->opcode != MIR_LOAD || subject->place.kind != MP_LOCAL ||
        !mirIntegerOperand(word) || strcmp(word->name, "u64")) return;
    int64_t limit = naturalBound(m, test->inputs.data[1]);
    if (limit <= 0) return;
    for (size_t k = subject->id + 1; k < prev->code.len; ++k) {
        MirInst *i = *(MirInst **)vecAt(&prev->code, k);
        if (!readOnly(i->opcode) && !(k > test->id && i->opcode == MIR_STORE && i->declaration &&
            i->place.kind == MP_LOCAL && strcmp(i->place.key, subject->place.key))) return;
    }
    if (to->code.len == 1 && mirScopeEnter(*(MirInst **)to->code.data) &&
        to->term == MIR_JUMP && from[to->yes->id] == to && to->yes->id != 0)
        to = to->yes;
    for (size_t k = 0; k < to->code.len; ++k) {
        MirInst *i = *(MirInst **)vecAt(&to->code, k);
        if (i->place.kind == MP_INDEX) {
            const MirType *t = mirType(m, i->place.base->typeId);
            if (t && t->kind == MT_REF) t = mirType(m, t->element);
            MirInst *v = i->place.subscript;
            if (v->opcode == MIR_BINARY && !strcmp(v->name, "-") && v->typeId == subject->typeId &&
                naturalBound(m, v->inputs.data[0]) == limit - 1)
                v = v->inputs.data[1];
            if (t && t->kind == MT_ARRAY && t->length >= limit && v->opcode == MIR_LOAD &&
                v->place.kind == MP_LOCAL && v->typeId == subject->typeId &&
                !strcmp(v->place.key, subject->place.key))
                safe[i->uid] |= MIR_PROVEN_BOUNDS;
        }
        if (!readOnly(i->opcode)) return;
    }
}

/** @brief Prove projections from a tested snapshot. Require one incoming
 * edge, the exact tag or bound, and the same value across the branch. */
static void proveGuards(MirModule *m, MirBody *fn, MirCheckProof *safe, Arena *mem) {
    MirBlock **from = arenaAllocZero(mem, fn->blocks.len * sizeof *from);
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        MirBlock *next[] = {b->yes, b->no};
        for (size_t k = 0; k < 2; k++) {
            MirBlock *target = next[k];
            if (!target) continue;
            /* The destination itself marks an ambiguous incoming edge. */
            from[target->id] = from[target->id] ? target : b;
        }
    }
    for (size_t j = 1; j < fn->blocks.len; j++) {
        MirBlock *to = *(MirBlock **)vecAt(&fn->blocks, j), *prev = from[j];
        if (!prev || prev == to || prev->term != MIR_BRANCH || prev->yes != to || !to->code.len) continue;
        MirInst *test = prev->value;
        if (test->opcode == MIR_BINARY) {
            proveRange(m, prev, to, from, safe);
            continue;
        }
        if (test->opcode != MIR_IS_VARIANT) continue;
        MirInst *subject = test->inputs.data[0], *copy = *(MirInst **)to->code.data;
        if (copy->opcode != MIR_LOAD || copy->place.kind != MP_LOCAL ||
            copy->typeId != subject->typeId) continue;
        /* A branch may spill the tested value itself into a fresh carry.
         * Only declarations can intervene. Never infer equality of two field reads. */
        bool stable = subject->opcode == MIR_LOAD && subject->place.kind == MP_LOCAL &&
                      subject->id + 1 == test->id && !strcmp(copy->place.key, subject->place.key);
        for (size_t k = test->id + 1; k < prev->code.len; k++) {
            MirInst *spill = *(MirInst **)vecAt(&prev->code, k);
            if (spill->opcode != MIR_STORE || spill->place.kind != MP_LOCAL || !spill->declaration) {
                stable = false;
                break;
            }
            if (!strcmp(spill->place.key, copy->place.key))
                stable = spill->value == subject && spill->typeId == subject->typeId;
        }
        if (!stable) continue;
        for (size_t k = 1; k < to->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&to->code, k);
            if (i->opcode == MIR_PAYLOAD && i->inputs.data[0] == copy && !strcmp(i->name, test->name))
                safe[i->uid] |= MIR_PROVEN_PAYLOAD;
        }
    }
}

/** @brief Compare snapshots within a single uninterrupted read sequence. */
static bool sameRead(const MirInst *a, const MirInst *b, size_t start) {
    if (a == b) return true;
    if (a->typeId != b->typeId || a->opcode != b->opcode) return false;
    if (a->opcode == MIR_INT) return a->data.integer == b->data.integer;
    return a->id >= start && b->id >= start && a->opcode == MIR_LOAD &&
           a->place.kind == MP_LOCAL && b->place.kind == MP_LOCAL &&
           !strcmp(a->place.key, b->place.key);
}

/** @brief Reuse a successful index or descriptor check only within this block.
 * Neither an equal index on a different view nor a bound proves freshness.
 * Forget both witnesses on every operation outside the read-only subset. */
static void proveReads(MirModule *m, MirBlock *b, const MirValidity *access, MirCheckProof *safe) {
    const MirPlace *last = NULL;
    const MirInst *checked = NULL;
    size_t start = 0;
    for (size_t k = 0; k < b->code.len; ++k) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        const MirPlace *p = &i->place;
        safe[i->uid] |= constantArithmetic(m, i);
        if (p->kind == MP_INDEX) {
            if (inBounds(m, p) || (last && sameRead(last->base, p->base, start) &&
                                   sameRead(last->subscript, p->subscript, start)))
                safe[i->uid] |= MIR_PROVEN_BOUNDS;
            last = p;
        }
        if (access && p->base && mirIsView(mirType(m, p->base->typeId)) &&
            (access->external || access->inlineStorage || access->guard[i->uid])) {
            if (checked && sameRead(checked, p->base, start))
                safe[i->uid] |= MIR_PROVEN_BASE_VALID;
            checked = p->base;
        }
        if (!readOnly(i->opcode)) {
            start = k + 1;
            last = NULL;
            checked = NULL;
        }
    }
}

/** @brief A nonnegative signed word, including a validated view length,
 * always fits the unsigned 64 bit count accepted by storage providers. */
static bool countCast(MirModule *m, MirInst *i) {
    const MirType *dst = mirType(m, i->typeId);
    if (!dst || dst->kind != MT_BUILTIN || !dst->name || strcmp(dst->name, "u64")) return false;
    MirInst *v = i->inputs.data[0];
    if (v->opcode == MIR_INT) return v->data.integer >= 0;
    if (v->opcode != MIR_LOAD || v->place.kind != MP_FIELD || strcmp(v->place.key, "len")) return false;
    const MirType *t = mirType(m, v->place.base->typeId);
    return mirIsView(t) || (t->kind == MT_REF && mirIsView(mirType(m, t->element)));
}

/** @brief Classify the checks associated with a reached operation. */
unsigned mirLocalTrapReasons(MirModule *m, const MirValidity *access, MirInst *i, MirCheckProof proven) {
    unsigned bits = access && access->guard[i->uid] ? MIR_TRAP_ACCESS : 0;
    if ((i->place.kind == MP_INDEX || i->opcode == MIR_VIEW) && !(proven & MIR_PROVEN_BOUNDS)) bits |= MIR_TRAP_BOUNDS;
    if (i->opcode == MIR_ALLOC) bits |= MIR_TRAP_ALLOCATION;
    if (i->opcode == MIR_PAYLOAD && !(proven & MIR_PROVEN_PAYLOAD)) bits |= MIR_TRAP_CONTRACT;
    if (i->opcode == MIR_GAP) bits |= MIR_TRAP_UNKNOWN;
    const MirType *result = mirType(m, i->typeId);
    bool real = result && result->kind == MT_BUILTIN && result->name && result->name[0] == 'f';
    if (i->opcode == MIR_CAST && i->data.checkedCast && !(proven & MIR_PROVEN_CAST) && !countCast(m, i))
        bits |= MIR_TRAP_ARITHMETIC;
    if (i->opcode == MIR_BINARY && !real) {
        if ((!strcmp(i->name, "/") || !strcmp(i->name, "%")) &&
            (proven & MIR_PROVEN_DIVISION) != MIR_PROVEN_DIVISION) bits |= MIR_TRAP_ARITHMETIC;
        if ((!strcmp(i->name, "<<") || !strcmp(i->name, ">>")) &&
            !(proven & MIR_PROVEN_SHIFT)) bits |= MIR_TRAP_ARITHMETIC;
    }
    if (mirProviderCall(i)) {
        const ProviderMethod *spec = providerMethod(i->data.provider);
        if (!spec->noTrap) bits |= MIR_TRAP_CONTRACT;
        if (spec->allocates) bits |= MIR_TRAP_ALLOCATION;
    }
    if (i->opcode == MIR_CALL && i->calleeValue) bits |= MIR_TRAP_CONTRACT;
    if (i->opcode == MIR_CALL && mirCallSite(m, i)->partition) bits |= MIR_TRAP_ALLOCATION | MIR_TRAP_BOUNDS;
    if (i->opcode == MIR_CALL && (mirCallSite(m, i)->deferScope || mirCallSite(m, i)->group)) bits |= MIR_TRAP_ALLOCATION;
    return bits;
}

/* Each body is pending at most once. The return solver watches potential
 * calls, whereas trap propagation only watches calls reached at the fixed point. */
typedef struct {
    Vec *callers;
    size_t *work;
    bool *queued;
    size_t count;
} Dependencies;

/** @brief Start one backward propagation with every function pending. */
static Dependencies dependencies(Arena *scratch, size_t count) {
    Dependencies g = {.count = count};
    g.callers = arenaAlloc(scratch, count * sizeof *g.callers);
    g.work = arenaAlloc(scratch, count * sizeof *g.work);
    g.queued = arenaAlloc(scratch, count * sizeof *g.queued);
    for (size_t j = 0; j < count; ++j) {
        vecInit(&g.callers[j], scratch, sizeof(size_t));
        g.work[j] = j;
        g.queued[j] = true;
    }
    return g;
}

/** @brief Reopen a dependent only when its input has grown. */
static void enqueue(Dependencies *g, size_t id) {
    if (g->queued[id]) return;
    g->queued[id] = true;
    g->work[g->count++] = id;
}

/** @brief Traverse normal continuations until the first call without a return witness. */
static bool visitReturns(MirModule *m, MirBody *fn, MirControl *all, MirBlockControl *seen,
                         MirBlock **queue, size_t *witness) {
    MirControl *out = &all[fn->id];
    bool before = out->neverReturns;
    /* An unstarted activation can always close, even when the first
     * normal step would trap or enter an infinite loop. */
    if (fn->decl->resumes) out->neverReturns = false;
    memset(seen, 0, fn->blocks.len * sizeof *seen);
    queue[0] = *(MirBlock **)fn->blocks.data;
    seen[0].reached = true;
    size_t tail = 1;
    for (size_t head = 0; head < tail; head++) {
        MirBlock *bb = queue[head];
        MirBlockControl *block = &seen[bb->id];
        for (size_t k = 0; k < bb->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            if (i->opcode != MIR_CALL) continue;
            MirBodyId target = mirCallee(m, i);
            const MirCallSite *site = mirCallSite(m, i);
            if (target < m->bodies.len && all[target].neverReturns && !site->group && !site->partition) {
                block->stop = i;
                break;
            }
        }
        if (block->stop) continue;
        if (bb->term == MIR_RETURN || bb->term == MIR_DIVERGE) {
            /* Reaching the end of a diverging call means its target has
             * no proof. Do not silently trust an unverified declaration. */
            out->neverReturns = false;
            out->normalLine = bb->line;
            if (witness) witness[fn->id] = bb->id + 1;
        }
        MirBlock *next[] = {bb->yes, bb->no};
        for (size_t n = 0; n < 2; n++) {
            MirBlock *succ = next[n];
            if (!succ || seen[succ->id].reached) continue;
            seen[succ->id].reached = true;
            queue[tail++] = succ;
        }
    }
    /* Reachability only grows as additional callee returns are proven. */
    out->blocks = seen;
    return before != out->neverReturns;
}

/** @brief Find all normal return witnesses, including through recursive components. */
MirControl *mirInferReturns(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    Arena scratch;
    arenaInit(&scratch, 4096);
    size_t count = m->bodies.len, width = 1;
    MirControl *all = arenaAllocZero(m->arena, count * sizeof *all);
    MirBlockControl **seen = arenaAlloc(&scratch, count * sizeof *seen);
    size_t *witness = a->reuse ? arenaAllocZero(&scratch, count * sizeof *witness) : NULL;
    bool *solved = a->reuse ? arenaAllocZero(&scratch, count * sizeof *solved) : NULL;
    Dependencies g = dependencies(&scratch, count);
    for (size_t j = 0; j < count; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        all[j].neverReturns = true;
        seen[j] = arenaAlloc(m->arena, fn->blocks.len * sizeof *seen[j]);
        if (solved) solved[j] = mirReplayReturns(a, fn, &all[j], seen[j]);
        if (fn->blocks.len > width) width = fn->blocks.len;
    }
    for (size_t j = 0; j < m->calls.len; ++j) {
        MirCallSite *site = vecAt(&m->calls, j);
        if (site->kind != MIR_CALL_DIRECT || site->output || site->group || site->partition) continue;
        const MirDecl *decl = mirDecl(m, site->declId);
        if (decl && decl->bodyId < count)
            *(size_t *)vecPush(&g.callers[decl->bodyId]) = site->caller;
    }
    MirBlock **queue = arenaAlloc(&scratch, width * sizeof *queue);
    while (g.count) {
        size_t id = g.work[--g.count];
        g.queued[id] = false;
        if (solved && solved[id]) continue;
        if (!visitReturns(m, vecAt(&m->bodies, id), all, seen[id], queue, witness)) continue;
        for (size_t k = 0; k < g.callers[id].len; ++k)
            enqueue(&g, *(size_t *)vecAt(&g.callers[id], k));
    }
    if (a->reuse) mirRecordReturns(a, all, witness);
    arenaReset(&scratch);
    return all;
}

/** @brief Collect local effects and live call edges up to and including the stopping call. */
static void collectTraps(MirModule *m, MirBody *fn, MirControl *out, const MirValidity *access, Vec *callers) {
    bool checked = !fn->decl->unchecked;
    if (checked && (fn->decl->validateAccess || fn->decl->checkedHandle)) out->mayTrap |= MIR_TRAP_ACCESS;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        const MirBlockControl *block = &out->blocks[j];
        if (!block->reached) continue;
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < bb->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            unsigned traps = mirLocalTrapReasons(m, access, i, out->proven[i->uid]);
            if (!checked)
                traps &= ~(MIR_TRAP_ACCESS | MIR_TRAP_BOUNDS | MIR_TRAP_ARITHMETIC | MIR_TRAP_CONTRACT);
            out->mayTrap |= traps;
            if (i->opcode != MIR_CALL || mirProviderCall(i)) continue;
            MirOutput output = mirCallSite(m, i)->output;
            if (output) {
                out->outputMask |= 1u << output;
                if (i->inputs.len) {
                    const MirType *t = mirType(m, i->inputs.data[i->inputs.len - 1]->typeId);
                    if (t && t->kind == MT_BUILTIN) {
                        out->scalarOutput = true;
                        out->floatOutput |= t->name[0] == 'f';
                    }
                }
                continue;
            }
            Primitive op = mirMemoryOp(m, i);
            if (op) {
                if (op >= PRIM_WEAK_ADDR && op <= PRIM_WEAK_GEN) out->mayTrap |= MIR_TRAP_CONTRACT;
                else if (checked && op != PRIM_SIZE && op != PRIM_DROP) out->mayTrap |= MIR_TRAP_BOUNDS;
                continue;
            }
            const MirBoundary *foreign = mirForeign(m, i);
            if (foreign && foreign->noTrap) continue;
            MirBodyId target = mirCallee(m, i);
            if (target < m->bodies.len) *(size_t *)vecPush(&callers[target]) = fn->id;
            else out->mayTrap |= MIR_TRAP_UNKNOWN;
            if (i == block->stop) break;
        }
        if (!block->stop && bb->term == MIR_TRAP) out->mayTrap |= MIR_TRAP_EXPLICIT;
    }
}

/** @brief Prove local checks once, then propagate reason bits over stable reachable edges. */
void mirInferControl(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    MirControl *all = a->control;
    Arena scratch;
    arenaInit(&scratch, 4096);
    MirCheckProof *safe = arenaAllocZero(m->arena, (m->instructionCount + 1) * sizeof *safe);
    mirProveRanges(a, safe, &scratch);
    Dependencies g = dependencies(&scratch, m->bodies.len);
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        all[j].proven = safe;
        if (!a->reuse || !mirRangesReused(a, j)) {
            proveGuards(m, fn, safe, &scratch);
            if (a->reuse) mirRecordRanges(a, fn, safe);
        }
        const MirValidity *access = mirValidity(a, j);
        for (size_t k = 0; k < fn->blocks.len; ++k)
            proveReads(m, *(MirBlock **)vecAt(&fn->blocks, k), access, safe);
        collectTraps(m, fn, &all[j], access, g.callers);
    }
    while (g.count) {
        size_t id = g.work[--g.count];
        g.queued[id] = false;
        if (!all[id].mayTrap) continue;
        for (size_t k = 0; k < g.callers[id].len; ++k) {
            size_t caller = *(size_t *)vecAt(&g.callers[id], k);
            if (!(all[id].mayTrap & ~all[caller].mayTrap)) continue;
            all[caller].mayTrap |= all[id].mayTrap;
            enqueue(&g, caller);
        }
    }
    arenaReset(&scratch);
}
