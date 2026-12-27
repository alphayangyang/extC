#include "analysis_internal.h"
#include <string.h>

/** @brief Validate the reference origin and any required base against the producing
 * instruction.
 *
 * No call into the plan generator. Check local proof obligations and
 * dataflow equations against the current MIR, including missing rows.
 */
static bool originOk(const GcPlan *p, MirInst *i, const GcInstruction *r) {
    bool required = i->opcode != MIR_STORE && i->opcode != MIR_RESERVE && gcRootType(p, i->typeId);
    if (!required) return !r->origin && !r->base;
    if (r->base && i->opcode != MIR_ADDR && i->opcode != MIR_CAST && i->opcode != MIR_VIEW) return false;
    switch (r->origin) {
    case GP_SLOT: return i->opcode == MIR_ALLOC;
    case GP_STACK: return i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL && !r->base;
    case GP_GLOBAL: return i->opcode == MIR_ADDR && i->place.kind == MP_GLOBAL && !r->base;
    case GP_PROJECT: return i->opcode == MIR_ADDR && r->base && r->base == i->place.base;
    case GP_BACKING:
        return (i->opcode == MIR_VIEW || i->opcode == MIR_CAST) && i->inputs.len &&
               r->base == *(MirInst **)vecAt(&i->inputs, 0) && gcRootType(p, r->base->typeId);
    case GP_LITERAL: return i->opcode == MIR_STRING || i->opcode == MIR_NULL || i->opcode == MIR_FORMAT;
    case GP_READ: case GP_PICK: return i->opcode == MIR_LOAD && !!i->data.join == (r->origin == GP_PICK);
    case GP_RETURN: return i->opcode == MIR_CALL || i->opcode == MIR_SYNC || i->opcode == MIR_AWAIT;
    case GP_COMPOSE:
        return i->opcode == MIR_AGGREGATE || i->opcode == MIR_ENV ||
               i->opcode == MIR_VARIANT || i->opcode == MIR_PAYLOAD;
    case GP_UNKNOWN: return true; /* explicitly incomplete, never an emission license */
    default: return false;
    }
}

/** @brief Check the selected rule against the actual write, allocation or call target. */
static bool effectOk(const GcPlan *p, MirInst *i, const GcInstruction *r) {
    MirModule *m = p->analysis->moduleIR;
    GcRule op = r->effect;
    switch (i->opcode) {
    case MIR_STORE:
        if (!gcRootType(p, i->typeId)) return op == GP_SCALAR;
        if (i->value->opcode == MIR_NULL) return op == GP_DELETE;
        if (i->value->opcode == MIR_STRING) return op == GP_STATIC;
        if (mirEnum(m, i->typeId) && i->value->opcode != MIR_VARIANT) return op == GP_TAG;
        return op == GP_PUBLISH;
    case MIR_CALL:
        if (!r->call) return op == GP_NO_TARGET;
        switch (r->call->target) {
        case MIR_TARGET_NATIVE: return op == GP_DIRECT;
        case MIR_TARGET_FOREIGN: return op == GP_FOREIGN;
        case MIR_TARGET_OUTPUT: return op == GP_OUTPUT;
        case MIR_TARGET_POINTER: case MIR_TARGET_VIRTUAL: return op == GP_DISPATCH;
        case MIR_TARGET_MISSING: return op == GP_NO_TARGET;
        case MIR_TARGET_PRIMITIVE: {
            Primitive c = mirMemoryOp(m, i);
            if (c == PRIM_COPY) return op == GP_BULK;
            if (c == PRIM_PUT || c == PRIM_DROP || c == PRIM_TAKE) return op == GP_EXTERNAL;
            if (c == PRIM_WEAK_TAG || c == PRIM_WEAK_GEN || c == PRIM_WEAK_ADDR) return op == GP_WEAK;
            return op == GP_INTRINSIC;
        }
        }
        return false;
    case MIR_AWAIT: case MIR_SYNC: case MIR_QUIESCE: return op == GP_HANDOFF;
    case MIR_END: case MIR_ARENA_EXIT: return op == GP_RETIRE;
    case MIR_UNKNOWN: return op == GP_UNKNOWN;
    default: return op == GP_SKIP;
    }
}

/** @brief Verify a site's local obligations, including correspondence with its placement and
 * contracts. */
static bool siteOk(const GcPlan *p, MirAnalyses *a, const GcBodyPlan *body, MirInst *i, const GcInstruction *r) {
    bool poll = i->opcode == MIR_ALLOC || i->opcode == MIR_CALL || i->opcode == MIR_AWAIT ||
                i->opcode == MIR_SYNC || i->opcode == MIR_QUIESCE;
    if (r->poll != poll || r->sources != mirProvenance(a, i->uid) ||
        r->call != (i->opcode == MIR_CALL ? mirCallContract(a, i) : NULL) ||
        !originOk(p, i, r) || !effectOk(p, i, r)) return false;
    if (i->opcode != MIR_ALLOC) return !r->allocation;
    const MirStorage *s = body->storage;
    if (s->blocked || s->operands[i->uid].count != 1) return r->allocation == GP_NO_HOME;
    MirArenaArg actual = s->operands[i->uid].args[0];
    if (actual.ownerSlot != r->home.ownerSlot || actual.scope != r->home.scope) return false;
    if (i->data.upgrade) return r->allocation == GP_WEAK;
    bool variable = i->inputs.len && (*(MirInst **)vecAt(&i->inputs, 0))->opcode != MIR_INT;
    return r->allocation == (variable ? GP_REPEAT : GP_SLOT);
}

/** @brief Translate a reference-carrying operand to the verifier's temporary slot set. */
static MirSet operand(const GcPlan *p, size_t offset, MirInst *v) {
    if (!v || v->opcode == MIR_NULL || v->opcode == MIR_FORMAT || v->opcode == MIR_STRING ||
        !gcRootType(p, v->typeId)) return NULL;
    return mirOne(p->pool, offset + v->uid);
}

/** @brief Independently check binding identities, pinned roots and the backward liveness
 * equations. */
static bool checkBody(MirAnalyses *a, const GcPlan *p, MirBody *fn) {
    const GcBodyPlan *body = p->bodies + fn->id;
    size_t count = body->bindings.len;
    const MirField *fields = (const MirField *)body->bindings.data;
    if (body->execution != mirExecution(a, fn->id) || body->validity != mirValidity(a, fn->id) ||
        body->transfers != mirTransfers(a, fn->id)) return false;
    if (body->storage != mirStorage(a, fn->id) || body->suspension != mirSuspension(a, fn->id) ||
        count < fn->params.len) return false;
    for (size_t n = 0; n < fn->params.len; ++n) {
        MirParam *v = vecAt(&fn->params, n);
        if (fields[n].type != v->typeId || strcmp(fields[n].name, v->binding)) return false;
    }
    MirSet guarded = NULL;
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        GcBlockPlan bp = body->blocks[b->id];
        MirSet end = operand(p, count, b->value);
        if (b->yes) mirInclude(&end, body->blocks[b->yes->id].entry);
        if (b->no) mirInclude(&end, body->blocks[b->no->id].entry);
        if (end != bp.exit) return false;
        MirSet before = bp.entry;
        for (size_t j = 0; j < b->code.len; ++j) {
            MirInst *i = *(MirInst **)vecAt(&b->code, j);
            const GcInstruction *r = &p->instructions[i->uid];
            if (!siteOk(p, a, body, i, r) || before != r->roots) return false;
            MirSet uses = mirUnion(operand(p,count,i->value), operand(p,count,i->calleeValue));
            mirInclude(&uses, operand(p,count,i->place.base));
            mirInclude(&uses, operand(p,count,i->place.subscript));
            for (size_t n = 0; n < i->inputs.len; ++n)
                mirInclude(&uses, operand(p,count,*(MirInst **)vecAt(&i->inputs,n)));
            MirSet defs = mirOne(p->pool, count + i->uid);
            size_t id = gcBinding(body, i);
            if (i->declaration && (id == SIZE_MAX || fields[id].type != i->typeId)) return false;
            if (id != SIZE_MAX && gcRootType(p, fields[id].type)) {
                MirSet x = mirOne(p->pool, id);
                if (i->opcode == MIR_STORE || i->opcode == MIR_RESERVE) mirInclude(&defs, x);
                else mirInclude(&uses, x);
                if (i->opcode == MIR_ADDR || i->opcode == MIR_ACTIVE || i->opcode == MIR_END)
                    mirInclude(&guarded, x);
            }
            MirSet after = j+1 == b->code.len ? end :
                p->instructions[(*(MirInst **)vecAt(&b->code,j+1))->uid].roots;
            if (before != mirUnion(uses, mirWithout(after, defs))) return false;
            before = after;
        }
        if (before != end) return false;
    }
    return guarded == body->pinned;
}

/** @brief Reject foreign or stale plans before checking every layout, global and function. */
bool mirVerifyGcPlan(MirAnalyses *a, const GcPlan *p) {
    MirModule *m = a->moduleIR;
    if (!p || p->analysis != a || p->revision != m->revision) return false;
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirType *t = mirType(m, id);
        const MirRecord *r = mirRecord(m, id);
        GcRule recipe = p->layouts[id];
        const MirEnum *en = mirEnum(m,id);
        bool child = t->kind == MT_ARRAY && gcRootType(p,t->element);
        for (size_t k = 0; r && k < r->count; ++k) child |= gcRootType(p,r->fields[k].type);
        for (size_t k = 0; en && k < en->count; ++k)
            for (size_t j = 0; j < en->variants[k].count; ++j)
                child |= gcRootType(p,en->variants[k].payloadTypes[j]);
        if ((recipe == GP_COMPOSE || recipe == GP_TAG) && !child) return false;
        switch (recipe) {
        case GP_SCALAR:
            if (child || (r && (r->activation || r->ownsStorage || r->role != MIR_ROLE_DATA))) return false;
            if (!r && !(t->kind == MT_ENUM && en) && t->kind != MT_ARRAY &&
                t->kind != MT_VOID && t->kind != MT_NEVER && t->kind != MT_BUILTIN &&
                t->kind != MT_FUNCTION && t->kind != MT_STREAM) return false;
            break;
        case GP_SLOT: if (t->kind != MT_REF) return false; break;
        case GP_BACKING: if (!mirIsView(t)) return false; break;
        case GP_TAG: if (!en || t->kind != MT_ENUM) return false; break;
        case GP_DISPATCH: if (t->kind != MT_ANY && t->kind != MT_DYNAMIC) return false; break;
        case GP_EXTERNAL: if (!r || !r->ownsStorage) return false; break;
        case GP_HANDOFF:
            if (t->kind != MT_COROUTINE && !(r && (r->activation || r->role != MIR_ROLE_DATA))) return false;
            break;
        case GP_COMPOSE:
            if (t->kind != MT_ARRAY && (!r || r->ownsStorage || r->activation || r->role != MIR_ROLE_DATA))
                return false;
            break;
        case GP_NO_TYPE: break;
        default: return false;
        }
    }
    for (size_t n = 0; n < m->globals.len; ++n) {
        MirGlobal *g = vecAt(&m->globals, n);
        if (p->globals[n] != (!gcRootType(p,g->typeId) ? GP_SCALAR :
                             g->writable ? GP_GLOBAL : GP_STATIC)) return false;
    }
    for (size_t j = 0; j < m->bodies.len; ++j)
        if (!checkBody(a, p, vecAt(&m->bodies,j))) return false;
    return true;
}
