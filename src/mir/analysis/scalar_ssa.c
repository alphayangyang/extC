#include "analysis.h"

/* A binding can be promoted even with multiple stores, provided each load
 * has a reaching definition in its own block. Otherwise keep its slot for
 * incoming values and still forward within a block. The one explicit
 * inter-block case is a verified continuation argument (verifyJoins). */
typedef struct ScalarSlot ScalarSlot;
struct ScalarSlot {
    MirTypeId type;
    size_t join;
    MirBlock *block;
    MirInst *last;
    bool blocked, incoming;
};

typedef struct {
    Arena *arena;
    ScalarSlot *byId;
} Slots;

/** @brief Exclude protocols, conversions, floating point and all references. */
static bool scalar(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    return t && t->kind == MT_BUILTIN && !t->nominal &&
           (mirIntegerOperand(t) || !strcmp(t->name, "bool"));
}

/** @brief One address, resource lifetime event or heterogeneous write anywhere
 * in the function disqualifies the whole binding, including earlier reads. */
static void observe(MirModule *m, Slots *slots, MirBlock *b, MirInst *i) {
    if (i->opcode == MIR_ACTIVE || i->opcode == MIR_END) {
        if (i->localId) slots->byId[i->localId].blocked = true;
        return;
    }
    if (!i->localId || i->place.kind != MP_LOCAL) return;
    ScalarSlot *s = &slots->byId[i->localId];
    if (s->blocked) return;
    if ((i->opcode != MIR_STORE && i->opcode != MIR_LOAD) || i->isRef ||
        (!s->type && !scalar(m, i->typeId)) ||
        (s->type && (i->typeId != s->type || i->data.join != s->join)) ||
        (i->opcode == MIR_STORE && (i->value->typeId != i->typeId ||
         (i->data.join && i->data.join == b->id) || !mirAssignable(m, i->typeId, i->value)))) {
        s->blocked = true;
        return;
    }
    s->type = i->typeId;
    s->join = i->data.join;
    if (s->block != b && i->opcode == MIR_LOAD) s->incoming = true;
    s->block = b;
}

/** @brief Bypass a load only at a scalar operation. Consumers using an address,
 * ABI decision, check or other instruction-specific fact keep their own value. */
bool mirScalarConsumer(const MirInst *i) {
    return (mirOperation(i->opcode) == MIR_COMPUTE || i->opcode == MIR_CAST) &&
           i->inputs.len <= 2;
}

/** @brief Keep an independently named value for opaque consumers. */
static void materialize(MirScalarStep *row, const MirInst *v) {
    if (v && row[v->id].action == MIR_SSA_FORWARD) row[v->id].action = MIR_SSA_COPY;
}

/** @brief Reuse the reaching value only until the next direct write. The
 * producer stays at its original position even when the store is dead. */
static void planBlock(Slots *slots, MirBody *fn, MirBlock *b, MirScalarStep **out) {
    MirScalarStep *row = NULL;
    for (size_t k = 0; k < b->code.len; k++) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        if (i->localId && i->place.kind == MP_LOCAL) {
            ScalarSlot *s = &slots->byId[i->localId];
            if (!s->blocked) {
                MirScalarStep step = {0};
                if (s->join) {
                    if (i->opcode == MIR_STORE) {
                        MirBlock *to = *(MirBlock **)vecAt(&fn->blocks, s->join);
                        step = (MirScalarStep){MIR_SSA_ARGUMENT, *(MirInst **)to->code.data};
                    } else step.action = MIR_SSA_PARAMETER;
                } else if (i->opcode == MIR_STORE) {
                    if (!s->incoming) step.action = MIR_SSA_ERASE_STORE;
                    s->last = i->value;
                    if (row && row[s->last->id].action == MIR_SSA_FORWARD)
                        s->last = row[s->last->id].value;
                } else if (s->block == b && s->last) {
                    step = (MirScalarStep){MIR_SSA_FORWARD, s->last};
                } else s->last = i;
                s->block = b;
                if (step.action != MIR_SSA_KEEP) {
                    if (!row) row = arenaAllocZero(slots->arena, b->code.len * sizeof *row);
                    row[k] = step;
                }
            }
        }
        if (!row) continue;
        if (row[k].action == MIR_SSA_KEEP) materialize(row, i->value);
        materialize(row, i->calleeValue);
        materialize(row, i->place.base);
        materialize(row, i->place.subscript);
        if (!mirScalarConsumer(i))
            for (size_t j = 0; j < i->inputs.len; j++)
                materialize(row, i->inputs.data[j]);
    }
    *out = row;
}

/** @brief Build the plan in function-local scratch space only. */
MirScalarStep **mirScalarSSA(Arena *arena, MirModule *m, MirBody *fn) {
    if (!fn->localCount) return NULL;
    size_t count = (size_t)fn->localCount + 1;
    if (count > SIZE_MAX / sizeof(ScalarSlot)) return NULL;
    Slots slots = {arena, arenaAllocZero(arena, count * sizeof(ScalarSlot))};
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        ScalarSlot *s = &slots.byId[j + 1];
        s->type = p->typeId;
        s->blocked = !scalar(m, p->typeId);
        s->incoming = true;
    }
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++)
            observe(m, &slots, b, *(MirInst **)vecAt(&b->code, k));
    }
    MirScalarStep **rows = arenaAlloc(arena, fn->blocks.len * sizeof *rows);
    for (size_t j = 0; j < fn->blocks.len; j++)
        planBlock(&slots, fn, *(MirBlock **)vecAt(&fn->blocks, j), &rows[j]);
    return rows;
}
