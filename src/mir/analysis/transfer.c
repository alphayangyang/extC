/* Resolve delivery at the consumer, never on the producing instruction.
 * One value can supply a borrowed argument and an independent field initializer. */
#include "analysis_internal.h"
#include <string.h>

/** @brief Separate declared hooks from structural obligations; opaque layouts
 * supply no positive evidence for operations on their representation. */
MirValueCapabilities mirClassifyValue(MirModule *m, MirTypeId id) {
    MirValueCapabilities c = {.obligations = mirValueObligations(m, id), .emptyOp = MIR_UNKNOWN};
    const MirType *t = mirType(m, id);
    if (!t) return c;
    unsigned own = c.obligations.declared, all = c.obligations.effective;
    if (own & MIR_VALUE_CLONE) c.clone = MIR_PROTOCOL_DECLARED;
    else if ((all & MIR_VALUE_EXCLUSIVE) || (own & MIR_VALUE_RELEASE)) c.clone = MIR_PROTOCOL_UNAVAILABLE;
    if (all & (MIR_VALUE_CLONE | MIR_VALUE_EXCLUSIVE | MIR_VALUE_RELEASE))
        c.copy = MIR_PROTOCOL_UNAVAILABLE;
    if (own & MIR_VALUE_COPY) c.copy = MIR_PROTOCOL_DECLARED;
    else if ((all & MIR_VALUE_COPY) && !(own & MIR_VALUE_RESOURCE)) c.copy = MIR_PROTOCOL_DERIVED;
    if (all & MIR_VALUE_RELEASE)
        c.release = own & MIR_VALUE_RELEASE ? MIR_PROTOCOL_DECLARED : MIR_PROTOCOL_DERIVED;
    if (all & MIR_VALUE_DROP) {
        c.release = own & MIR_VALUE_DROP ? MIR_PROTOCOL_DECLARED : MIR_PROTOCOL_DERIVED;
        return c;
    }
    c.emptyOp = mirDefaultOperation(m, id);
    if (c.emptyOp != MIR_UNKNOWN)
        c.empty = c.emptyOp == MIR_AGGREGATE ? MIR_PROTOCOL_DERIVED : MIR_PROTOCOL_TRIVIAL;
    if (t->kind == MT_REF) {
        c.empty = t->nullable ? MIR_PROTOCOL_TRIVIAL : MIR_PROTOCOL_UNAVAILABLE;
        c.clone = c.take = c.swap = MIR_PROTOCOL_UNAVAILABLE;
        c.copy = c.release = MIR_PROTOCOL_TRIVIAL;
        return c;
    }
    MirShape shape = mirShape(m, id);
    const MirEnum *layout = mirEnum(m, id);
    bool scalarPayload = layout && !layout->tagOnly && !layout->hasRefs && !layout->hasViews;
    if (layout && layout->variants[0].count && c.emptyOp == MIR_VARIANT)
        c.empty = MIR_PROTOCOL_DERIVED;
    if (layout && (all & (MIR_VALUE_RESOURCE | MIR_VALUE_SWAP))) {
        /* A construction is legal only when every possible active variant
         * authorizes it. Only the selected one will run its hooks. */
        c.copy = c.clone = MIR_PROTOCOL_DERIVED;
        for (size_t j = 0; j < layout->count; j++) {
            const MirVariant *v = &layout->variants[j];
            for (size_t k = 0; k < v->count; k++) {
                MirValueCapabilities item = mirClassifyValue(m, v->payloadTypes[k]);
                if (item.copy == MIR_PROTOCOL_UNAVAILABLE || item.copy == MIR_PROTOCOL_UNRESOLVED)
                    c.copy = MIR_PROTOCOL_UNAVAILABLE;
                if (item.clone == MIR_PROTOCOL_UNAVAILABLE || item.clone == MIR_PROTOCOL_UNRESOLVED)
                    c.clone = MIR_PROTOCOL_UNAVAILABLE;
            }
        }
        c.release = all & MIR_VALUE_RELEASE ? MIR_PROTOCOL_DERIVED : MIR_PROTOCOL_TRIVIAL;
        c.localSwapOnly = shape == MIR_REFS;
        c.swap = all & MIR_VALUE_SWAP ? MIR_PROTOCOL_UNAVAILABLE : MIR_PROTOCOL_TRIVIAL;
        if (c.emptyOp == MIR_UNKNOWN) c.empty = MIR_PROTOCOL_UNAVAILABLE;
        c.take = c.emptyOp != MIR_UNKNOWN && !layout->variants[0].refKeys && c.swap == MIR_PROTOCOL_TRIVIAL ?
                 MIR_PROTOCOL_DERIVED : MIR_PROTOCOL_UNAVAILABLE;
        return c;
    }
    if (layout && layout->variants[0].refKeys) {
        if (c.emptyOp == MIR_UNKNOWN) c.empty = MIR_PROTOCOL_UNAVAILABLE;
        c.take = MIR_PROTOCOL_UNAVAILABLE;
    }
    /* A slice descriptor can be duplicated or exchanged without moving
     * its storage. A reset still needs an actual empty variant. */
    if (mirIsView(t) || (layout && layout->hasViews)) {
        c.copy = c.release = MIR_PROTOCOL_TRIVIAL;
        c.clone = MIR_PROTOCOL_UNAVAILABLE;
        if (layout && layout->hasRefs) return c;
        c.localSwapOnly = true;
        c.swap = MIR_PROTOCOL_TRIVIAL;
        if (c.emptyOp == MIR_UNKNOWN) c.empty = c.take = MIR_PROTOCOL_UNAVAILABLE;
        else c.take = MIR_PROTOCOL_DERIVED;
        return c;
    }
    if (own & MIR_VALUE_EMPTY) c.empty = MIR_PROTOCOL_DECLARED;
    if (own & MIR_VALUE_TAKE) c.take = MIR_PROTOCOL_DECLARED;
    if (own & MIR_VALUE_SWAP) c.swap = MIR_PROTOCOL_DECLARED;
    if (shape == MIR_OPAQUE && !scalarPayload) return c;
    if (t->kind == MT_BUILTIN && c.emptyOp == MIR_UNKNOWN && !t->allowed) return c;
    /* Ruling out a zero does not rule out copying or swapping a live value. */
    if (c.emptyOp == MIR_UNKNOWN && !(own & MIR_VALUE_EMPTY) &&
        (t->kind == MT_RECORD || t->kind == MT_ARRAY || layout || t->allowed))
        c.empty = MIR_PROTOCOL_UNAVAILABLE;
    if (!(own & MIR_VALUE_SWAP))
        c.swap = all & MIR_VALUE_SWAP ? MIR_PROTOCOL_DERIVED : MIR_PROTOCOL_TRIVIAL;
    c.localSwapOnly = shape == MIR_REFS;
    /* A legal exchange need not have a default. Resetting a borrowed field
     * additionally needs retention evidence that a raw swap does not supply. */
    if (!(own & MIR_VALUE_TAKE)) {
        const MirRecord *r = mirRecord(m, id);
        bool reset = r && ((own & MIR_VALUE_EMPTY) || (r->ownsStorage && c.emptyOp == MIR_AGGREGATE));
        if (c.empty == MIR_PROTOCOL_UNAVAILABLE || (c.localSwapOnly && !reset)) c.take = MIR_PROTOCOL_UNAVAILABLE;
        else if (c.emptyOp != MIR_UNKNOWN || (own & MIR_VALUE_EMPTY)) c.take = MIR_PROTOCOL_DERIVED;
    }
    const MirRecord *env = mirRecord(m, id);
    if (env && env->closureEnv) {
        bool reset = true, clone = true;
        for (size_t j = 0; j < env->count; j++) {
            MirValueCapabilities field = mirClassifyValue(m, env->fields[j].type);
            reset &= field.emptyOp != MIR_UNKNOWN || field.empty == MIR_PROTOCOL_DECLARED;
            clone &= field.clone == MIR_PROTOCOL_TRIVIAL || field.clone == MIR_PROTOCOL_DERIVED ||
                     field.clone == MIR_PROTOCOL_DECLARED;
        }
        if (reset) c.empty = c.take = MIR_PROTOCOL_DERIVED;
        if (clone) c.clone = MIR_PROTOCOL_DERIVED;
    }
    /* A plain variant without references or resource protocols is an
     * ordinary value. Duplicating its tag and payload needs no dispatch. */
    bool aggregate = t->kind == MT_RECORD || t->kind == MT_ARRAY;
    MirProtocolSource structural = aggregate ? MIR_PROTOCOL_DERIVED : MIR_PROTOCOL_TRIVIAL;
    if (c.copy == MIR_PROTOCOL_UNRESOLVED) c.copy = MIR_PROTOCOL_TRIVIAL;
    if (c.clone == MIR_PROTOCOL_UNRESOLVED)
        c.clone = shape == MIR_REFS ? MIR_PROTOCOL_UNAVAILABLE : structural;
    if (c.release == MIR_PROTOCOL_UNRESOLVED) c.release = MIR_PROTOCOL_TRIVIAL;
    return c;
}

/** @brief Name a destination in the report and emission diagnostics. */
const char *mirUseName(MirUseKind kind) {
    static const char *const names[] = {
        "internal", "init", "update", "field", "capture", "arm",
        "argument", "return", "payload", "element", "message"
    };
    return names[kind];
}

/** @brief Recover source information when the body came from checked lowering. */
static MirUseOrigin origin(MirOrigins *o, MirInst *i) {
    if (i->uid < o->uses.len) return *(MirUseOrigin *)vecAt(&o->uses, i->uid);
    /* Hand-built MIR has no source annotations. Never assume a load is fresh. */
    return (MirUseOrigin){.form = i->opcode == MIR_LOAD ? MIR_FROM_PLACE : MIR_FROM_RESULT,
                          .store = i->opcode != MIR_STORE ? MIR_USE_INTERNAL :
                                   i->data.join ? MIR_USE_ARM : i->declaration ? MIR_USE_INIT : MIR_USE_UPDATE};
}

/** @brief Resolve the incoming operation separately from disposal of an old value. */
static void resolve(MirAnalyses *a, MirTransfer *t, bool external, const MirParamContract *contract) {
    MirModule *m = a->moduleIR;
    const MirType *dst = mirType(m, t->to);
    const MirValueCapabilities *caps = mirValueCapabilities(a, t->to);
    unsigned flags = caps ? caps->obligations.effective & MIR_VALUE_RESOURCE : 0;
    if (t->kind == MIR_USE_UPDATE)
        t->old = flags & (MIR_VALUE_DROP | MIR_VALUE_RELEASE) ? MIR_OLD_DROP : MIR_OLD_TRIVIAL;
    if (!dst || !t->from) {
        t->mode = MIR_DELIVER_UNKNOWN;
        t->gap = "transfer-type";
    } else if (external) {
        t->mode = MIR_DELIVER_EXTERNAL;
        if (flags) t->gap = "external-resource-contract";
    } else if (dst->kind == MT_REF || (mirIsView(dst) && t->form != MIR_FROM_SWAP)) {
        t->mode = MIR_DELIVER_BORROW;
    } else if (t->kind == MIR_USE_ARGUMENT && flags && (!contract || contract->mode != MIR_PASS_TAKE)) {
        t->mode = MIR_DELIVER_READ;
        if (!contract || !contract->readProven || t->from != t->to) t->gap = "parameter-contract";
    } else if (t->form == MIR_FROM_SWAP) {
        t->mode = MIR_DELIVER_SWAP;
        t->old = MIR_OLD_EXCHANGE;
        if (t->from != t->to || t->kind != MIR_USE_UPDATE) t->gap = "swap-position";
    } else if (t->form == MIR_FROM_TAKE || t->form == MIR_FROM_CLONE) {
        t->mode = t->form == MIR_FROM_TAKE ? MIR_DELIVER_TAKE : MIR_DELIVER_CLONE;
        if (t->from != t->to) t->gap = "explicit-transfer-type";
    } else if (t->form == MIR_FROM_MOVE) {
        t->mode = MIR_DELIVER_INPUT;
        if (t->from != t->to) t->gap = "explicit-transfer-type";
    } else if (t->form == MIR_FROM_INPUT) {
        t->mode = MIR_DELIVER_INPUT;
        if (t->from != t->to || (t->kind != MIR_USE_UPDATE && t->kind != MIR_USE_MESSAGE &&
            (t->kind != MIR_USE_ARGUMENT || !contract || contract->mode != MIR_PASS_TAKE)))
            t->gap = "consuming-parameter";
    } else if (t->form == MIR_FROM_RESULT) {
        t->mode = MIR_DELIVER_RESULT;
    } else if ((t->kind == MIR_USE_RETURN && t->form == MIR_FROM_LOCAL) ||
               (t->kind == MIR_USE_PAYLOAD && t->form == MIR_FROM_RETURN && t->from == t->to)) {
        t->mode = MIR_DELIVER_LOCAL;
    } else if (flags & (MIR_VALUE_CLONE | MIR_VALUE_EXCLUSIVE | MIR_VALUE_COPY | MIR_VALUE_RELEASE)) {
        t->mode = MIR_DELIVER_CONSTRUCT;
        t->gap = flags & MIR_VALUE_EXCLUSIVE ? "exclusive-source" : "implicit-construction";
    } else {
        t->mode = MIR_DELIVER_COPY;
    }
    if (!t->gap && t->form == MIR_FROM_TAKE && caps->take != MIR_PROTOCOL_DERIVED && caps->take != MIR_PROTOCOL_DECLARED)
        t->gap = "take-capability";
    if (!t->gap && t->form == MIR_FROM_SWAP && caps->swap != MIR_PROTOCOL_TRIVIAL)
        t->gap = "swap-capability";
    if (flags & MIR_VALUE_DROP) t->gap = "resource-cleanup";
}

/** @brief Follow writes through local aliases and callees back to the captured field.
 * A snapshot of a pointer must not grant the body an implicit write capability. */
static const char *captureAccess(MirAnalyses *a, MirInst *store) {
    MirInst *env = store->place.base, *v = store->value;
    const MirType *type = mirType(a->moduleIR, v->typeId);
    if (v->opcode == MIR_ADDR && type && type->writable) return NULL;
    if (!env || env->opcode != MIR_ENV || !env->data.function) return "capture-entry";
    const MirDecl *entry = mirDecl(a->moduleIR, env->data.function - 1);
    const MirFacts *facts = entry ? mirFacts(a, entry->bodyId) : NULL;
    if (!facts || facts->limit) return "capture-effects";
    size_t len = strlen(store->place.key);
    for (MirSet s = facts->writeProjections; s; s = s->rest) {
        const MirProjection *p = &facts->projections[s->id];
        if (p->parameter) continue;
        while (p->parent) p = &facts->projections[p->parent];
        if (!strncmp(store->place.key, p->field, len) && (!p->field[len] || p->field[len] == '.'))
            return "write through capture requires a mutable reference capture";
    }
    return NULL;
}

/** @brief Resolve one operand before appending any further uses. */
static void record(MirAnalyses *a, Vec *uses, MirBlock *bb, MirInst *site, size_t operand,
                   MirUseKind kind, MirInst *value, MirTypeId to, bool external) {
    MirTransfer *t = vecPush(uses);
    *t = (MirTransfer){.block = bb->id, .instruction = site ? site->id : SIZE_MAX,
        .operand = operand, .source = value->id, .kind = kind,
        .line = site ? mirLine(a->origins, site->uid) : bb->line,
        .from = value->typeId, .to = to, .form = origin(a->origins, value).form};
    const MirParamContract *contract = NULL;
    if (kind == MIR_USE_ARGUMENT && !external) {
        const MirCallContract *call = mirCallContract(a, site);
        if (call && operand < call->count) contract = &call->args[operand].passing;
    }
    resolve(a, t, external, contract);
    if (!t->gap && kind == MIR_USE_CAPTURE) t->gap = captureAccess(a, site);
}

/** @brief Collect user stores, typed operands and value-return edges in block order. */
MirTransfers *mirResolveTransfers(MirAnalyses *a, MirBody *fn) {
    MirModule *m = a->moduleIR;
    Vec uses;
    vecInit(&uses, m->arena, sizeof(MirTransfer));
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < bb->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            if (i->opcode == MIR_STORE) {
                MirUseKind kind = origin(a->origins, i).store;
                if (kind != MIR_USE_INTERNAL) {
                    size_t operand = 0;
                    if (kind == MIR_USE_CAPTURE && i->place.base) {
                        const MirRecord *env = mirRecord(m, i->place.base->typeId);
                        if (env) operand = mirFieldIndex(env, i->place.key);
                    }
                    record(a, &uses, bb, i, operand, kind, i->value, i->typeId, false);
                }
                continue;
            }
            if (i->opcode == MIR_SYNC && (i->data.sync == MIR_SEND || i->data.sync == MIR_ADOPT)) {
                MirInst *self = *(MirInst **)vecAt(&i->inputs, 0);
                MirInst *value = *(MirInst **)vecAt(&i->inputs, 1);
                MirTypeId owner = mirType(m, self->typeId)->element;
                MirTypeId type = i->data.sync == MIR_ADOPT ? value->typeId :
                                 mirHandleElement(m, owner, MIR_ROLE_CHANNEL);
                record(a, &uses, bb, i, 1, MIR_USE_MESSAGE, value, type, false);
                continue;
            }
            if (i->opcode != MIR_CALL && i->opcode != MIR_VARIANT && i->opcode != MIR_AGGREGATE) continue;
            const MirCallSite *call = mirCallSite(m, i);
            const MirDecl *decl = call ? mirDecl(m, call->declId) : NULL;
            const MirEnum *layout = i->opcode == MIR_VARIANT ? mirEnum(m, i->typeId) : NULL;
            const MirVariant *v = layout ? &layout->variants[mirVariantIndex(layout, i->name)] : NULL;
            for (size_t n = 0; n < i->inputs.len; n++) {
                MirInst *value = *(MirInst **)vecAt(&i->inputs, n);
                MirTypeId to = value->typeId;
                MirUseKind kind = MIR_USE_ARGUMENT;
                bool external = false;
                if (call) {
                    external = (call->abi != MIR_ABI_NATIVE || call->kind != MIR_CALL_DIRECT) &&
                               !mirReceives(m, decl, n);
                    if (decl && n < decl->parameterTypes.len)
                        to = ((const MirTypeId *)decl->parameterTypes.data)[n];
                } else if (v) {
                    kind = MIR_USE_PAYLOAD;
                    to = v->payloadTypes[n];
                } else {
                    kind = MIR_USE_ELEMENT;
                    to = mirType(m, i->typeId)->element;
                }
                record(a, &uses, bb, i, n, kind, value, to, external);
            }
        }
        if (bb->term == MIR_RETURN && bb->value)
            record(a, &uses, bb, NULL, 0, MIR_USE_RETURN, bb->value, fn->decl->returnType, false);
    }
    MirTransfers *result = arenaAlloc(m->arena, sizeof *result);
    *result = (MirTransfers){uses.len, (const MirTransfer *)uses.data, NULL};
    for (size_t j = 0; j < result->count; j++) {
        if (!result->items[j].gap) continue;
        result->blocked = &result->items[j];
        break;
    }
    return result;
}
