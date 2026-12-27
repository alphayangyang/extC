#include "emit_internal.h"

/** @brief An empty arm jumps directly to the binding's lexical exit. */
static bool dropsBinding(const MirBlock *arm, MirRegionId scope) {
    if (arm->scope != scope) return false;
    if (!arm->code.len && arm->term == MIR_JUMP) arm = arm->yes;
    if (arm->scope != scope || !arm->code.len) return false;
    const MirInst *first = *(MirInst **)arm->code.data;
    return first->opcode == MIR_ARENA_EXIT && first->data.arenaId == scope;
}

/** @brief Sink a T2 allocation past a private scalar prefix, before either edge runs.
 *
 * The original poll is first in this block: it has no temporary roots.
 * The new binding is omitted at that poll, and no other traced location
 * can change before the branch. Only nontrapping scalar work is allowed
 * in between. Every use of a reference load must be a direct field access.
 * The skipped edge leaves the scope before its first user instruction.
 * Keep only existing scalar values, never a stack address or a copy of
 * the record, even when an untouched array field is large. */
static BranchAllocation *planBranch(MirModule *m, MirBlock *b, Vec *locals, const OperandPlan *plan,
                               const MirStorage *storage, const MirReclamation *gc,
                               const MirValidity *access, const MirControl *control, const bool *weak) {
    MirInst **code = (MirInst **)b->code.data;
    const MirInst *site = code[0], *bind = code[1];
    if (site->opcode != MIR_ALLOC || gc->ops[site->uid] != MIR_GC_NEW || plan[0].uses != 1 ||
        site->inputs.len || access->guard[site->uid] || access->guard[bind->uid] ||
        gc->ops[bind->uid] != MIR_GC_SKIP ||
        bind->opcode != MIR_STORE || !bind->declaration || bind->data.join || bind->value != site ||
        bind->place.kind != MP_LOCAL || bind->typeId != site->typeId || plan[1].uses) return NULL;
    const MirArenaOperands row = storage->operands[site->uid];
    if (row.count != 1 || row.args[0].ownerSlot || row.args[0].scope != MIR_ROOT_REGION ||
        storage->scopes[MIR_ROOT_REGION] != MIR_STORAGE_LOCAL) return NULL;
    bool yes = dropsBinding(b->yes, b->scope), no = dropsBinding(b->no, b->scope);
    if (yes == no) return NULL;
    size_t slot = mcLocalId(locals, bind->place.key);
    if (slot == SIZE_MAX) return NULL;
    const Local *x = vecAt(locals, slot);
    const MirGcPoint *point = &gc->points[site->uid];
    if (x->scope != b->scope || x->guarded || x->indirect || x->retained ||
        !point->roots || mirHas(point->pinned, slot) ||
        (!mirHas(point->dead, slot) && !mirHas(point->empty, slot))) return NULL;
    const MirType *ref = mirType(m, site->typeId);
    MirTypeId id = ref->element;
    const MirRecord *r = mirRecord(m, id);
    if (ref->kind != MT_REF || !ref->writable || ref->nullable || weak[id] || gc->layouts[id].width ||
        (access->inlineStorage && access->inlineStorage[id]) || !mcScalarRecord(m, id, r, false)) return NULL;
    size_t uses = 0, fields = 0;
    unsigned written = 0;
    for (size_t k = 2; k < b->code.len; ++k) {
        const MirInst *i = code[k];
        if (gc->ops[i->uid] != MIR_GC_SKIP || access->guard[i->uid]) return NULL;
        if (i->place.kind == MP_LOCAL && !strcmp(i->place.key, bind->place.key)) {
            if (i->opcode != MIR_LOAD || i->typeId != site->typeId) return NULL;
            uses += plan[k].uses;
            continue;
        }
        if (!mcScalarType(mirType(m, i->typeId))) return NULL;
        if (i->opcode == MIR_LOAD || i->opcode == MIR_STORE) {
            if (i->place.kind == MP_LOCAL) continue;
            const MirInst *base = i->place.base;
            if (i->place.kind != MP_FIELD || !base || base->opcode != MIR_LOAD ||
                base->place.kind != MP_LOCAL || strcmp(base->place.key, bind->place.key)) return NULL;
            ++fields;
            size_t f = mirFieldIndex(r, i->place.key);
            if (f >= r->count || r->fields[f].type != i->typeId) return NULL;
            if (i->opcode == MIR_STORE) {
                if (plan[k].uses || i->value->typeId != i->typeId) return NULL;
                written |= 1u << f;
            } else if (!(written & (1u << f))) return NULL;
        } else if (i->opcode == MIR_BINARY) {
            MirCheckProof p = control->proven[i->uid];
            if ((mcShift(i->name) && !(p & MIR_PROVEN_SHIFT)) ||
                (mcDivision(i->name) && (p & MIR_PROVEN_DIVISION) != MIR_PROVEN_DIVISION)) return NULL;
        } else if (i->opcode != MIR_UNARY && i->opcode != MIR_INT &&
                   i->opcode != MIR_BOOL && i->opcode != MIR_FLOAT) return NULL;
    }
    if (uses != fields) return NULL;
    BranchAllocation *branch = arenaAllocZero(m->arena, sizeof *branch);
    branch->skip = yes ? b->yes : b->no;
    branch->record = r;
    branch->ref = site->typeId;
    bufInit(&branch->allocation, m->arena);
    return branch;
}

/* Bound the amount of work spent finding and duplicating a guard. */
enum { PREFIX_LIMIT = 32 };

/** @brief Follow only an omitted lexical exit and empty forward jumps to the continuation. */
static const MirBlock *continuation(const MirBlock *b, const BranchAllocation *branch,
                                    const MirStorage *storage) {
    const MirBlock *exit = branch->skip;
    if (!exit->code.len && exit->term == MIR_JUMP) exit = exit->yes;
    if (storage->scopes[b->scope] != MIR_STORAGE_OMIT || exit->code.len != 1 ||
        exit->term != MIR_JUMP || exit->value || (*(MirInst **)exit->code.data)->data.cancel) return NULL;
    /* dropsBinding already checked the sole instruction and its scope. */
    const MirBlock *next = exit->yes;
    for (size_t n = 0; n < PREFIX_LIMIT; ++n) {
        if (next->term != MIR_JUMP || next->code.len || next->value) return next;
        if (next->yes->id <= next->id) return NULL;
        next = next->yes;
    }
    return NULL;
}

/** @brief Prove identical scalar computation and stores, up to the private record's identity.
 *
 * planBranch proves each private field read has a defining store. Matching
 * local value numbers and field names then maps that definition to the same
 * scalar in the other arm, even for records of different types or sizes.
 */
static bool samePrefix(MirModule *m, const MirBlock *a, const MirBlock *b) {
    if (a->code.len != b->code.len || a->code.len > PREFIX_LIMIT || a->value->id != b->value->id)
        return false;
    MirInst **xs = (MirInst **)a->code.data, **ys = (MirInst **)b->code.data;
    for (size_t k = 2; k < a->code.len; ++k) {
        MirInst *x = xs[k], *y = ys[k];
        if (x->opcode != y->opcode || x->inputs.len != y->inputs.len) return false;
        for (size_t j = 0; j < x->inputs.len; ++j)
            if (mcInput(x, j)->id != mcInput(y, j)->id) return false;
        if (x->opcode == MIR_LOAD || x->opcode == MIR_STORE) {
            if (x->place.kind != y->place.kind || x->data.join || y->data.join ||
                x->declaration || y->declaration) return false;
            if (x->opcode == MIR_STORE && x->value->id != y->value->id) return false;
            if (x->place.kind == MP_LOCAL) {
                bool left = !strcmp(x->place.key, xs[1]->place.key);
                bool right = !strcmp(y->place.key, ys[1]->place.key);
                if (left != right) return false;
                if (left) continue;
            } else if (x->place.base->id != y->place.base->id) return false;
            if (strcmp(x->place.key, y->place.key)) return false;
        } else if (x->opcode == MIR_BINARY || x->opcode == MIR_UNARY) {
            if (strcmp(x->name, y->name)) return false;
        } else if (x->opcode == MIR_INT) {
            if (x->data.integer != y->data.integer) return false;
        } else if (x->opcode == MIR_BOOL) {
            if (x->data.boolean != y->data.boolean) return false;
        } else return false;
        if (x->typeId != y->typeId || mcFloatType(mirType(m, x->typeId))) return false;
    }
    return true;
}

/** @brief Skipped selectors may only inspect ordinary local integer or boolean values. */
static bool passiveSelector(MirModule *m, const MirBlock *b, const MirValidity *access) {
    for (size_t k = 0; k < b->code.len; ++k) {
        const MirInst *i = ((MirInst **)b->code.data)[k];
        const MirType *t = mirType(m, i->typeId);
        if (!mcScalarType(t) || mcFloatType(t) || access->guard[i->uid]) return false;
        if (i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL && !i->data.join) continue;
        if (i->opcode == MIR_INT || i->opcode == MIR_BOOL) continue;
        if (i->opcode != MIR_BINARY || !mcBinaryOp(i->name) || mcShift(i->name) ||
            mcDivision(i->name)) return false;
    }
    return true;
}

/** @brief Copy only the common exit test, never a store, call or possible trap.
 *
 * On a hit, enter the original first arm. Its scalar work and scope
 * teardown run exactly once. On a miss, dispatch normally. The cloned
 * test reads no location modified by the prefix and uses the same C
 * integer conversions as the existing instructions.
 */
static const char *exitTest(MirModule *m, Vec *locals, MirBlock *arm, const BranchAllocation *branch,
                            size_t target) {
    MirInst **code = (MirInst **)arm->code.data;
    bool needed[PREFIX_LIMIT] = {0};
    needed[arm->value->id] = true;
    for (size_t k = arm->code.len; k-- > 0;) {
        if (!needed[k]) continue;
        MirInst *i = code[k];
        if (i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL) {
            for (size_t j = 1; j < k; ++j)
                if (code[j]->opcode == MIR_STORE && code[j]->place.kind == MP_LOCAL &&
                    !strcmp(code[j]->place.key, i->place.key)) return NULL;
        } else if (i->opcode == MIR_BINARY) {
            if (mcShift(i->name)) return NULL;
            const MirInst *rhs = mcInput(i, 1);
            if (mcDivision(i->name) && (rhs->opcode != MIR_INT || rhs->data.integer <= 0)) return NULL;
        } else if (i->opcode != MIR_INT && i->opcode != MIR_BOOL && i->opcode != MIR_UNARY)
            return NULL;
        for (size_t j = 0; j < i->inputs.len; ++j) needed[mcInput(i, j)->id] = true;
    }
    Buf test;
    bufInit(&test, m->arena);
    bufPuts(&test, "    { /* common scalar exit */\n");
    for (size_t k = 0; k < arm->code.len; ++k) {
        if (!needed[k]) continue;
        MirInst *i = code[k];
        const char *type = mcScalarType(mirType(m, i->typeId)), *loc = NULL;
        if (!type) return NULL;
        if (i->opcode == MIR_LOAD) {
            size_t slot = mcLocalId(locals, i->place.key);
            if (slot == SIZE_MAX) return NULL;
            const Local *local = vecAt(locals, slot);
            if (local->indirect || local->guarded || local->typeId != i->typeId) return NULL;
            loc = arenaPrintf(m->arena, "x%zu", slot);
        }
        bufPrintf(&test, "        %s v%zu = ", type, i->uid);
        if (!mcExpression(&test, m, i, type, loc, NULL, NULL, NULL)) return NULL;
        bufPuts(&test, ";\n");
    }
    bufPrintf(&test, "        if (%sv%zu) goto b%zu;\n    }\n",
              branch->skip == arm->yes ? "" : "!", arm->value->uid, target);
    return bufCstr(&test);
}

/** @brief Combine equivalent skip paths bottom up, without changing MIR or root maps. */
BranchPlan *mcPlanBranches(MirModule *m, MirAnalyses *a, MirBody *fn, Vec *locals, OperandPlan *scratch,
                           const MirStorage *storage, const MirReclamation *gc,
                           const MirValidity *access, const MirControl *control, const bool *weak) {
    if (gc->multi || gc->calls || gc->views || gc->lazyRoots || !gc->points ||
        access->external || mcGcModel()) return NULL;
    BranchPlan *plans = NULL;
    MirBlock **first = NULL;
    for (size_t j = fn->blocks.len; j-- > 0;) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (!control->blocks[j].reached || control->blocks[j].stop) continue;
        MirInst **code = (MirInst **)b->code.data;
        if (b->term == MIR_BRANCH && b->scope > MIR_ROOT_REGION && b->code.len >= 3 &&
            code[0]->opcode == MIR_ALLOC) {
            mcPlanOperands(m, a, b, locals, scratch);
            BranchAllocation *p = planBranch(m, b, locals, scratch, storage, gc, access, control, weak);
            if (!p) continue;
            if (!plans) {
                plans = arenaAllocZero(m->arena, fn->blocks.len * sizeof *plans);
                first = arenaAllocZero(m->arena, fn->blocks.len * sizeof *first);
            }
            plans[j].allocation = p;
            first[j] = b;
            continue;
        }
        if (!plans || !b->yes || b->yes->id <= j || !first[b->yes->id]) continue;
        MirBlock *x = first[b->yes->id];
        if (b->term == MIR_JUMP && b->code.len == 1 && code[0]->opcode == MIR_ARENA_ENTER &&
            code[0]->data.arenaId == x->scope && b->yes == x) {
            first[j] = x;
            continue;
        }
        if (b->term != MIR_BRANCH || b->no->id <= j || !first[b->no->id] ||
            b->yes->scope != b->scope || b->no->scope != b->scope) continue;
        MirBlock *y = first[b->no->id];
        const BranchAllocation *p = plans[x->id].allocation, *q = plans[y->id].allocation;
        if ((p->skip == x->yes) != (q->skip == y->yes) || !samePrefix(m, x, y)) continue;
        const MirBlock *join = continuation(x, p, storage);
        if (!join || join != continuation(y, q, storage)) continue;
        plans[j].bypass = exitTest(m, locals, x, p, b->yes->id);
        if (!plans[j].bypass) continue;
        plans[b->yes->id].bypass = plans[b->no->id].bypass = NULL;
        if (passiveSelector(m, b, access)) first[j] = x;
    }
    return plans;
}

/** @brief Replace in-block field reads by their last exact-typed definition. */
bool mcBranchValue(Buf *out, const char **types, BranchAllocation *branch, const MirInst *i) {
    if (i->place.kind == MP_LOCAL) return i->typeId == branch->ref;
    if (i->place.kind != MP_FIELD) return false;
    size_t f = mirFieldIndex(branch->record, i->place.key);
    if (i->opcode == MIR_STORE) branch->values[f] = i->value;
    else bufPrintf(out, "    %s v%zu = v%zu; (void)v%zu;\n",
                   types[i->typeId], i->uid, branch->values[f]->uid, i->uid);
    return true;
}

/** @brief Materialize once with the original root table and regular T2 accounting. */
void mcBranchExit(Buf *out, BranchAllocation *branch, MirBlock *b, const char *term) {
    const MirInst *site = *(MirInst **)b->code.data;
    bool yes = branch->skip == b->yes;
    bufPrintf(out, "    if (%s%s) goto b%zu;\n", yes ? "" : "!", term, branch->skip->id);
    bufPuts(out, bufCstr(&branch->allocation));
    for (size_t k = 0; k < branch->record->count; ++k)
        if (branch->values[k])
            bufPrintf(out, "    v%zu->m%zu = v%zu;\n", site->uid, k, branch->values[k]->uid);
    bufPrintf(out, "    goto b%zu;\n", (yes ? b->no : b->yes)->id);
}
