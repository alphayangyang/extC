/* G1. Decide the tier after placement. Do not infer lifetime from a GC
 * decision. All exclusions below retain the already validated Arena path. */
#include "analysis_internal.h"
#include <string.h>
#include <stdlib.h>

/** @brief Record the selected reclamation protocol and the reason available to reports. */
static MirReclamation *decide(MirReclamation *r, MirGcTier tier, const char *reason) {
    r->tier = tier;
    r->reason = reason;
    if (tier != MIR_GC_SWEEP && tier != MIR_GC_EVENT) r->ops = NULL;
    return r;
}

/** @brief With no managed views, a byte span cannot refer into a pool. Keep
 * other field projections and all managed array programs conservative. */
static bool externalBytes(MirModule *m, const MirReclamation *gc, const MirInst *i) {
    const MirType *t = mirType(m, i->typeId);
    return !gc->views && i->opcode == MIR_LOAD && i->place.kind == MP_FIELD &&
           i->place.key && !strcmp(i->place.key, "data") && i->place.base &&
           mirType(m, i->place.base->typeId)->kind == MT_BYTES &&
           t->kind == MT_REF && !t->writable && !gc->heapMaps[t->element].pool &&
           mirType(m, t->element)->kind == MT_BUILTIN;
}

/** @brief A scalar import may borrow plain locals or unmanaged byte data.
 * Require an explicit boundary. Group, partition and deferred calls have
 * independent scheduling obligations even if their payload is scalar. */
static bool scalarImport(MirModule *m, const MirReclamation *gc, const MirInst *i, const MirCallSite *site) {
    if (site->kind != MIR_CALL_DIRECT || site->abi != MIR_ABI_C ||
        site->group || site->partition || site->deferScope) return false;
    const MirBoundary *b = mirForeign(m, i);
    if (!b || !b->specified || b->exported || b->addresses || b->contents) return false;
    const MirType *out = mirType(m, i->typeId);
    if (!out || (out->kind != MT_VOID && out->kind != MT_BUILTIN)) return false;
    for (size_t j = 0; j < i->inputs.len; ++j) {
        MirInst *arg = i->inputs.data[j];
        const MirType *t = mirType(m, arg->typeId);
        if (t->kind == MT_BUILTIN) continue;
        if (externalBytes(m, gc, arg)) continue;
        if (gc->views || arg->opcode != MIR_ADDR ||
            (arg->place.kind != MP_INDEX && arg->place.kind != MP_LOCAL) ||
            t->kind != MT_REF || gc->heapMaps[t->element].pool ||
            mirType(m, t->element)->kind != MT_BUILTIN) return false;
    }
    return true;
}

/** @brief Select plain data records with neither activation state nor resource ownership. */
static bool plainStorage(MirModule *m, MirTypeId id, const MirRecord *r) {
    return r && r->role == PROVIDER_DATA && !r->activation && !r->ownsStorage &&
           !(mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE);
}

/** @brief Admit plain data records without closure environment state to heap tracing. */
static bool traceableRecord(MirModule *m, MirTypeId id, const MirRecord *r) {
    return plainStorage(m, id, r) && !r->closureEnv;
}

/** @brief A capture of a non-null scalar place has no trace path when the unit
 * cannot allocate the target type. Other address origins (interiors,
 * casts, opaque calls) still have to pass the whole-program gate. */
static bool scalarCapture(MirModule *m, const MirReclamation *gc, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (!t || t->kind != MT_REF || t->nullable || gc->views) return false;
    const MirType *target = mirType(m, t->element);
    const MirHeapMap *map = &gc->heapMaps[t->element];
    return target && target->kind == MT_BUILTIN && !map->pool && !map->repeated;
}

/** @brief Use identical closed-layout rules at heap, stack, static and call boundaries. */
static bool scalarSum(MirModule *m, MirReclamation *gc, MirTypeId id) {
    if (mirType(m, id)->kind != MT_ENUM) return false;
    if (!gc->scalarSums) gc->scalarSums = mirGcScalarSums(m);
    return gc->scalarSums[id];
}

/** @brief Build a trace layout, admitting closed environments only as direct frame values.
 * Inline values compose by field index. A reference terminates a path,
 * even when the pointee is the record currently being laid out. */
static bool traceLayoutAt(MirModule *m, MirReclamation *gc, MirTypeId id, bool local) {
    /* An environment is a direct frame value, never a heap map or a
     * nested field. Enforce this even after memoizing a local layout. */
    const MirRecord *r = mirRecord(m, id);
    bool env = r && r->closureEnv;
    if (env && (!local || gc->views || r->mutableCaptures)) return false;
    MirTraceLayout *layout = &gc->layouts[id];
    if (layout->visited) return layout->valid;
    layout->visited = true;
    const MirType *t = mirType(m, id);
    if (t->kind == MT_BUILTIN || scalarSum(m, gc, id)) return layout->valid = true;
    bool view = gc->views && mirIsView(t);
    if (id == gc->externalOption || view || (t->kind == MT_REF && gc->heapMaps[t->element].pool)) {
        layout->count = layout->width = 1;
        layout->paths = arenaAllocZero(m->arena, sizeof *layout->paths);
        layout->paths->repeat = 1;
        layout->paths->view = view;
        layout->paths->option = id == gc->externalOption;
        return layout->valid = true;
    }
    bool array = t->kind == MT_ARRAY;
    if (array) {
        if (t->length < 1) return false;
    } else if (!plainStorage(m, id, r)) return false;
    size_t children = array ? 1 : r->count;
    size_t repeat = array ? (size_t)t->length : 1;
    for (size_t k = 0; k < children; ++k) {
        MirTypeId field = array ? t->element : r->fields[k].type;
        if (env && scalarCapture(m, gc, field)) continue;
        if (!traceLayoutAt(m, gc, field, false)) return false;
        const MirTraceLayout *child = &gc->layouts[field];
        if (child->width > (UINT32_MAX - layout->width) / repeat)
            return false;
        layout->count += child->count;
        layout->width += child->width * repeat;
    }
    if (array && layout->width) gc->arrays = true;
    if (layout->count) layout->paths = arenaAlloc(m->arena, layout->count * sizeof *layout->paths);
    size_t at = 0;
    for (size_t k = 0; k < children; ++k) {
        MirTypeId field = array ? t->element : r->fields[k].type;
        if (env && scalarCapture(m, gc, field)) continue;
        const MirTraceLayout *child = &gc->layouts[field];
        for (size_t j = 0; j < child->count; ++j) {
            const MirTracePath *tail = &child->paths[j];
            MirTracePath *path = &layout->paths[at++];
            path->length = 1 + tail->length;
            path->repeat = repeat * tail->repeat;
            path->view = tail->view;
            path->option = tail->option;
            path->fields = arenaAlloc(m->arena, 2 * path->length * sizeof *path->fields);
            path->extents = path->fields + path->length;
            path->fields[0] = k;
            path->extents[0] = array ? repeat : 0;
            if (tail->length) {
                memcpy(path->fields + 1, tail->fields, tail->length * sizeof *path->fields);
                memcpy(path->extents + 1, tail->extents, tail->length * sizeof *path->extents);
            }
        }
    }
    return layout->valid = true;
}

/** @brief Request the trace layout of a heap value under the nonlocal layout rules. */
static bool traceLayout(MirModule *m, MirReclamation *gc, MirTypeId id) {
    return traceLayoutAt(m, gc, id, false);
}

/** @brief Allocate the type-indexed layout tables shared by the reclamation decision. */
static void initLayouts(MirModule *m, MirReclamation *r) {
    r->layouts = arenaAllocZero(m->arena, m->types.len * sizeof *r->layouts);
    r->heapMaps = arenaAllocZero(m->arena, m->types.len * sizeof *r->heapMaps);
}

/** @brief Select a representation for the pointer paths of a managed heap type.
 *
 * Each trace path has positive multiplicity, so count <= width. Keep a
 * small offset table, compress a single affine run, or compute an offset
 * by index. The last case also handles dynamic blocks of wide elements.
 */
static void planHeapMap(MirReclamation *r, MirTypeId id) {
    MirHeapMap *map = &r->heapMaps[id];
    const MirTraceLayout *layout = &r->layouts[id];
    if (!layout->width) return;
    /* Long single slots use one bounded repetition, sharing the resumable
     * scanner with dynamic blocks rather than bypassing its step budget. */
    bool segmented = map->single && layout->width > 8;
    if (segmented) r->fixed = true;
    if (layout->width <= 4096) {
        map->encoding = segmented ? MIR_MAP_SEGMENTED : MIR_MAP_OFFSETS;
        return;
    }
    r->wide = true;
    if (!map->repeated && layout->count == 1) {
        const MirTracePath *p = layout->paths;
        size_t runs = 0;
        for (size_t k = 0; k < p->length; ++k) runs += p->extents[k] > 1;
        if (runs == 1) {
            map->encoding = MIR_MAP_RUN;
            return;
        }
    }
    map->encoding = MIR_MAP_INDEXED;
    r->indexed = true;
}

/* mirVerify checks each static initializer against its type. Bytes can only
 * start as literals, nullable references as zero. Check the type even for
 * omitted array elements. Never follow the target of a nullable reference. */
enum { STATIC_DATA = 1, STATIC_BYTES = 2, STATIC_NULL = 4, STATIC_UNKNOWN = 8 };

/** @brief Classify the possible initial contents of every inline component of a static value. */
static unsigned staticKind(MirModule *m, MirReclamation *gc, MirTypeId id) {
    unsigned char *memo = &gc->staticKinds[id];
    if (*memo) return *memo;
    *memo = STATIC_UNKNOWN;
    const MirType *t = mirType(m, id);
    if (t->kind == MT_BUILTIN || scalarSum(m, gc, id)) return *memo = STATIC_DATA;
    if (t->kind == MT_BYTES && !t->writable) return *memo = STATIC_BYTES;
    if (t->kind == MT_REF && t->nullable) return *memo = STATIC_NULL;
    if (t->kind == MT_ARRAY && t->length > 0) return *memo = staticKind(m, gc, t->element);
    const MirRecord *r = mirRecord(m, id);
    if (!traceableRecord(m, id, r)) return *memo;
    unsigned kind = STATIC_DATA;
    for (size_t k = 0; k < r->count; ++k) kind |= staticKind(m, gc, r->fields[k].type);
    return *memo = kind;
}

/** @brief Check whether the chosen layout accounts for every possible managed edge of this
 * type. */
static bool closedType(MirModule *m, MirReclamation *gc, MirTypeId id) {
    if (!id) return true;
    const MirType *t = mirType(m, id);
    if (t->kind == MT_REF) {
        if (gc->heapMaps[t->element].pool) return traceLayout(m, gc, id);
        id = t->element;
        t = mirType(m, id);
        if (gc->views && mirIsView(t)) return false;
    }
    /* Without managed views, inline byte strings have no allocation base.
     * Pool and repeated element maps are still checked independently. */
    if (!gc->views && gc->staticKinds && (gc->staticKinds[id] & STATIC_BYTES) &&
        !(gc->staticKinds[id] & (STATIC_NULL | STATIC_UNKNOWN))) return true;
    if (t->kind == MT_RECORD || t->kind == MT_ARRAY) return traceLayoutAt(m, gc, id, true);
    if (mirIsView(t)) {
        if (!gc->views && t->kind == MT_BYTES) return true;
        if (gc->views) return traceLayout(m, gc, id);
        const MirType *e = mirType(m, t->element);
        return e->kind == MT_BUILTIN || e->kind == MT_BYTES;
    }
    return t->kind == MT_VOID || t->kind == MT_NEVER || t->kind == MT_BUILTIN || scalarSum(m, gc, id) ||
           t->kind == MT_BYTES;
}

/** @brief Identify a direct field or indexed address step that preserves the owner's identity.
 *
 * Only transparent projection chains are allowed. Passing an interior
 * address as a value would lose the identity of the containing slot.
 */
static bool projection(const MirInst *i) {
    return i && i->opcode == MIR_ADDR && (i->place.kind == MP_FIELD || i->place.kind == MP_INDEX);
}

/** @brief A direct address into a fixed local scalar array has no managed owner
 * or child. Borrow validity and foreign retention are checked separately. */
static bool localScalarElement(MirModule *m, const MirReclamation *gc, const MirInst *arg) {
    const MirInst *base = arg->place.base;
    if (arg->place.kind != MP_INDEX || !base || base->opcode != MIR_ADDR ||
        base->place.kind != MP_LOCAL) return false;
    const MirType *ref = mirType(m, base->typeId);
    if (!ref || ref->kind != MT_REF || gc->heapMaps[ref->element].pool) return false;
    const MirType *array = mirType(m, ref->element);
    return array && array->kind == MT_ARRAY && array->length > 0 &&
           mirType(m, array->element)->kind == MT_BUILTIN &&
           !gc->heapMaps[array->element].pool && gc->layouts[ref->element].valid &&
           !gc->layouts[ref->element].width;
}

/* A method on a plain captured value can receive &self.field. This
 * address is inside an explicit frame, never a managed object, and the
 * field has no managed children. Other projections retain the usual gate. */
static bool plainCaptureArgument(MirModule *m, const MirReclamation *gc, const MirBody *fn,
                                 const MirInst *arg) {
    if (!fn->decl->closure || !fn->params.len || arg->place.kind != MP_FIELD || gc->views) return false;
    const MirInst *base = arg->place.base;
    const MirParam *self = (const MirParam *)fn->params.data;
    if (!base || base->opcode != MIR_LOAD || base->place.kind != MP_LOCAL ||
        base->typeId != self->typeId || strcmp(base->place.key, self->binding)) return false;
    const MirType *ptr = mirType(m, arg->typeId);
    if (!ptr || ptr->kind != MT_REF || ptr->writable || ptr->nullable) return false;
    const MirHeapMap *map = &gc->heapMaps[ptr->element];
    const MirTraceLayout *layout = &gc->layouts[ptr->element];
    return !map->pool && !map->repeated && layout->valid && layout->width == 0;
}

/** @brief Recover a static root descriptor through transparent address projections.
 *
 * Only direct projections preserve the identity of a static destination.
 * A copied pointer or a call argument can hide later writes through aliases.
 */
static MirGcGlobal *staticAddress(MirReclamation *gc, const MirInst *v) {
    while (projection(v)) v = v->place.base;
    return v && v->opcode == MIR_ADDR && v->place.kind == MP_GLOBAL ?
           &gc->globals[v->place.globalId] : NULL;
}

/** @brief Mark the static destination as exposed when its address leaves the tracked projection
 * chain. */
static void escapeStatic(MirReclamation *gc, const MirInst *v) {
    MirGcGlobal *slot = staticAddress(gc, v);
    if (slot && slot->initial && !slot->gap) slot->gap = "address-escape";
}

/** @brief Recover the unique definition of an unaddressed local, or NULL if it cannot be
 * treated as a copy.
 *
 * A binding with one definition and no address uses is a transparent copy.
 * MIR binding names are resolved within their body, including shadowing.
 */
static MirInst *singleSource(MirBody *fn, const char *name) {
    MirInst *source = NULL;
    for (size_t k = 0; k < fn->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        for (size_t l = 0; l < b->code.len; ++l) {
            MirInst *i = *(MirInst **)vecAt(&b->code, l);
            if (i->place.kind != MP_LOCAL || i->opcode == MIR_LOAD || strcmp(i->place.key, name)) continue;
            if (source || i->opcode != MIR_STORE || !i->declaration || i->data.join) return NULL;
            source = i->value;
        }
    }
    return source;
}

/** @brief Report the first reason a value cannot be stored while preserving closure of the
 * global roots.
 *
 * Inductive invariant over ALL slots: reads from another static slot are
 * safe if every initializer and every possible update preserves it.
 */
static const char *staticWriteGap(MirBody *fn, MirReclamation *gc, MirInst *v) {
    size_t copies = 0;
    while (v) {
        if (v->opcode == MIR_NULL || v->opcode == MIR_STRING) return NULL;
        if (v->opcode == MIR_ALLOC) return "managed-write";
        if (v->opcode == MIR_VIEW && v->inputs.len) {
            v = v->inputs.data[0];
        } else if (v->opcode == MIR_LOAD) {
            if (v->place.kind == MP_GLOBAL) return NULL;
            if (v->place.kind == MP_LOCAL && ++copies <= 8) {
                v = singleSource(fn, v->place.key);
                continue;
            }
            if (v->place.kind != MP_FIELD && v->place.kind != MP_INDEX) break;
            v = v->place.base;
        } else break;
        if (staticAddress(gc, v)) return NULL;
    }
    return "unknown-write";
}

/** @brief Verify the initial layout and every mutation of each candidate static root. */
static bool staticRootsClosed(MirModule *m, MirReclamation *gc) {
    if (!m->globals.len) return true;
    gc->globals = arenaAllocZero(m->arena, m->globals.len * sizeof *gc->globals);
    gc->staticKinds = arenaAllocZero(m->arena, m->types.len);
    bool check = false;
    for (size_t j = 0; j < m->globals.len; ++j) {
        const MirGlobal *g = vecAt(&m->globals, j);
        MirGcGlobal *slot = &gc->globals[j];
        unsigned kind = staticKind(m, gc, g->typeId);
        if (g->cleanup || (kind & STATIC_UNKNOWN)) {
            slot->initial = "unknown";
            slot->gap = g->cleanup ? "cleanup" : "layout";
        } else if (kind == STATIC_DATA) continue;
        else if (kind & STATIC_BYTES) slot->initial = kind & STATIC_NULL ? "static+null" : "static";
        else slot->initial = "null";
        check = true;
    }
    if (!check) return true;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            escapeStatic(gc, b->value);
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                escapeStatic(gc, i->value);
                escapeStatic(gc, i->calleeValue);
                escapeStatic(gc, i->place.subscript);
                for (size_t x = 0; x < i->inputs.len; ++x)
                    escapeStatic(gc, i->inputs.data[x]);
                if (i->opcode != MIR_STORE) continue;
                MirGcGlobal *slot = i->place.kind == MP_GLOBAL ?
                    &gc->globals[i->place.globalId] : staticAddress(gc, i->place.base);
                if (!slot || !slot->initial) continue;
                ++slot->writes;
                if (!slot->gap && staticKind(m, gc, i->typeId) != STATIC_DATA)
                    slot->gap = staticWriteGap(fn, gc, i->value);
            }
        }
    }
    for (size_t j = 0; j < m->globals.len; ++j)
        if (gc->globals[j].gap) return false;
    return true;
}

/** @brief Strip inline projections and recover the owning managed view or pool reference, if
 * known. */
static const MirInst *slotOwner(MirModule *m, const MirInst *base, const MirReclamation *gc) {
    while (projection(base)) base = base->place.base;
    if (!base) return NULL;
    const MirType *t = mirType(m, base->typeId);
    if (mirIsView(t) && gc->views) return base;
    return t && t->kind == MT_REF && gc->heapMaps[t->element].pool ? base : NULL;
}

static MirReclamation *externalSlots(MirAnalyses *a, const MirReclamation *prior);

/** @brief Exclude implicit, foreign and asynchronous callers of a private implementation. */
static bool privateBody(const MirBody *fn) {
    const MirDecl *d = fn->decl;
    return !fn->dependency && !fn->groups.len && d->kind == MIR_DECL_FUNCTION &&
           d->abi == MIR_ABI_NATIVE && !d->boundary && !d->command && !d->dispatch &&
           !d->addressed && !d->emptyEnvironment && !d->closure && !d->resourceHook &&
           !d->readHook && !d->releaseHook && !d->conversionHook && !d->completeRelease &&
           !d->resumes && !d->yieldType && !d->unchecked;
}

/** @brief Prove a single synchronous loop edge from main into a private scalar helper.
 *
 * Only the unused chunk slot crosses this call. The helper keeps its own
 * S1 and never publishes a pointer to that Arena. Check every reference
 * to its declaration, including calls in blocks pruned by the inliner. */
static const MirCallSite *privateLoopCall(MirAnalyses *a, const MirReclamation *r,
                                          MirBody *fn, size_t entry, const MirInst *site) {
    MirModule *m = a->moduleIR;
    const MirDecl *d = fn->decl;
    if (fn->id == entry || m->runnerSlots || !privateBody(fn) ||
        !privateBody(vecAt(&m->bodies, entry)) || site->data.payload ||
        mirType(m, d->returnType)->kind != MT_BUILTIN) return NULL;
    const MirInlineAdvice *use = mirInlineAdvice(a, fn->id);
    const MirInlineAdvice *owner = mirInlineAdvice(a, entry);
    if (use->sites != 1 || use->loopSites != 1 || use->recursive || owner->sites || owner->recursive)
        return NULL;
    const char *baseline = getenv("EXTC_MIR_GC_BASELINE");
    if (baseline && !strcmp(baseline, "1")) return NULL;
    MirTypeId item = mirType(m, site->typeId)->element;
    if (r->layouts[item].width || (mirValueObligations(m, item).effective & MIR_VALUE_RESOURCE))
        return NULL;
    for (size_t p = 0; p < fn->params.len; ++p)
        if (mirType(m, ((MirParam *)vecAt(&fn->params, p))->typeId)->kind != MT_BUILTIN)
            return NULL;
    const MirAbiLayout *abi = mirAbiLayout(a, d->id);
    const MirStorage *caller = mirStorage(a, entry);
    const MirFacts *facts = mirFacts(a, fn->id);
    const MirValidity *access = mirValidity(a, fn->id);
    if (abi->blocked || abi->firstParam || abi->home != SIZE_MAX || abi->ownerHomes || abi->reuse ||
        caller->blocked || facts->limit || facts->captureCount || facts->effects.unknown ||
        facts->effects.external || facts->effects.escapesAllocation || facts->effects.activates ||
        access->blocked || access->external || access->epoch[site->uid]) return NULL;
    const MirCallSite *found = NULL;
    for (size_t j = 0; j < m->calls.len; ++j) {
        const MirCallSite *call = vecAt(&m->calls, j);
        if (call->declId != d->id) continue;
        if (found || call->caller != entry || call->kind != MIR_CALL_DIRECT ||
            call->abi != MIR_ABI_NATIVE || call->slot || call->signature || call->boxedFrame ||
            call->implicitCopy || call->group || call->deferScope || call->partition || call->output ||
            caller->operands[call->uid].count) return NULL;
        found = call;
    }
    return found;
}

/** @brief Prove that a loop's sole allocation dies before it can be issued again.
 *
 * Storage has already checked lexical uses and binding lifetimes. Start
 * just after the allocation and follow both arms of every branch up to
 * the *physical* home exit. Inner loops can revisit their own blocks but
 * cannot revisit the allocation while this home is live. Reject any
 * nonlocal alias, opaque transfer or missing exit on the way there.
 * Only a proven private loop call can supply the backedge outside this
 * activation. In that case its S1 exits before the source call returns. */
static bool singleScopeExit(MirAnalyses *a, const MirReclamation *r, MirBody *fn,
                            MirBlock *origin, size_t index, bool helper) {
    MirModule *m = a->moduleIR;
    MirRegionId home = origin->scope;
    const MirInlineAdvice *advice = mirInlineAdvice(a, fn->id);
    if (helper ? home != MIR_ROOT_REGION : !advice->hasLoop || home <= MIR_ROOT_REGION) return false;
    if (advice->recursive || r->barriers || r->copies || r->calls || r->externalOption) return false;
    const MirStorage *s = mirStorage(a, fn->id);
    const MirInst *site = *(MirInst **)vecAt(&origin->code, index);
    MirArenaOperands row = s->operands[site->uid];
    if (row.count != 1 || row.args[0].ownerSlot || row.args[0].scope != home ||
        s->scopes[home] != MIR_STORAGE_LOCAL) return false;
    const MirType *type = mirType(m, site->typeId);
    if (type->kind == MT_REF) {
        if (r->views) return false;
        /* A counted reference without pointer elements has no interior
         * trace edges. Keep the original count guards in the backend. */
        const MirType *element = mirType(m, type->element);
        if (site->inputs.len && (!mirIntegerWidth(element) || element->nominal)) return false;
    } else if (!mirIsView(type) || r->layouts[type->element].width) return false;
    bool *seen = arenaAllocZero(m->arena, fn->blocks.len * sizeof *seen);
    MirBlock **work = arenaAlloc(m->arena, fn->blocks.len * sizeof *work);
    work[0] = origin;
    seen[origin->id] = true;
    bool found = false;
    size_t count = 1;
    for (size_t pos = 0; pos < count; ++pos) {
        MirBlock *b = work[pos];
        if (!mirOutlives(fn, home, b->scope)) return false;
        bool exited = false;
        for (size_t k = pos ? 0 : index + 1; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (mirScopeExit(i) && i->data.arenaId == home) {
                exited = found = true;
                break;
            }
            if ((mirScopeEnter(i) && i->data.arenaId == home) ||
                i->opcode == MIR_VIEW || i->opcode == MIR_ENV ||
                (i->opcode == MIR_ADDR && !projection(i))) return false;
            if (i->opcode == MIR_CALL) {
                /* Scalar helpers may run between local reads and writes. */
                if (r->layouts[i->typeId].width) return false;
                for (size_t x = 0; x < i->inputs.len; ++x) {
                    const MirInst *arg = i->inputs.data[x];
                    if (mirType(m, arg->typeId)->kind != MT_BUILTIN) return false;
                }
            }
            if (i->opcode == MIR_STORE && r->layouts[i->typeId].width) {
                const MirProvenance *dst = mirProvenance(a, i->uid);
                if (i->place.kind != MP_LOCAL || !dst || !mirOutlives(fn, home, dst->bindingScope))
                    return false;
            }
        }
        if (exited) continue;
        if (b->term != MIR_JUMP && b->term != MIR_BRANCH) return false;
        MirBlock *next[] = {b->yes, b->no};
        for (size_t k = 0; k < (b->term == MIR_BRANCH ? 2u : 1u); ++k) {
            MirBlock *to = next[k];
            if (to == origin) return false;
            if (seen[to->id]) continue;
            seen[to->id] = true;
            work[count++] = to;
        }
    }
    return found;
}

/** @brief Prove that T2 could not collect any earlier array before the last issue.
 *
 * Every allocation in the unit is in main's first S1 block. Each
 * earlier binding must remain a direct, nonempty T2 root at every later
 * poll. Permit only integer size computations between the declarations.
 * After the final issue there are no more allocations or saved calls,
 * regardless of the number of iterations in the rest of the program. */
static bool entryArrays(MirAnalyses *a, const MirReclamation *r, MirBody *fn, const MirSet *local) {
    /* Bound both the root comparisons and the total alignment slack. */
    enum { MAX_ENTRY_ARRAYS = 4 };
    MirModule *m = a->moduleIR;
    if (!r->views || r->pools || r->multi || r->barriers || r->copies || r->calls ||
        r->externalOption || r->lazyRoots || r->sites > MAX_ENTRY_ARRAYS ||
        m->runnerSlots || !privateBody(fn)) return false;
    const MirInlineAdvice *advice = mirInlineAdvice(a, fn->id);
    if (advice->recursive || advice->sites) return false;
    MirBlock *entry = *(MirBlock **)vecAt(&fn->blocks, 0);
    if (entry->term != MIR_JUMP || entry->code.len != 1) return false;
    const MirInst *open = *(MirInst **)vecAt(&entry->code, 0);
    MirBlock *b = entry->yes;
    if (!mirScopeEnter(open) || open->data.arenaId != MIR_ROOT_REGION ||
        b->scope != MIR_ROOT_REGION) return false;
    const MirStorage *s = mirStorage(a, fn->id);
    if (s->scopes[MIR_ROOT_REGION] != MIR_STORAGE_LOCAL) return false;
    size_t roots[MAX_ENTRY_ARRAYS], count = 0;
    for (size_t k = 0; k < b->code.len; ++k) {
        const MirInst *i = *(MirInst **)vecAt(&b->code, k);
        const MirType *t = mirType(m, i->typeId);
        if (i->opcode != MIR_ALLOC) {
            if (!mirIntegerWidth(t)) return false;
            if (i->opcode == MIR_INT || i->opcode == MIR_UNARY || i->opcode == MIR_BINARY ||
                i->opcode == MIR_CAST || (i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL) ||
                (i->opcode == MIR_STORE && i->place.kind == MP_LOCAL && i->declaration && !i->data.join))
                continue;
            return false;
        }
        if (r->ops[i->uid] != MIR_GC_ARRAY || !mirIsView(t) || k + 1 == b->code.len) return false;
        const MirType *item = mirType(m, t->element);
        if (item->kind != MT_BUILTIN || item->nominal ||
            (!mirIntegerWidth(item) && strcmp(item->name, "f32") && strcmp(item->name, "f64"))) return false;
        MirArenaOperands row = s->operands[i->uid];
        if (row.count != 1 || row.args[0].ownerSlot || row.args[0].scope != MIR_ROOT_REGION) return false;
        const MirInst *bind = *(MirInst **)vecAt(&b->code, ++k);
        MirSet slot = local[bind->uid];
        const MirGcPoint *p = &r->points[i->uid];
        if (bind->opcode != MIR_STORE || bind->place.kind != MP_LOCAL || !bind->declaration ||
            bind->data.join || bind->value != i || bind->typeId != i->typeId || !mirSingle(slot) ||
            !p->roots || mirHas(p->pinned, slot->id)) return false;
        for (size_t x = 0; x < count; ++x)
            if (!mirHas(p->live, roots[x])) return false;
        roots[count++] = slot->id;
        if (count == r->sites) {
            const MirIncoming *in = mirPredecessors(m->arena, fn);
            return !in[entry->id].count && in[b->id].count == 1;
        }
    }
    return false;
}

/** @brief Choose a reclamation strategy from placement, root closure and trace layout evidence
 * for the entire module.
 *
 * Placement has already verified every local and forwarded operand. A
 * direct call must publish roots on every supplied Arena, even if the
 * callee merely forwards it. This includes different formals that may
 * resolve to the same physical Arena at run time.
 */
static MirReclamation *selectTier(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    MirReclamation *r = arenaAllocZero(m->arena, sizeof *r);
    size_t n = m->bodies.len, entry = SIZE_MAX;
    bool unsupported = false;
    for (size_t j = 0; j < n; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        if (!fn->dependency && !strcmp(fn->decl->name, "main")) entry = j;
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                const MirType *t = mirType(m, i->typeId);
                if (i->opcode == MIR_VIEW && mirIsView(t)) r->views = true;
                if (i->opcode != MIR_ALLOC) continue;
                ++r->sites;
                bool array = mirIsView(t) && i->inputs.len == 1;
                const MirType *target = t && t->kind == MT_REF ? mirType(m, t->element) : NULL;
                bool object = target && i->inputs.len <= 1 &&
                              (target->kind == MT_ARRAY || target->kind == MT_BUILTIN ||
                               mirRecord(m, t->element) || scalarSum(m, r, t->element));
                if ((!array && !object) || i->data.reuse || i->data.upgrade) {
                    unsupported = true;
                    continue;
                }
                if (!r->layouts) initLayouts(m, r);
                MirHeapMap *map = &r->heapMaps[t->element];
                if (array) r->views = true;
                if (i->inputs.len) {
                    if (!map->repeated) ++r->repeats;
                    map->repeated = true;
                    if (!r->node) r->node = t->element;
                    if (object) r->arrays = true;
                } else {
                    map->multiple |= map->single;
                    map->single = true;
                }
                /* A counted reference names the base of a block. It needs
                 * pool identity for roots and a repeated map for scanning. */
                if (object && !map->pool) {
                    if (!r->pools) r->node = t->element;
                    map->pool = ++r->pools;
                }
            }
        }
    }
    if (!r->sites) return decide(r, MIR_GC_NONE, "no-allocation");
#define GAP(why) return decide(r, MIR_GC_PENDING, why)
    if (unsupported) GAP("slot-layout");
    if (entry == SIZE_MAX || m->prologues.len || !staticRootsClosed(m, r)) GAP("external-roots");
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirHeapMap *slot = &r->heapMaps[id];
        if (!slot->pool && !slot->repeated) continue;
        if (slot->repeated && mirIsView(mirType(m, id))) GAP("nested-view-element");
        if (!traceLayout(m, r, id)) GAP("slot-layout");
        planHeapMap(r, id);
    }
    r->owners = arenaAllocZero(m->arena, m->instructionCount * sizeof *r->owners);
    r->ops = arenaAllocZero(m->arena, m->instructionCount * sizeof *r->ops);
    r->lastUse = arenaAllocZero(m->arena, m->instructionCount * sizeof *r->lastUse);
    size_t bulkSites = 0;
    MirBody *localBody = NULL;
    MirBlock *localBlock = NULL;
    const MirCallSite *spareCall = NULL;
    size_t localIndex = 0;
    bool compactFacts = true;
    bool idle = n == 1 && !mirInlineAdvice(a, entry)->hasLoop;
    for (size_t j = 0; j < n; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirDecl *d = fn->decl;
        if (d->abi != MIR_ABI_NATIVE || d->addressed || d->command || d->resourceHook ||
            d->resumes || d->yieldType || d->unchecked || fn->groups.len) GAP("execution");
        if (d->closure) {
            /* mirVerify checks that the first parameter borrows the exact
             * environment. Keep the full frame roots and T2 barriers. */
            if (!d->parameterTypes.len) GAP("execution");
            const MirType *self = mirType(m, *(const MirTypeId *)d->parameterTypes.data);
            const MirRecord *env = self && self->kind == MT_REF ? mirRecord(m, self->element) : NULL;
            if (!env || !env->closureEnv || r->views) GAP("execution");
            compactFacts = false;
        }
        if (!closedType(m, r, d->returnType)) GAP("result-layout");
        size_t roots = 0, wideLocals = 0;
        bool hasRoots = false, borrowed = false;
        uint64_t width = 0;
        for (size_t p = 0; p < fn->params.len; ++p) {
            MirTypeId id = ((MirParam *)vecAt(&fn->params, p))->typeId;
            if (!closedType(m, r, id)) GAP("parameter-layout");
            roots += r->layouts[id].width != 0;
            width += r->layouts[id].width;
        }
        const MirStorage *s = mirStorage(a, j);
        if (s->blocked) GAP("storage");
        for (size_t k = 1; k < s->scopeCount; ++k)
            if (s->scopes[k] == MIR_STORAGE_LOCAL && (j != entry || k != MIR_ROOT_REGION))
                r->multi = true;
        const MirAbiLayout *abi = mirAbiLayout(a, d->id);
        if (abi->blocked || abi->reuse) GAP("abi");
        if (j == entry && abi->firstParam) r->multi = true;
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            if (projection(b->value)) GAP("interior-address");
            bool bulkSeen = false;
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                if (!closedType(m, r, i->typeId)) {
                    MirReclamation *external = externalSlots(a, r);
                    if (external) return external;
                    GAP("value-layout");
                }
                /* Count possible root locations per frame. Counting all
                 * definitions overestimates the simultaneous live roots. */
                roots += r->layouts[i->typeId].width != 0;
                width += r->layouts[i->typeId].width;
                if (i->declaration && r->layouts[i->typeId].width > MIR_GC_EAGER_WIDTH)
                    ++wideLocals;
                MirInst *refs[] = {i->value, i->place.base, i->place.subscript, i->calleeValue};
                for (size_t x = 0; x < sizeof refs / sizeof *refs; ++x)
                    if (refs[x]) r->lastUse[refs[x]->uid] = l;
                if (projection(i->value) || projection(i->calleeValue) || projection(i->place.subscript))
                    GAP("interior-address");
                for (size_t x = 0; x < i->inputs.len; ++x) {
                    MirInst *arg = i->inputs.data[x];
                    if (projection(arg) &&
                        !(i->opcode == MIR_CALL && (plainCaptureArgument(m, r, fn, arg) ||
                            (localScalarElement(m, r, arg) && scalarImport(m, r, i, mirCallSite(m, i)))))) {
                        if (i->opcode != MIR_VIEW || x || !mirIsView(mirType(m, i->typeId)))
                            GAP("interior-address");
                        const MirInst *owner = slotOwner(m, arg, r);
                        if (owner) r->lastUse[owner->uid] = l;
                    }
                    r->lastUse[arg->uid] = l;
                }
                const MirInst *owner = slotOwner(m, i->place.base, r);
                if (projection(i->place.base)) {
                    if ((i->place.kind != MP_FIELD && i->place.kind != MP_INDEX) ||
                        (i->opcode != MIR_LOAD && i->opcode != MIR_STORE && i->opcode != MIR_ADDR))
                        GAP("interior-address");
                    /* An allocating RHS may poll between address formation and the store. */
                    if (owner) r->lastUse[owner->uid] = l;
                }
                if (b->value) r->lastUse[b->value->uid] = b->code.len;
                const MirType *t = mirType(m, i->typeId);
                bool ref = t && t->kind == MT_REF && r->heapMaps[t->element].pool;
                if (i->place.kind == MP_FIELD && i->place.base && i->place.key &&
                    !strcmp(i->place.key, "data") && mirIsView(mirType(m, i->place.base->typeId)) &&
                    !externalBytes(m, r, i)) GAP("view-data");
                /* &*p preserves the whole pool slot. A field/index address
                 * is never such a p (checked above), nor is a local/static
                 * address of a pool type admitted anywhere in this unit. */
                bool reborrow = ref && i->opcode == MIR_ADDR && i->place.kind == MP_DEREF &&
                                mirType(m, i->place.base->typeId)->element == t->element;
                if (ref && !reborrow && !projection(i) && i->opcode != MIR_ALLOC && i->opcode != MIR_NULL &&
                    i->opcode != MIR_LOAD && i->opcode != MIR_STORE && i->opcode != MIR_CALL && i->opcode != MIR_RESERVE)
                    GAP("unproven-slot");
                if (i->opcode == MIR_ALLOC) {
                    MirArenaOperands row = s->operands[i->uid];
                    if ((!ref && !mirIsView(t)) || row.count != 1) GAP("unplaced-site");
                    MirInst *next = l + 1 < b->code.len ? *(MirInst **)vecAt(&b->code, l + 1) : NULL;
                    bool direct = next && next->declaration && next->opcode == MIR_STORE && next->value == i;
                    if (r->sites == 1 && direct && b->scope == MIR_ROOT_REGION)
                        spareCall = privateLoopCall(a, r, fn, entry, i);
                    /* Require the physical home to exit before this block
                     * can be entered again. At most one allocation per
                     * block may count: independent loops compose without
                     * retaining several dead arrays until a common exit.
                     * One forwarded, shared or longer-lived allocation
                     * leaves the entire unit on its ordinary GC path. */
                    if (!ref && !r->pools && !bulkSeen && !row.args[0].ownerSlot &&
                        (r->sites == 1 || !r->layouts[t->element].width) &&
                        row.args[0].scope == b->scope && s->scopes[b->scope] == MIR_STORAGE_LOCAL) {
                        bulkSeen = true;
                        for (size_t x = l + 1; x < b->code.len; ++x) {
                            MirInst *end = *(MirInst **)vecAt(&b->code, x);
                            if (mirScopeExit(end) && end->data.arenaId == b->scope) {
                                if (r->sites == 1) {
                                    if (spareCall && singleScopeExit(a, r, fn, b, l, true))
                                        r->spareCall = spareCall;
                                    return decide(r, MIR_GC_IDLE, "array-bulk-exit");
                                }
                                ++bulkSites;
                                break;
                            }
                        }
                    }
                    if (!ref) {
                        /* A separately allocated epoch would accumulate in the
                         * Arena even after the array slot was reclaimed. */
                        const MirValidity *v = mirValidity(a, j);
                        if (v->tracked[t->element] && v->epoch[i->uid]) GAP("view-epoch");
                    }
                    hasRoots = true;
                    borrowed |= mirGcBorrowed(s, i);
                    r->ops[i->uid] = i->inputs.len ? MIR_GC_ARRAY : MIR_GC_NEW;
                    /* A sufficient idle case: straight-line fresh bindings
                     * held by the entry frame until its bulk exit. */
                    if (b->scope != MIR_ROOT_REGION || !direct) idle = false;
                    if (r->sites == 1 && direct && (b->scope != MIR_ROOT_REGION || spareCall)) {
                        localBody = fn;
                        localBlock = b;
                        localIndex = l;
                    }
                } else if (i->opcode == MIR_VIEW) {
                    if (!mirIsView(t) || !i->inputs.len) GAP("byte-view");
                    const MirInst *src = i->inputs.data[0];
                    r->owners[i->uid] = slotOwner(m, src, r);
                } else if (i->opcode == MIR_CALL && !mirProviderCall(i)) {
                    const MirCallSite *site = mirCallSite(m, i);
                    if (site->output || scalarImport(m, r, i, site)) continue;
                    Primitive op = mirMemoryOp(m, i);
                    if (op == PRIM_SIZE && !r->views) continue;
                    if (op == PRIM_SIZE) GAP("layout-query");
                    if (op && op != PRIM_COPY) GAP("memory-operation");
                    if (op == PRIM_COPY && r->views) {
                        const MirInst *dst = i->inputs.data[0];
                        const MirType *view = mirType(m, dst->typeId);
                        if (!mirIsView(view) || !traceLayout(m, r, view->element)) GAP("copy-layout");
                        if (r->layouts[view->element].width) {
                            r->ops[i->uid] = MIR_GC_COPY;
                            ++r->copies;
                        }
                        continue;
                    }
                    size_t to = mirCallee(m, i);
                    if (to >= n || to == entry || site->group || site->partition || site->deferScope)
                        GAP("opaque-call");
                    MirArenaOperands row = s->operands[i->uid];
                    if (row.count) {
                        const MirAbiLayout *callee = mirAbiLayout(a, site->declId);
                        if (!callee || callee->blocked || row.count != callee->firstParam)
                            GAP("unmapped-call");
                        r->ops[i->uid] = MIR_GC_SAVE;
                        hasRoots = true;
                        borrowed |= mirGcBorrowed(s, i);
                        ++r->calls;
                    }
                } else if (i->opcode == MIR_STORE) {
                    if (!i->declaration) idle = false;
                    if (i->place.kind == MP_DEREF && t->kind != MT_BUILTIN) GAP("whole-object-store");
                    if (owner && (i->place.kind == MP_FIELD || i->place.kind == MP_INDEX) && r->layouts[i->typeId].count) {
                        r->ops[i->uid] = MIR_GC_BARRIER;
                        r->owners[i->uid] = owner;
                        r->barriers += r->layouts[i->typeId].width;
                    }
                } else if (i->opcode == MIR_ADDR) {
                    /* A whole static slot has a stable address like a local.
                     * The unproven-slot check above still excludes pool types. */
                    if (!reborrow && i->place.kind != MP_LOCAL && i->place.kind != MP_GLOBAL && !projection(i))
                        GAP("interior-address");
                } else if (i->opcode == MIR_CAST && t && t->kind == MT_REF) GAP("pointer-cast");
                else if (i->opcode == MIR_ENV) {
                    const MirRecord *env = mirRecord(m, i->typeId);
                    if (!env || !env->closureEnv || !r->layouts[i->typeId].valid) GAP("environment");
                    compactFacts = false;
                } else if (mirProviderCall(i) || i->opcode == MIR_GAP)
                    GAP("operation");
            }
        }
        if (hasRoots && !r->views && wideLocals) {
            if (wideLocals > r->lazyRoots) r->lazyRoots = wideLocals;
            if (borrowed) {
                if (!r->retainRoots) r->retainRoots = arenaAllocZero(m->arena, n * sizeof(bool));
                r->retainRoots[j] = true;
            }
        }
        /* G5 uses fixed-size fact tables. A large body can still use
         * the full root set and unpruned write barriers. */
        if (roots > 128) compactFacts = false;
        if (width > UINT32_MAX) GAP("root-width");
    }
    /* The composed proof also requires all call, layout and epoch
     * checks above, including calls after the last allocation site. */
    if (bulkSites == r->sites) return decide(r, MIR_GC_IDLE, "array-bulk-exit");
    if (idle) return decide(r, MIR_GC_IDLE, "fresh-root-bindings");
    bool leaf = !r->views && r->pools == 1 && !r->arrays && !r->layouts[r->node].width &&
                mirType(m, r->node)->kind != MT_ARRAY;
    /* A finite acyclic sequence of calls cannot accumulate a backlog
     * across iterations. Keep direct Arena placement for those leaves. */
    if (leaf) {
        bool repeated = false;
        for (size_t j = 0; j < n; ++j) {
            const MirInlineAdvice *info = mirInlineAdvice(a, j);
            repeated |= info->hasLoop || info->recursive;
        }
        if (!repeated) return decide(r, MIR_GC_IDLE, "acyclic-leaf");
    }
    /* Reproduce the pre-G5 protocol for differential tests. */
    const char *baseline = getenv("EXTC_MIR_GC_BASELINE");
    if (compactFacts && (!baseline || strcmp(baseline, "1"))) {
        if (localBody && singleScopeExit(a, r, localBody, localBlock, localIndex, spareCall != NULL)) {
            const MirInst *site = *(MirInst **)vecAt(&localBlock->code, localIndex);
            r->countedExit = site->inputs.len && mirType(m, site->typeId)->kind == MT_REF;
            r->spareCall = spareCall;
            return decide(r, MIR_GC_IDLE, spareCall ? "call-bulk-exit" : "scope-bulk-exit");
        }
        const MirSet *local = mirInferGcFacts(a, r);
        if (entryArrays(a, r, vecAt(&m->bodies, entry), local)) {
            r->entryArrays = true;
            return decide(r, MIR_GC_IDLE, "entry-arrays");
        }
        if (localBody) {
            const MirInst *site = *(MirInst **)vecAt(&localBlock->code, localIndex);
            if (r->points[site->uid].localBound) return decide(r, MIR_GC_IDLE, "bounded-loop-exit");
        }
        MirGcTier tier = mirRefineTier(a, r);
        if (tier == MIR_GC_IDLE) return decide(r, tier, "anchored-first-writes");
        if (tier == MIR_GC_EVENT) {
            /* Counting can dominate a low-survival T2 workload. Enable it
             * automatically only for repeated, otherwise bulk-only leaves.
             * An explicit request never bypasses the proof above. */
            const char *event = getenv("EXTC_MIR_GC_T1");
            bool automatic = leaf && mirInlineAdvice(a, entry)->hasLoop;
            if (event ? !strcmp(event, "1") : automatic)
                return decide(r, tier, "bounded-holder-dag");
        }
    }
    /* A leaf may be replaced indefinitely in a caller-owned slot.
     * If holder counting is unavailable, sweep even a pointer-free pool. */
    return decide(r, MIR_GC_SWEEP, r->multi ? "nested-regions" : "closed-single-region");
#undef GAP
}

/** @brief Recognize a direct load from the specified resolved local.
 *
 * An Arena-only unit can still recycle a private record when a block
 * unconditionally replaces its only surviving binding. At the next visit
 * there must be no way to observe the previous object during initialization.
 * A self edge is harmless; following or exporting it would not be.
 */
static bool localRead(const MirInst *i, const char *name) {
    return i && i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL && !strcmp(i->place.key, name);
}

/** @brief Match the allocation itself or a read through either binding in its private
 * replacement chain. */
static bool privateValue(const MirInst *v, const MirInst *site, const char *tmp, const char *dst) {
    return v == site || localRead(v, tmp) || localRead(v, dst);
}

/** @brief Prove that recycling this record at the next replacement cannot be observed by
 * another reference. */
static bool privateReplacement(MirModule *m, MirBody *fn, MirBlock *block, size_t at) {
    MirInst **code = (MirInst **)block->code.data;
    MirInst *site = code[at], *bind = code[at+1], *replace = NULL;
    if (bind->opcode != MIR_STORE || !bind->declaration || bind->place.kind != MP_LOCAL ||
        bind->value != site || bind->data.join) return false;
    const char *tmp = bind->place.key;
    for (size_t k = at+2; k < block->code.len; ++k) {
        MirInst *i = code[k];
        if (i->opcode == MIR_STORE && i->place.kind == MP_LOCAL && !i->declaration &&
            !i->data.join && localRead(i->value, tmp)) {
            replace = i;
            break;
        }
    }
    if (!replace) return false;
    const char *dst = replace->place.key;
    if (!strcmp(tmp, dst)) return false;
    bool declared = false;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (privateValue(b->value, site, tmp, dst)) return false;
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind == MP_LOCAL &&
                (!strcmp(i->place.key, tmp) || !strcmp(i->place.key, dst))) {
                if (i->opcode != MIR_LOAD && i->opcode != MIR_STORE) return false;
                if (i->data.join) return false;
                if (i->opcode == MIR_STORE && i != bind && i != replace) {
                    if (!i->declaration || strcmp(i->place.key, dst)) return false;
                    declared = true;
                }
                if (i->opcode == MIR_LOAD && b == block &&
                    (k < at || (k < replace->id && !strcmp(i->place.key, dst)))) return false;
            }
            if (privateValue(i->calleeValue, site, tmp, dst) ||
                privateValue(i->place.subscript, site, tmp, dst)) return false;
            for (size_t x = 0; x < i->inputs.len; ++x)
                if (privateValue(i->inputs.data[x], site, tmp, dst)) return false;
            bool base = privateValue(i->place.base, site, tmp, dst);
            bool value = privateValue(i->value, site, tmp, dst);
            if (base) {
                if (i->place.base == site || i->place.kind != MP_FIELD) return false;
                if (i->opcode == MIR_STORE && value) {
                    if (!localRead(i->value, i->place.base->place.key)) return false;
                } else if ((i->opcode != MIR_LOAD && i->opcode != MIR_STORE) ||
                           mirType(m, i->typeId)->kind != MT_BUILTIN) return false;
            } else if (value && i != bind && i != replace) return false;
        }
    }
    return declared;
}

/** @brief Check that a reference points to the selected node type of a managed pool. */
static bool poolRef(MirModule *m, MirTypeId id, MirTypeId node) {
    const MirType *t = mirType(m, id);
    return t && t->kind == MT_REF && t->element == node;
}

/** @brief Verify an unbroken projection chain back to the same local's inline storage.
 *
 * Every link must select inline storage within the same local. A
 * pointer loaded from a field does not inherit the container's identity.
 */
static bool inlineRoot(MirModule *m, const MirReclamation *r, const MirInst *i) {
    if (i->place.kind != MP_FIELD && i->place.kind != MP_INDEX) return false;
    const MirInst *v = i->place.base;
    if (v && i->opcode == MIR_LOAD) {
        const MirType *t = mirType(m, v->typeId);
        if (t->kind == MT_ARRAY || t->kind == MT_RECORD)
            return r->layouts[v->typeId].width != 0;
    }
    while (projection(v)) v = v->place.base;
    if (!v || v->opcode != MIR_ADDR || v->place.kind != MP_LOCAL) return false;
    MirTypeId id = mirType(m, v->typeId)->element;
    return r->layouts[id].width && !poolRef(m, id, r->node) && id != r->node;
}

/** @brief Check whether all live references at main-loop polls can be described by external
 * slots and local roots.
 *
 * Only main polls, at a block entry with no outstanding SSA temporaries.
 * Helpers may move references between registered external slots, locals and
 * a returned option, but cannot allocate or re-enter main. No suspended
 * caller, interior node address or untracked aggregate may hide a root.
 */
static MirReclamation *externalSlots(MirAnalyses *a, const MirReclamation *prior) {
    MirModule *m = a->moduleIR;
    /* Reuse the single-pool, static-root and heap-layout checks that
     * precede the first unsupported local value in selectTier. */
    if (prior->pools != 1 || prior->repeats) return NULL;
    MirTypeId node = prior->node;
    const MirRecord *record = mirRecord(m, node);
    if (!traceableRecord(m, node, record)) return NULL;
    for (size_t k = 0; k < record->count; ++k) {
        MirTypeId id = record->fields[k].type;
        if (!poolRef(m, id, node) && mirType(m, id)->kind != MT_BUILTIN) return NULL;
    }
    MirReclamation *r = arenaAllocZero(m->arena, sizeof *r);
    r->sites = prior->sites;
    r->node = node;
    r->pools = 1;
    r->globals = prior->globals;
    initLayouts(m, r);
    r->heapMaps[node] = (MirHeapMap){.pool=1, .single=true};
    if (!traceLayout(m, r, node)) return NULL;
    planHeapMap(r, node);
    for (size_t id = 1; id < m->types.len; ++id) {
        if (poolRef(m, id, node) && !traceLayout(m, r, id)) return NULL;
        const MirEnum *e = mirEnum(m, id);
        if (!e || !e->hasRefs) continue;
        if (r->externalOption || e->count != 2 || e->variants[0].count ||
            e->variants[1].count != 1 || !poolRef(m, e->variants[1].payloadTypes[0], node))
            return NULL;
        r->externalOption = id;
    }
    if (!r->externalOption || !traceLayout(m, r, r->externalOption)) return NULL;
    /* Close inline layouts over their parents independently of declaration
     * order. A view is not inline storage: only elemPut can publish to it. */
    bool changed;
    do {
        changed = false;
        for (size_t id = 1; id < m->types.len; ++id) {
            if (r->layouts[id].visited) continue;
            const MirType *t = mirType(m, id);
            const MirRecord *rec = mirRecord(m, id);
            bool holds = t->kind == MT_ARRAY && r->layouts[t->element].width;
            for (size_t k = 0; rec && k < rec->count; ++k)
                holds |= r->layouts[rec->fields[k].type].width != 0;
            if (!holds) continue;
            if (!traceLayout(m, r, id)) return NULL;
            changed = true;
        }
    } while (changed);
    r->ops = arenaAllocZero(m->arena, m->instructionCount * sizeof *r->ops);
    r->owners = arenaAllocZero(m->arena, m->instructionCount * sizeof *r->owners);
    bool put = false;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirDecl *d = fn->decl;
        bool entry = !fn->dependency && !strcmp(d->name, "main");
        if (d->addressed || d->closure || d->resumes || d->command || d->yieldType ||
            d->abi != MIR_ABI_NATIVE || fn->groups.len) return NULL;
        uint64_t width = 0;
        const MirStorage *s = mirStorage(a, j);
        if (s->blocked) return NULL;
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                bool ref = poolRef(m, i->typeId, node);
                if (entry && i->declaration) {
                    width += r->layouts[i->typeId].width;
                    if (width > UINT32_MAX) return NULL;
                }
                if (i->typeId == node || i->opcode == MIR_GAP || mirProviderCall(i) || i->opcode == MIR_ENV) return NULL;
                if (i->opcode == MIR_ADDR && i->place.base &&
                    poolRef(m, i->place.base->typeId, node)) return NULL;
                if (i->opcode == MIR_ALLOC) {
                    if (!entry || !ref || l || s->targets[i->uid] != MIR_ROOT_REGION) return NULL;
                    r->ops[i->uid] = MIR_GC_NEW;
                } else if (i->opcode == MIR_CALL) {
                    const MirCallSite *call = mirCallSite(m, i);
                    if (call->group || call->partition || call->deferScope) return NULL;
                    if (call->output) continue;
                    Primitive op = mirMemoryOp(m, i);
                    if (op) {
                        if (op != PRIM_PUT && op != PRIM_TAKE && op != PRIM_DROP &&
                            op != PRIM_SIZE && op != PRIM_VIEW && op != PRIM_BYTE_VIEW) return NULL;
                        if (ref && op != PRIM_TAKE) return NULL;
                        if (op == PRIM_PUT || op == PRIM_TAKE || op == PRIM_DROP) {
                            const MirInstance *inst = mirInstance(m, call->declId);
                            if (!inst || !inst->arguments.len ||
                                !poolRef(m, *(MirTypeId *)inst->arguments.data, node)) return NULL;
                            put |= op == PRIM_PUT;
                        }
                    } else if (mirForeign(m, i)) {
                        const MirBoundary *c = mirForeign(m, i);
                        if (!c->library || strcmp(c->library, "extc-buf") || ref) return NULL;
                    } else {
                        size_t to = mirCallee(m, i);
                        if (to >= m->bodies.len ||
                            !strcmp(((MirBody *)vecAt(&m->bodies, to))->decl->name, "main")) return NULL;
                    }
                } else if (i->opcode == MIR_STORE && r->layouts[i->typeId].width) {
                    if (i->place.kind == MP_LOCAL || inlineRoot(m, r, i)) continue;
                    if (!ref || i->place.kind != MP_FIELD || !i->place.base ||
                        !poolRef(m, i->place.base->typeId, node)) return NULL;
                    ++r->barriers;
                    r->ops[i->uid] = MIR_GC_BARRIER;
                    r->owners[i->uid] = i->place.base;
                } else if (ref && i->opcode != MIR_NULL && i->opcode != MIR_PAYLOAD &&
                           !(i->opcode == MIR_LOAD && (i->place.kind == MP_LOCAL || inlineRoot(m, r, i) ||
                             (i->place.kind == MP_FIELD && i->place.base &&
                              poolRef(m, i->place.base->typeId, node))))) return NULL;
            }
        }
    }
    return put ? decide(r, MIR_GC_SWEEP, "external-reference-slots") : NULL;
}

/** @brief Select the unit-wide protocol and record any proven private storage and barrier
 * specializations. */
MirReclamation *mirInferReclamation(MirAnalyses *a) {
    MirReclamation *r = selectTier(a);
    /* A bare target has no slab registry, VM or scheduling clock. Replan
     * every such site with the verified general protocol. Do not retain any
     * closed-protocol maps, assumptions or specialized ownership edges. */
    if (a->moduleIR->freestanding && (r->tier == MIR_GC_SWEEP || r->tier == MIR_GC_EVENT)) {
        size_t sites = r->sites;
        *r = (MirReclamation){.sites = sites, .tier = MIR_GC_PENDING, .reason = "target-storage"};
    }
    if (r->tier != MIR_GC_PENDING) return r;
    /* The common closed protocols need no second dataflow pass. For a
     * general unit use the real storage and call contracts, never the
     * additional assumptions of the diagnostic boundary model. */
    GcPlan *plan = mirGcPlan(a);
    if (!mirVerifyGcPlan(a, plan)) {
        r->planError = "inconsistent production GC plan";
        return r;
    }
    r->plan = plan;
    MirModule *m = a->moduleIR;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirStorage *s = mirStorage(a, j);
        if (s->blocked) continue;
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            if (b->scope == MIR_ROOT_REGION) continue;
            for (size_t l = 0; l+1 < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                if (i->opcode != MIR_ALLOC || i->inputs.len || i->data.reuse || i->data.upgrade ||
                    i->data.payload || s->targets[i->uid] != MIR_ROOT_REGION) continue;
                const MirType *t = mirType(m, i->typeId);
                if (t->kind != MT_REF || !traceableRecord(m, t->element, mirRecord(m, t->element)) ||
                    !privateReplacement(m, fn, b, l)) continue;
                if (!r->privateSlots) r->privateSlots = arenaAllocZero(m->arena, m->instructionCount);
                r->privateSlots[i->uid] = fn->decl->resumes ? 2 : 1;
            }
        }
    }
    mirPlanJoint(a, r);
    return r;
}
