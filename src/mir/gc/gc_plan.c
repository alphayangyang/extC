#include "analysis_internal.h"
#include <string.h>

/** @brief Classify values by storage and propagate reference-bearing layouts to a fixed point.
 *
 * Propagate special storage inside plain aggregates as well. Nominal
 * identities may precede their fields, so type id order is insufficient.
 */
static void layouts(GcPlan *p, MirModule *m) {
    p->layouts = arenaAllocZero(m->arena, m->types.len * sizeof *p->layouts);
    for (size_t id = 1; id < m->types.len; ++id) p->layouts[id] = GP_SCALAR;
    bool changed;
    do {
        changed = false;
        for (size_t id = 1; id < m->types.len; ++id) {
            if (p->layouts[id] != GP_SCALAR) continue;
            const MirType *t = mirType(m,id);
            GcRule op = GP_SCALAR;
            switch (t->kind) {
            case MT_VOID: case MT_NEVER: case MT_BUILTIN: case MT_FUNCTION: break;
            case MT_REF: op = GP_SLOT; break;
            case MT_BYTES: case MT_VIEW: op = GP_BACKING; break;
            case MT_ENUM: {
                const MirEnum *e = mirEnum(m,id);
                if (!e) op = GP_NO_TYPE;
                for (size_t k = 0; e && k < e->count; ++k)
                    for (size_t j = 0; j < e->variants[k].count; ++j)
                        if (gcRootType(p,e->variants[k].payloadTypes[j])) op = GP_TAG;
                break;
            }
            case MT_DYNAMIC: case MT_ANY: op = GP_DISPATCH; break;
            case MT_COROUTINE: op = GP_HANDOFF; break;
            case MT_RECORD: {
                const MirRecord *r = mirRecord(m,id);
                if (!r) op = GP_NO_TYPE;
                else if (r->activation || r->role != PROVIDER_DATA) op = GP_HANDOFF;
                else if (r->ownsStorage) op = GP_EXTERNAL;
                else for (size_t n = 0; n < r->count; ++n)
                    if (gcRootType(p,r->fields[n].type)) op = GP_COMPOSE;
                break;
            }
            case MT_ARRAY: if (gcRootType(p,t->element)) op = GP_COMPOSE; break;
            default: op = GP_NO_TYPE; break;
            }
            p->layouts[id] = op;
            changed |= op != GP_SCALAR;
        }
    } while (changed);
}

/** @brief A sum is scalar only if every alternative, including nested payloads, is scalar. */
const bool *mirGcScalarSums(MirModule *m) {
    GcPlan view = {0};
    layouts(&view, m);
    bool *plain = arenaAllocZero(m->arena, m->types.len * sizeof *plain);
    for (size_t n = 1; n < m->types.len; n++)
        plain[n] = mirEnum(m, n) && !gcRootType(&view, n) &&
                   !(mirValueObligations(m, n).effective & MIR_VALUE_RESOURCE);
    return plain;
}

/** @brief Return the slot index for a local place or lifetime instruction, or SIZE_MAX when
 * there is no binding. */
size_t gcBinding(const GcBodyPlan *p, const MirInst *i) {
    const char *name = i->place.kind == MP_LOCAL ? i->place.key :
                       i->opcode == MIR_ACTIVE || i->opcode == MIR_END ? i->name : NULL;
    const MirField *fields = (const MirField *)p->bindings.data;
    for (size_t k = 0; name && k < p->bindings.len; ++k)
        if (!strcmp(fields[k].name, name)) return k;
    return SIZE_MAX;
}

/** @brief Classify how a reference-bearing result is obtained and record its base when
 * required. */
static GcRule origin(GcPlan *p, MirInst *i, GcInstruction *row) {
    if (i->opcode == MIR_STORE || i->opcode == MIR_RESERVE || !gcRootType(p, i->typeId)) return GP_SKIP;
    if (mirOperation(i->opcode) == MIR_CONSTRUCT) return GP_COMPOSE;
    switch (i->opcode) {
    case MIR_NULL: case MIR_STRING: return GP_LITERAL;
    case MIR_ALLOC: return GP_SLOT;
    case MIR_ADDR:
        if (i->place.kind == MP_LOCAL) return GP_STACK;
        if (i->place.kind == MP_GLOBAL) return GP_GLOBAL;
        row->base = i->place.base;
        return row->base ? GP_PROJECT : GP_UNKNOWN;
    case MIR_VIEW: case MIR_CAST:
        if (!i->inputs.len) return GP_UNKNOWN;
        row->base = i->inputs.data[0];
        return gcRootType(p, row->base->typeId) ? GP_BACKING : GP_UNKNOWN;
    case MIR_LOAD:
        return i->data.join ? GP_PICK : GP_READ;
    case MIR_CALL: return GP_RETURN;
    case MIR_PAYLOAD: return GP_COMPOSE;
    default: return GP_UNKNOWN;
    }
}

/** @brief Choose the GC rule implied by a call's checked dispatch and boundary contract. */
static GcRule callEffect(MirModule *m, const MirInst *i, const MirCallContract *c) {
    if (!c) return GP_NO_TARGET;
    switch (c->target) {
    case MIR_TARGET_NATIVE: return GP_DIRECT;
    case MIR_TARGET_OUTPUT: return GP_OUTPUT;
    case MIR_TARGET_FOREIGN: return GP_FOREIGN;
    case MIR_TARGET_POINTER: case MIR_TARGET_VIRTUAL: return GP_DISPATCH;
    case MIR_TARGET_PRIMITIVE:
        if (mirProviderCall(i)) return GP_HANDOFF;
        switch (mirMemoryOp(m, i)) {
        case PRIM_COPY: return GP_BULK;
        case PRIM_PUT: case PRIM_DROP: case PRIM_TAKE: return GP_EXTERNAL;
        case PRIM_WEAK_ADDR: case PRIM_WEAK_GEN: case PRIM_WEAK_TAG: return GP_WEAK;
        default: return GP_INTRINSIC;
        }
    default: return GP_NO_TARGET;
    }
}

/** @brief Assign the origin, effect and allocation home of one instruction in the plan. */
static void classify(GcPlan *p, GcBodyPlan *body, MirInst *i) {
    MirAnalyses *a = p->analysis;
    MirModule *m = a->moduleIR;
    GcInstruction *r = &p->instructions[i->uid];
    r->sources = mirProvenance(a, i->uid);
    r->origin = origin(p, i, r);
    switch (i->opcode) {
    case MIR_ALLOC: {
        r->poll = true;
        const MirStorage *s = body->storage;
        if (s->blocked || s->operands[i->uid].count != 1) {
            r->allocation = GP_NO_HOME;
            break;
        }
        r->home = s->operands[i->uid].args[0];
        r->allocation = i->data.upgrade ? GP_WEAK : GP_SLOT;
        if (i->inputs.len && !i->data.upgrade) {
            MirInst *n = i->inputs.data[0];
            if (n->opcode != MIR_INT) r->allocation = GP_REPEAT;
        }
        break;
    }
    case MIR_STORE:
        if (!gcRootType(p, i->typeId)) r->effect = GP_SCALAR;
        else if (i->value->opcode == MIR_NULL) r->effect = GP_DELETE;
        else if (i->value->opcode == MIR_STRING) r->effect = GP_STATIC;
        else if (mirEnum(m, i->typeId) && i->value->opcode != MIR_VARIANT) r->effect = GP_TAG;
        else r->effect = GP_PUBLISH;
        break;
    case MIR_CALL:
        r->poll = true;
        r->call = mirCallContract(a, i);
        r->effect = callEffect(m, i, r->call);
        break;
    case MIR_SCOPE_EVENT:
        if (mirScopeDrain(i)) {
            r->poll = true;
            r->effect = GP_HANDOFF;
        } else if (mirScopeExit(i)) r->effect = GP_RETIRE;
        break;
    case MIR_END:
        r->effect = GP_RETIRE;
        break;
    case MIR_GAP: r->effect = GP_UNKNOWN; break;
    default: break;
    }
}

/** @brief Add a reference-carrying temporary to the current live set when it has a plan slot. */
static void useTemp(GcPlan *p, GcBodyPlan *body, MirSet *live, MirInst *v) {
    if (v && gcRootType(p, v->typeId) &&
        v->opcode != MIR_NULL && v->opcode != MIR_STRING)
        mirInclude(live, mirOne(p->pool, body->bindings.len + v->uid));
}

/** @brief Traverse pinned, entry, exit and temporary sets in canonical order.
 * The current verifier independently checks all of these equations. */
static void rootRows(GcPlan *p, MirBody *fn, MirSet *sets, bool restore) {
    GcBodyPlan *body = &p->bodies[fn->id];
    if (restore) body->pinned = *sets++;
    else *sets++ = body->pinned;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        GcBlockPlan *bp = &body->blocks[j];
        if (restore) {
            bp->entry = *sets++;
            bp->exit = *sets++;
        } else {
            *sets++ = bp->entry;
            *sets++ = bp->exit;
        }
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (restore) p->instructions[i->uid].roots = *sets++;
            else *sets++ = p->instructions[i->uid].roots;
        }
    }
}

/** @brief Compute root sets at collection sites, accounting for pinned locals and block-local
 * values.
 *
 * Backward liveness over resolved names and block-local temporaries.
 * Exposed bindings and active resources additionally use guarded positions.
 * At a safepoint a call's result is not live yet, but every argument is.
 */
static void solve(GcPlan *p, MirBody *fn) {
    GcBodyPlan *body = &p->bodies[fn->id];
    MirModule *m = p->analysis->moduleIR;
    vecInit(&body->bindings, m->arena, sizeof(MirField));
    body->blocks = arenaAllocZero(m->arena, fn->blocks.len * sizeof *body->blocks);
    body->storage = mirStorage(p->analysis, fn->id);
    body->execution = mirExecution(p->analysis, fn->id);
    body->transfers = mirTransfers(p->analysis, fn->id);
    body->validity = mirValidity(p->analysis, fn->id);
    body->suspension = mirSuspension(p->analysis, fn->id);
    for (size_t k = 0; k < fn->params.len; ++k) {
        MirParam *arg = vecAt(&fn->params, k);
        *(MirField *)vecPush(&body->bindings) = (MirField){arg->binding, arg->typeId};
    }
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->declaration && gcBinding(body, i) == SIZE_MAX)
                *(MirField *)vecPush(&body->bindings) = (MirField){i->place.key, i->typeId};
            classify(p, body, i);
        }
    }
    /* Keep all placement, call and transfer facts from today's analyses.
     * Only liveness depends solely on the local CFG and traceability. */
    Buf signature;
    MirSet *entries = NULL;
    size_t count = 0;
    if (p->analysis->reuse) {
        bufInit(&signature, m->arena);
        for (size_t k = 0; k < body->bindings.len; ++k)
            bufPutc(&signature, gcRootType(p, ((MirField *)vecAt(&body->bindings, k))->type));
        count = 1 + fn->blocks.len * 2;
        for (size_t j = 0; j < fn->blocks.len; ++j) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
            count += b->code.len;
            for (size_t k = 0; k < b->code.len; ++k)
                bufPutc(&signature, gcRootType(p, (*(MirInst **)vecAt(&b->code, k))->typeId));
        }
        entries = arenaAlloc(m->arena, count * sizeof *entries);
        if (mirReplayRoots(p->analysis, fn, true, p->pool, body->bindings.len,
                           &signature, entries, count)) {
            rootRows(p, fn, entries, true);
            return;
        }
    }
    bool changed;
    do {
        changed = false;
        for (size_t j = fn->blocks.len; j; --j) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j - 1);
            GcBlockPlan *bp = &body->blocks[b->id];
            MirSet live = mirUnion(b->yes ? body->blocks[b->yes->id].entry : NULL,
                                   b->no ? body->blocks[b->no->id].entry : NULL);
            useTemp(p, body, &live, b->value);
            bp->exit = live;
            for (size_t k = b->code.len; k; --k) {
                MirInst *i = *(MirInst **)vecAt(&b->code, k - 1);
                size_t temp = body->bindings.len + i->uid;
                if (mirHas(live, temp)) live = mirWithout(live, mirOne(p->pool, temp));
                size_t n = gcBinding(body, i);
                if (n != SIZE_MAX && gcRootType(p, ((MirField *)vecAt(&body->bindings, n))->type)) {
                    MirSet slot = mirOne(p->pool, n);
                    if (i->opcode == MIR_STORE || i->opcode == MIR_RESERVE) live = mirWithout(live, slot);
                    else mirInclude(&live, slot);
                    if (i->opcode == MIR_ADDR || i->opcode == MIR_ACTIVE || i->opcode == MIR_END)
                        mirInclude(&body->pinned, slot);
                }
                useTemp(p, body, &live, i->value);
                useTemp(p, body, &live, i->place.base);
                useTemp(p, body, &live, i->place.subscript);
                useTemp(p, body, &live, i->calleeValue);
                for (size_t u = 0; u < i->inputs.len; ++u)
                    useTemp(p, body, &live, i->inputs.data[u]);
                p->instructions[i->uid].roots = live;
            }
            changed |= mirInclude(&bp->entry, live);
        }
    } while (changed);
    if (entries) {
        rootRows(p, fn, entries, false);
        mirRecordRoots(p->analysis, fn, true, body->bindings.len, &signature, entries, count);
    }
}

/** @brief Build a GC plan tied to the analysis instance and the module's current revision. */
GcPlan *mirGcPlan(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    GcPlan *p = arenaAllocZero(m->arena, sizeof *p);
    p->analysis = a;
    p->revision = m->revision;
    p->pool = mirSetPool(m->arena);
    p->bodies = arenaAllocZero(m->arena, m->bodies.len * sizeof *p->bodies);
    p->instructions = arenaAllocZero(m->arena, m->instructionCount * sizeof *p->instructions);
    layouts(p, m);
    p->globals = arenaAllocZero(m->arena, m->globals.len * sizeof *p->globals);
    for (size_t g = 0; g < m->globals.len; ++g) {
        MirGlobal *v = vecAt(&m->globals, g);
        p->globals[g] = !gcRootType(p, v->typeId) ? GP_SCALAR : v->writable ? GP_GLOBAL : GP_STATIC;
    }
    for (size_t j = 0; j < m->bodies.len; ++j) solve(p, vecAt(&m->bodies, j));
    return p;
}
