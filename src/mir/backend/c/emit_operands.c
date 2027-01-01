#include "emit_internal.h"

/* Avoid a stack slot per instruction at -O0, particularly on recursive
 * paths. Only fuse a single-use scalar tree with at most one call. No
 * address, write, check, cleanup or ordered pair of calls can move. */
/** @brief Build an inline scalar term while preserving evaluation order. */
const char *mcScalarTerm(MirModule *m, MirBlock *b, size_t codeLen, Vec *locals, const MirStorage *storage,
                         const MirCallSite *spareCall, bool parameter) {
    enum { MAX_TREE = 32 };
    if (b->term == MIR_TRAP || !b->value || codeLen > MAX_TREE) return NULL;
    const char *terms[MAX_TREE] = {0};
    bool used[MAX_TREE] = {0}, called = false;
    used[b->value->id] = true;
    for (size_t k = codeLen; k-- > 0;) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        /* An omitted Arena may still contain a group wait. Never fold a
         * branch across it, even when the scope exit is in another block. */
        if (mirScopeDrain(i)) return NULL;
        if (!used[k] || !mcScalarType(mirType(m, i->typeId))) return NULL;
        if (i->opcode == MIR_CALL) {
            /* Emit the cache operand before the caller releases the spare. */
            const MirCallSite *call = mirCallSite(m, i);
            if (called || call == spareCall || mirProviderCall(i) || call->partition || call->output ||
                storage->targets[i->uid] != SIZE_MAX) return NULL;
            called = true;
        } else if (i->opcode == MIR_LOAD) {
            if (i->place.kind != MP_LOCAL) return NULL;
        } else if (i->opcode != MIR_INT && i->opcode != MIR_BOOL && i->opcode != MIR_BINARY &&
                   !mirNominalCast(m, i))
            return NULL;
        for (size_t j = 0; j < i->inputs.len; j++) {
            size_t id = mcInput(i, j)->id;
            if (used[id]) return NULL;
            used[id] = true;
        }
    }
    for (size_t k = 0; k < codeLen; k++) {
        if (!used[k]) continue;
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        if (mirNominalCast(m, i)) {
            terms[k] = terms[mcInput(i, 0)->id];
            continue;
        }
        const char *type = mcScalarType(mirType(m, i->typeId));
        const char *loc = NULL;
        if (i->opcode == MIR_LOAD) {
            size_t slot = mcSlot(locals, i);
            if (slot == SIZE_MAX || ((Local *)vecAt(locals, slot))->typeId != i->typeId) return NULL;
            loc = parameter && k == 0 ? arenaPrintf(m->arena, "v%zu", i->uid) :
                                      arenaPrintf(m->arena, "x%zu", slot);
        }
        Buf value;
        bufInit(&value, m->arena);
        if (!mcExpression(&value, m, i, type, loc, NULL, terms, NULL)) return NULL;
        /* The local's exact scalar type was checked above. A branch
         * consumes truth directly, with no result conversion to preserve. */
        if (mcReadable && i->opcode == MIR_LOAD && !mcFloatType(mirType(m, i->typeId)))
            terms[k] = loc;
        else if (mcReadable && b->term == MIR_BRANCH && i == b->value &&
                 i->opcode == MIR_BINARY && !strcmp(type, "bool"))
            terms[k] = bufCstr(&value);
        else terms[k] = arenaPrintf(m->arena, "((%s)(%s))", type, bufCstr(&value));
    }
    return terms[b->value->id];
}

/** @brief Emit a view with the storage and generation selected for its base. */
bool mcViewValue(Buf *out, MirModule *m, const char **types, MirInst *i,
                      MirOrigins *o, const char *path, bool checked, bool tracked, Vec *locals, const MirReclamation *gc,
                      MirCheckProof proven) {
    const char *type = types[i->typeId];
    if (!type) return false;
    const MirType *src = mirType(m, mcInput(i, 0)->typeId);
    size_t base = mcInput(i, 0)->uid;
    const char *len = i->data.singleton ? "1LL" : src->kind == MT_REF ?
        arenaPrintf(m->arena, "%lldLL", (long long)mirType(m, src->element)->length) :
        arenaPrintf(m->arena, "v%zu.len", base);
    const char *lo = arenaPrintf(m->arena, "v%zu", mcInput(i, 1)->uid);
    const char *hi = i->inputs.len == 3 ? arenaPrintf(m->arena, "v%zu", mcInput(i, 2)->uid) : len;
    if (checked && !(proven & MIR_PROVEN_BOUNDS)) {
        bufPrintf(out, "    if (%s < 0 || %s < %s", lo, hi, lo);
        if (i->inputs.len == 3) bufPrintf(out, " || %s > %s", hi, len);
        if (m->freestanding) mcEmitTrap(out, path, mirLine(o, i->uid), "slice out of range");
        else {
            bufPuts(out, ") { trap_begin(");
            mirCString(out, path);
            bufPrintf(out, ", %d); fprintf(stderr, \"slice %%lld..%%lld is out of range (length %%lld)\", "
                      "(long long)%s, (long long)%s, (long long)%s); trap_end(); }\n", mirLine(o, i->uid), lo, hi, len);
        }
    }
    const char *item = mirType(m, i->typeId)->kind == MT_BYTES ? "uint8_t" :
                       types[mirType(m, i->typeId)->element];
    const char *data = i->data.singleton ? arenaPrintf(m->arena, "v%zu", base) :
                       arenaPrintf(m->arena, "v%zu%sdata", base, src->kind == MT_REF ? "->" : ".");
    /* No pointer arithmetic on a null empty view. */
    bufPrintf(out, "    %s v%zu = {", type, i->uid);
    bufPrintf(out, "(%s *)", item);
    bufPrintf(out, "(%s ? %s + %s : %s), (int64_t)%s - %s", lo, data, lo, data, hi, lo);
    if (gc->ops && gc->owners[i->uid]) {
        const MirInst *owner = gc->owners[i->uid];
        bufPrintf(out, ", .gc_base = v%zu%s", owner->uid,
                  mirIsView(mirType(m, owner->typeId)) ? ".gc_base" : "");
    }
    if (mirIsView(src) && mirSlotPayload(m, src->element))
        bufPrintf(out, ", .owner = v%zu.owner, .cells = v%zu.cells ? v%zu.cells + %s : NULL,"
                       " .active = v%zu.active ? v%zu.active + %s : NULL", base, base, base, lo, base, base, lo);
    if (mirIsView(src) && (mirManagedElement(m, src->element) || (gc->jointSlots && gc->jointSlots[src->element])))
        bufPrintf(out, ", .slots = v%zu.slots", base);
    if (tracked && src->kind == MT_REF && mcInput(i, 0)->opcode == MIR_ADDR &&
        mcInput(i, 0)->place.kind == MP_LOCAL) {
        MirInst *addr = mcInput(i, 0);
        size_t slot = mcSlot(locals, addr);
        if (slot == SIZE_MAX) return false;
        bufPrintf(out, ", .epoch = &epoch%zu, .stamp = epoch%zu", slot, slot);
    }
    if (tracked && src->kind == MT_REF && mcInput(i, 0)->opcode == MIR_ADDR &&
        mcInput(i, 0)->place.kind == MP_FIELD) {
        MirPlace field = mcInput(i, 0)->place;
        const MirType *ptr = mirType(m, field.base->typeId);
        const MirRecord *record = ptr->kind == MT_REF ? mirRecord(m, ptr->element) : NULL;
        size_t k = mirFieldIndex(record, field.key);
        if (k != SIZE_MAX && record->checkedArrays && record->checkedArrays[k])
            bufPrintf(out, ", .epoch = (uint64_t *)&v%zu->generation%zu, .stamp = v%zu->generation%zu",
                      field.base->uid, k, field.base->uid, k);
    }
    if (tracked && mirIsView(src)) bufPrintf(out, ", .epoch = v%zu.epoch, .stamp = v%zu.stamp", base, base);
    bufPrintf(out, "}; (void)v%zu;\n", i->uid);
    return true;
}

/* Start at a fixed array access, never at an arbitrary field address.
 * Views may also need the original receiver to capture its generation.
 * Each accepted step names storage, not a load through a ref or slice.
 * Keep index temporaries and their checks at the original instructions. */
/** @brief Trace an array projection back to its stable receiver. */
static void planArrayBase(MirModule *m, const MirInst *base, size_t stable, OperandPlan *plan) {
    if (base->opcode != MIR_ADDR || mirType(m, mirType(m, base->typeId)->element)->kind != MT_ARRAY)
        return;
    const MirInst *root = base;
    for (;;) {
        if (root->opcode != MIR_ADDR || root->id < stable || plan[root->id].uses != 1) return;
        if (root->place.kind == MP_LOCAL || root->place.kind == MP_GLOBAL) break;
        const MirInst *parent = root->place.base;
        if (!parent || parent->opcode != MIR_ADDR) return;
        MirTypeId owner = mirType(m, parent->typeId)->element;
        if (root->place.kind == MP_FIELD) {
            if (!mirRecord(m, owner)) return;
        } else if (root->place.kind != MP_INDEX || mirType(m, owner)->kind != MT_ARRAY) return;
        if (plan[parent->id].direct) break;
        root = parent;
    }
    for (const MirInst *p = base; ; p = p->place.base) {
        plan[p->id].direct = true;
        if (p == root) break;
    }
}

/** @brief Avoid a second stack buffer and a large read-only initializer.
 * Only fixed-width integers have the required byte representation here.
 * Leave small initializers, other types and bare targets to the C compiler. */
static bool zeroBuffer(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (m->freestanding || !t || t->kind != MT_ARRAY || t->nominal) return false;
    const MirType *item = mirType(m, t->element);
    return mcIntegerType(item) && !item->nominal && mirPackedWidth(m, id) >= 512 &&
           !mirValueObligations(m, id).effective && mirZeroArray(m, id);
}

/** @brief Plan pointer temporaries only for single-use loads stable until the call.
 * Any other argument with reachable storage may alias the source during the
 * call. Keep the original load as a snapshot in that case. */
void mcPlanOperands(MirModule *m, MirAnalyses *a, MirBlock *b, Vec *locals, OperandPlan *plan) {
    memset(plan, 0, b->code.len * sizeof *plan);
    if (b->value) plan[b->value->id].uses++;
    for (size_t k = 0; k < b->code.len; k++) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        MirInst *refs[] = {i->value, i->calleeValue, i->place.base, i->place.subscript};
        for (size_t j = 0; j < sizeof refs / sizeof *refs; j++)
            if (refs[j]) plan[refs[j]->id].uses++;
        for (size_t j = 0; j < i->inputs.len; j++) plan[mcInput(i, j)->id].uses++;
    }
    size_t stable = 0;
    for (size_t k = 0; k < b->code.len; k++) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        if (i->opcode == MIR_ADDR) {
            if (i->place.kind == MP_LOCAL) {
                size_t n = mcSlot(locals, i);
                plan[k].constant = n != SIZE_MAX && ((Local *)vecAt(locals, n))->indirect;
            } else if (i->place.base) plan[k].constant = plan[i->place.base->id].constant;
        }
        if (i->opcode == MIR_STORE && i->place.kind == MP_FIELD && i->place.base &&
            i->place.base->opcode == MIR_ADDR && plan[i->place.base->id].uses == 1)
            plan[i->place.base->id].fieldWrite = true;
        if (i->opcode == MIR_STORE && i->declaration && !i->isRef && !i->data.join &&
            i->place.kind == MP_LOCAL && i->value->opcode == MIR_AGGREGATE &&
            !i->value->inputs.len && i->value->id + 1 == k && plan[i->value->id].uses == 1 &&
            i->value->typeId == i->typeId && zeroBuffer(m, i->typeId))
            plan[i->value->id].zeroLocal = true;
        if (i->place.kind == MP_INDEX && !mirReclamation(a)->jointTypes)
            planArrayBase(m, i->place.base, stable, plan);
        if (i->opcode == MIR_CALL && mirCallee(m, i) < m->bodies.len) {
            const MirAbiLayout *layout = mirAbiLayout(a, mirCallSite(m, i)->declId);
            plan[k].callee = layout;
            if (!i->calleeValue && !mirForeign(m, i))
                plan[k].arrayCall = mcInlineArray(m, a, vecAt(&m->bodies, mirCallee(m, i)));
            bool safe = !mirCallSite(m, i)->group && !mirCallSite(m, i)->partition && layout->indirectRead && layout->paramCount == i->inputs.len;
            for (size_t j = 0; safe && j < i->inputs.len; j++)
                safe = mirShape(m, mcInput(i, j)->typeId) == MIR_PLAIN;
            /* A borrowed payload address would hide its owner from
             * the caller's root table while the callee can collect. */
            const MirGcOp *ops = mirReclamation(a)->ops;
            if ((ops && ops[i->uid] == MIR_GC_SAVE) || mirReclamation(a)->jointTypes) safe = false;
            for (size_t j = 0; safe && j < i->inputs.len; j++) {
                MirInst *arg = mcInput(i, j);
                if (mirAbiIndirect(layout, j) && arg->opcode == MIR_LOAD &&
                    arg->id >= stable && plan[arg->id].uses == 1)
                    plan[arg->id].borrow = true;
            }
        }
        if (i->opcode == MIR_STORE || i->opcode == MIR_CALL || mirScopeExit(i))
            stable = k + 1;
    }
}
