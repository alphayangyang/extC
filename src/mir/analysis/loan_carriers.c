/* A user record lends two things: its own slot and the storage described
 * by its view. A private field or an exclusive type alone proves neither
 * the origin of the latter nor the stability of the descriptor. */
#include "analysis_internal.h"
#include <string.h>

/** @brief A transparent loan has one view of independent elements, and
 * optional inert metadata. No implicit protocol runs on the way in or out. */
static const MirField *viewField(MirModule *m, MirTypeId id) {
    const MirRecord *r = mirRecord(m, id);
    if (!r || r->role != PROVIDER_DATA || r->ownsStorage || r->closureEnv ||
        r->leaseCount || r->activation ||
        (mirValueObligations(m, id).effective & ~MIR_VALUE_EXCLUSIVE)) return NULL;
    const MirField *field = NULL;
    for (size_t k = 0; k < r->count; k++) {
        const MirField *f = &r->fields[k];
        const MirType *t = mirType(m, f->type);
        if (mirPublishable(m, f->type)) continue;
        if (field || !mirIsView(t) || !mirPublishable(m, t->element)) return NULL;
        field = f;
    }
    return field;
}

/** @brief Inspect all callees sharing a slot address. A write to an
 * element or scalar metadata is fine. A replacement of the enclosing
 * object or any descriptor could change which storage the worker uses.
 * A scalar return type alone is insufficient to establish this property. */
static bool stableCall(MirAnalyses *a, const MirInst *call) {
    MirModule *m = a->moduleIR;
    MirBodyId id = mirCallee(m, call);
    if (id >= m->bodies.len) return false;
    Vec pending;
    vecInit(&pending, m->arena, sizeof(MirBodyId));
    const MirFacts *start = mirFacts(a, id);
    if (!start || start->limit) return false;
    MirSetPool *pool = start->pool;
    MirSet seen = mirOne(pool, id);
    *(MirBodyId *)vecPush(&pending) = id;
    for (size_t j = 0; j < pending.len; j++) {
        id = *(MirBodyId *)vecAt(&pending, j);
        MirBody *fn = vecAt(&m->bodies, id);
        const MirDecl *d = fn->decl;
        const MirFacts *f = mirFacts(a, id);
        if (f->limit || f->effects.retained || f->effects.unknown ||
            d->abi != MIR_ABI_NATIVE || d->unchecked || d->closure || d->yieldType ||
            d->resumes || d->invalidatedField || d->resourceHook || fn->groups.len ||
            (mirType(m, d->returnType)->kind != MT_VOID && !mirPublishable(m, d->returnType)))
            return false;
        for (size_t n = 0; n < fn->blocks.len; n++) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, n);
            for (size_t k = 0; k < b->code.len; k++) {
                const MirInst *i = *(MirInst **)vecAt(&b->code, k);
                if (i->opcode == MIR_STORE && i->place.kind != MP_LOCAL &&
                    !mirPublishable(m, i->typeId)) return false;
                if (i->opcode == MIR_CAST && (i->inputs.len != 1 ||
                    mirType(m, i->inputs.data[0]->typeId)->kind != MT_BUILTIN ||
                    mirType(m, i->typeId)->kind != MT_BUILTIN)) return false;
                if (i->opcode != MIR_CALL) continue;
                MirBodyId next = mirCallee(m, i);
                if (next >= m->bodies.len) return false;
                if (mirInclude(&seen, mirOne(pool, next)))
                    *(MirBodyId *)vecPush(&pending) = next;
            }
        }
    }
    return true;
}

/** @brief Use the address site's identity, including interior addresses
 * and local reference aliases. Do not rely on the spelling of a parameter. */
static bool refers(MirAnalyses *a, const MirInst *v, size_t slot) {
    const MirProvenance *p = v ? mirProvenance(a, v->uid) : NULL;
    return p && mirHas(p->sources, slot);
}

/** @brief A holder address may be projected, locally aliased or lent
 * to a proven helper. It must not escape via another aggregate, a mutable
 * reference slot, a closure or a returned address. */
static const MirInst *initializer(MirAnalyses *a, MirBody *fn, const MirInst *base, size_t slot) {
    MirModule *m = a->moduleIR;
    const MirInst *value = NULL;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (refers(a, b->value, slot)) return NULL;
        for (size_t n = 0; n < b->code.len; n++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, n);
            if (i->opcode == MIR_STORE && i->place.kind == MP_LOCAL &&
                !strcmp(i->place.key, base->place.key)) {
                if (!i->declaration || value) return NULL;
                value = i->value;
            }
            if (refers(a, i->place.base, slot) && i->opcode == MIR_STORE &&
                !mirPublishable(m, i->typeId)) return NULL;
            if (refers(a, i->value, slot)) {
                if (i->opcode != MIR_STORE || i->place.kind != MP_LOCAL || !i->declaration) return NULL;
                /* Require the same non-addressable single definition that
                 * mirStableOrigin follows when recovering the operand. */
                MirInst read = {.opcode=MIR_LOAD, .place=i->place};
                if (mirLocalSource(fn, &read) != i->value) return NULL;
            }
            for (size_t k = 0; k < i->inputs.len; k++) {
                if (!refers(a, i->inputs.data[k], slot)) continue;
                if (i->opcode != MIR_CALL || !stableCall(a, i)) return NULL;
                break;
            }
        }
    }
    return mirStableOrigin(m, fn, value);
}

/** @brief Resolve the unique field initializer of a freshly constructed
 * product. Stores through a later address are checked separately. */
static const MirInst *member(MirModule *m, MirBody *fn, const MirInst *v, const char *key) {
    if (!v || v->opcode != MIR_AGGREGATE) return NULL;
    const MirInst *value = NULL;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (v->id >= b->code.len || *(MirInst **)vecAt(&b->code, v->id) != v) continue;
        for (size_t n = v->id+1; n < b->code.len; n++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, n);
            if (i->place.base != v || i->place.kind != MP_FIELD || strcmp(i->place.key, key)) continue;
            if (value || i->opcode != MIR_STORE) return NULL;
            value = i->value;
        }
        break;
    }
    return mirStableOrigin(m, fn, value);
}

/** @brief A stable formal can itself be a shifted caller view. Keep
 * the parameter as its origin and check aliases when comparing loans. */
static bool stableParameter(MirBody *fn, const MirInst *v) {
    if (v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL || !v->localId ||
        v->localId > fn->params.len) return false;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; k++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind == MP_LOCAL && i->localId == v->localId && i->opcode != MIR_LOAD)
                return false;
        }
    }
    return true;
}

/** @brief A field projection may read a by-value snapshot of an
 * addressed local. Resolve that exact binding only, never a copied record
 * in a different slot. The unique initialization check still applies. */
static const MirInst *addressOf(MirBody *fn, const MirInst *v) {
    if (v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL || !v->localId) return NULL;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t n = 0; n < b->code.len; n++) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, n);
            if (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL && i->localId == v->localId)
                return i;
        }
    }
    return NULL;
}

/** @brief Recover a local record or one projected child of a local
 * product. The original, bounds-checked view stays in the caller. */
MirLoanCarrier mirLoanCarrier(MirAnalyses *a, MirBody *fn, const MirInst *arg) {
    MirModule *m = a->moduleIR;
    const MirType *t = mirType(m, arg->typeId);
    if (t && t->kind == MT_RECORD) {
        arg = addressOf(fn, arg);
        if (!arg) return (MirLoanCarrier){0};
        t = mirType(m, arg->typeId);
    }
    if (!t || t->kind != MT_REF || !mirRecord(m, t->element) || fn->decl->unchecked)
        return (MirLoanCarrier){0};
    const MirField *leaf = viewField(m, t->element);
    if (!leaf) return (MirLoanCarrier){0};
    const MirInst *v = mirStableOrigin(m, fn, arg);
    if (!v || v->opcode != MIR_ADDR) return (MirLoanCarrier){0};
    const char *field = v->place.kind == MP_FIELD ? v->place.key : NULL;
    const MirInst *base = field ? v->place.base : v;
    if (!base || base->opcode != MIR_ADDR || base->place.kind != MP_LOCAL) return (MirLoanCarrier){0};
    const MirProvenance *p = mirProvenance(a, base->uid);
    const MirProvenance *use = mirProvenance(a, arg->uid);
    if (!p || p->opaque || !mirSingle(p->sources) || !use || use->opaque || use->sources != p->sources)
        return (MirLoanCarrier){0};
    const MirInst *record = initializer(a, fn, base, p->sources->id);
    if (field) record = member(m, fn, record, field);
    if (!record || record->typeId != t->element) return (MirLoanCarrier){0};
    const MirInst *view = member(m, fn, record, leaf->name);
    if (!view || !mirIsView(mirType(m, view->typeId))) return (MirLoanCarrier){0};
    const MirInst *source = view;
    for (size_t k = 0; source && source->opcode == MIR_VIEW; k++) {
        if (source->data.singleton || k >= m->instructionCount ||
            (source->inputs.len != 2 && source->inputs.len != 3)) return (MirLoanCarrier){0};
        source = mirStableOrigin(m, fn, source->inputs.data[0]);
    }
    if (!source) return (MirLoanCarrier){0};
    const MirType *ptr = mirType(m, source->typeId);
    if (source->opcode == MIR_ADDR && source->place.kind == MP_LOCAL && ptr->kind == MT_REF) {
        const MirType *array = mirType(m, ptr->element);
        if (array->kind != MT_ARRAY || !mirPublishable(m, ptr->element)) return (MirLoanCarrier){0};
    } else if (!mirIsView(ptr) || !mirPublishable(m, ptr->element) ||
               !((source->opcode == MIR_ALLOC && !source->data.reuse) || stableParameter(fn, source)))
        return (MirLoanCarrier){0};
    const MirProvenance *storage = mirProvenance(a, view->uid);
    if (!storage || storage->opaque || !mirSingle(storage->sources)) return (MirLoanCarrier){0};
    return (MirLoanCarrier){view, field, p->sources};
}
