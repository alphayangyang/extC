#include "emit_internal.h"

/* The runtime is compiled
 * against the emitted type, so host offsets never enter the protocol. */
#include <stdlib.h>
#include "reclaim.h"
#include "rt_reclaim.inc"
#include "rt_reclaim_frames.inc"
#include "rt_reclaim_shared.inc"

/* A path through nested fixed arrays is a row-major run. Only the
 * generated loop index changes, never the size of the emitted code. */
/** @brief Write a trace path through fields and repeated array elements. */
void mcTraceSuffix(Buf *out, const MirTracePath *path, bool indirect) {
    size_t stride = path->repeat;
    for (size_t k = 0; k < path->length; ++k) {
        const char *op = k == 0 && indirect ? "->" : ".";
        if (!path->extents[k]) bufPrintf(out, "%sm%zu", op, path->fields[k]);
        else {
            stride /= path->extents[k];
            if (path->repeat == 1) bufPrintf(out, "%sdata[0]", op);
            else bufPrintf(out, "%sdata[(gi / %zu) %% %zu]", op, stride, path->extents[k]);
        }
    }
    if (path->view) bufPuts(out, ".gc_base");
}

/* The model is retained for differential tests and quota experiments. */
/** @brief Test whether compilation explicitly requests the model collector. */
bool mcGcModel(void) {
    const char *v = getenv("EXTC_MIR_GC_MODEL");
    return v && !strcmp(v, "1");
}

/** @brief Generate a target-side offset for a traced pointer field. */
static void heapOffset(Buf *out, const char *type, const MirTracePath *p, size_t index) {
    if (!p->length) { /* array of references */
        bufPutc(out, '0');
        return;
    }
    bufPrintf(out, "offsetof(%s, ", type);
    size_t stride = p->repeat;
    for (size_t j = 0; j < p->length; ++j) {
        if (j) bufPutc(out, '.');
        if (p->extents[j]) {
            stride /= p->extents[j];
            bufPrintf(out, "data[%zu]", index / stride % p->extents[j]);
        } else bufPrintf(out, "m%zu", p->fields[j]);
    }
    if (p->view) bufPuts(out, ".gc_base");
    bufPutc(out, ')');
}

/* Binary dispatch on the flattened reference ordinal. All offset expressions
 * are target-C constants. Each array dimension contributes its own ABI stride,
 * including padding in wrapper records between two dimensions. */
static void indexedOffset(Buf *out, const char *type, const MirTracePath *paths,
                          size_t count, size_t first) {
    if (count > 1) {
        size_t half = count / 2, mid = first;
        for (size_t k = 0; k < half; ++k) mid += paths[k].repeat;
        bufPrintf(out, "if (k < %zu) {\n", mid);
        indexedOffset(out, type, paths, half, first);
        bufPuts(out, "} else {\n");
        indexedOffset(out, type, paths + half, count - half, mid);
        bufPuts(out, "}\n");
        return;
    }
    bufPuts(out, "return ");
    heapOffset(out, type, paths, 0);
    size_t stride = paths->repeat;
    for (size_t j = 0; j < paths->length; ++j) {
        size_t extent = paths->extents[j];
        if (extent <= 1) continue;
        stride /= extent;
        bufPrintf(out, " + ((k - %zu) / %zu %% %zu) * (", first, stride, extent);
        heapOffset(out, type, paths, stride);
        bufPuts(out, " - ");
        heapOffset(out, type, paths, 0);
        bufPutc(out, ')');
    }
    bufPuts(out, ";\n");
}

/* Only heap maps need a persistent offset array. Compute each offset in
 * target C, including padding between nested records and array elements. */
static void heapDescriptor(Buf *out, size_t id, const char *type, const MirTraceLayout *layout,
                           const MirHeapMap *map) {
    bufPrintf(out, "_Static_assert(_Alignof(%s) <= 8 && sizeof(%s) <= UINT32_MAX, "
                   "\"GC slot ABI\");\n", type, type);
    if (map->encoding == MIR_MAP_EMPTY) return;
    if (map->encoding == MIR_MAP_INDEXED) {
        bufPrintf(out, "static size_t gc_offset%zu(uint32_t k) {\n", id);
        indexedOffset(out, type, layout->paths, layout->count, 0);
        bufPuts(out, "}\n");
        if (map->single)
            bufPrintf(out, "static const ExtcRcType gc_type%zu = {.nptr=%zu, .stride=sizeof(%s), "
                           ".elements=1, .offsetAt=gc_offset%zu};\n", id, layout->width, type, id);
        if (map->repeated)
            bufPrintf(out, "static const ExtcRcType gc_repeat%zu = {.nptr=%zu, .stride=sizeof(%s), "
                           ".offsetAt=gc_offset%zu};\n", id, layout->width, type, id);
        return;
    }
    if (map->encoding == MIR_MAP_RUN) {
        /* Exactly one non-unit array dimension. Derive field offset and
         * element stride from the target ABI, even with wrapper records. */
        const MirTracePath *p = layout->paths;
        bufPrintf(out, "static const uint32_t gc_offsets%zu[] = {", id);
        heapOffset(out, type, p, 0);
        bufPrintf(out, "};\nstatic const ExtcRcType gc_type%zu = {.nptr=1, .off=gc_offsets%zu, .stride=", id, id);
        heapOffset(out, type, p, 1);
        bufPuts(out, " - ");
        heapOffset(out, type, p, 0);
        bufPrintf(out, ", .elements=%zu};\n", layout->width);
        return;
    }
    bufPrintf(out, "static const uint32_t gc_offsets%zu[] = {\n", id);
    for (size_t k = 0; k < layout->count; ++k) {
        const MirTracePath *p = &layout->paths[k];
        for (size_t i = 0; i < p->repeat; ++i) {
            bufPuts(out, "    ");
            heapOffset(out, type, p, i);
            bufPuts(out, ",\n");
        }
    }
    bufPuts(out, "};\n");
    if (map->encoding == MIR_MAP_SEGMENTED)
        bufPrintf(out, "static const ExtcRcType gc_type%zu = {.nptr=%zu, .off=gc_offsets%zu, "
                       ".stride=sizeof(%s), .elements=1};\n", id, layout->width, id, type);
    else if (map->single)
        bufPrintf(out, "static const ExtcRcType gc_type%zu = {.nptr=%zu, .off=gc_offsets%zu};\n",
                  id, layout->width, id);
    if (map->repeated)
        bufPrintf(out, "static const ExtcRcType gc_repeat%zu = {.nptr=%zu, .off=gc_offsets%zu, .stride=sizeof(%s)};\n",
                  id, layout->width, id, type);
}

/* Dispatch by reference ordinal. A fixed array contributes one path,
 * regardless of its length. No offset table or expanded snapshot. */
/** @brief Translate a repeated root path into a flat slot number. */
static void rootOrdinal(Buf *out, const MirTracePath *path, size_t count, size_t first) {
    if (count > 1) {
        size_t half = count / 2, mid = first;
        for (size_t k = 0; k < half; ++k) mid += path[k].repeat;
        bufPrintf(out, "        if (index < %zu) {\n", mid);
        rootOrdinal(out, path, half, first);
        bufPuts(out, "        } else {\n");
        rootOrdinal(out, path + half, count - half, mid);
        bufPuts(out, "        }\n");
        return;
    }
    if (path->repeat > 1) bufPrintf(out, "        size_t gi = index - %zu;\n", first);
    bufPuts(out, "        return ");
    if (path->option) {
        bufPuts(out, "node");
        mcTraceSuffix(out, path, true);
        bufPuts(out, ".tag == 1 ? ");
    }
    bufPuts(out, "(void *)node");
    mcTraceSuffix(out, path, true);
    if (path->option) bufPuts(out, ".data.v1.f0 : NULL");
    bufPuts(out, ";\n");
}

/* A flat reference array needs one layout dispatch per slice. Read four
 * typed slots at once so an empty group avoids four mark decisions. */
/** @brief Generate incremental traversal of wide root sets. */
static void emitWideSeed(Buf *out, MirModule *m, const MirReclamation *gc) {
    bufPuts(out, "static inline void gc_seed_value(ExtcRcRegion *, void *);\n"
                 "static inline size_t gc_wide_seed(ExtcRcRegion *r, GcRoot slot, size_t start, size_t limit, size_t *width) {\n"
                 "    switch (slot.type) {\n");
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirTraceLayout *layout = &gc->layouts[id];
        if (layout->width <= MIR_GC_EAGER_WIDTH || layout->count != 1) continue;
        const MirTracePath *path = layout->paths;
        if (path->length != 1 || !path->extents[0] || path->view || path->option) continue;
        bufPrintf(out, "    case %zu: {\n"
                       "        const t%zu *node = slot.address; *width = %zu;\n"
                       "        size_t n = *width - start, j = start;\n"
                       "        if (n > limit) n = limit;\n"
                       "        for (; start + n - j >= 4; j += 4) {\n"
                       "            if ((uintptr_t)node->data[j] | (uintptr_t)node->data[j+1] |\n"
                       "                (uintptr_t)node->data[j+2] | (uintptr_t)node->data[j+3])\n"
                       "                for (size_t k = 0; k < 4; ++k) gc_seed_value(r, (void *)node->data[j+k]);\n"
                       "        }\n"
                       "        for (; j < start + n; ++j) gc_seed_value(r, (void *)node->data[j]);\n"
                       "        return n;\n    }\n", id, id, layout->width);
    }
    bufPuts(out, "    default: {\n"
                 "        size_t n = 0;\n"
                 "        do { gc_seed_value(r, gc_root_at(slot, start + n, width)); ++n; }\n"
                 "        while (n < limit && start + n < *width);\n"
                 "        return n;\n    }\n    }\n}\n");
}

/** @brief Bind the shared collector to target-specific layouts. */
static void emitSharedCollector(Buf *out, MirModule *m, const MirReclamation *gc, const char **types) {
    /* All MIR regions use the home class. Stack roots may contain pointers
     * even when every allocation in the unit has an empty heap map. */
    const int32_t noScan = 2; /* EXTC_RC_REGCLS_NOSCAN */
    bool leaves = true;
    for (size_t id = 1; id < m->types.len; ++id)
        if ((gc->heapMaps[id].pool || gc->heapMaps[id].repeated) && gc->layouts[id].width) leaves = false;
    bufPuts(out, "#define EXTC_RC_HOST_REGISTRY 1\n");
    if (gc->indexed) bufPuts(out, "#define EXTC_RC_INDEXED_MAP 1\n");
    if (gc->fixed) bufPuts(out, "#define EXTC_RC_FIXED_REPEAT 1\n");
    if (gc->multi) bufPuts(out, "#define EXTC_RC_SEGMENT_UNLINK 1\n");
    bool event = gc->tier == MIR_GC_EVENT;
    if (!event && gc->multi) bufPuts(out, "#ifndef EXTC_RC_RECYCLE_SLAB\n#define EXTC_RC_RECYCLE_SLAB 1\n#endif\n");
    /* T2 bounds admission across both phases. Allow explicit detect-only builds. */
    if (!event) bufPuts(out, "#ifndef EXTC_RC_ROUND_CAP_ENFORCE\n"
                             "#define EXTC_RC_ROUND_CAP_ENFORCE 1\n#endif\n");
    reclaimEmitRuntime(m->arena, out, !event, getenv("EXTC_RC_TIME") != NULL, event, 0, 0, -1,
                       leaves ? &noScan : NULL, leaves ? 1 : 0);
    bufPrintf(out, "enum { GC_CROSS = %d, GC_ROOT_LIMIT = %d };\n", gc->multi, gc->arrays ? 4096 : 256);
    for (size_t id = 1; id < m->types.len; ++id)
        if (gc->heapMaps[id].pool || gc->heapMaps[id].repeated)
            heapDescriptor(out, id, types[id], &gc->layouts[id], &gc->heapMaps[id]);
    if (event) {
        bufPrintf(out, "enum { GC_HOLDER_BOUND = %zu };\n", gc->eventBound);
        bufPrintf(out, "_Static_assert(EXTC_RC_HOLD_SAT > %zu, \"holder saturation\");\n", gc->eventBound);
        bufPutn(out, (const char *)extc_rt_reclaim_shared, extc_rt_reclaim_shared_len);
        return;
    }
    if (gc->externalOption) {
        bufPuts(out, "static inline void gc_pin(void *slot, void *value) {\n"
                     "    void *old;\n"
                     "    if (!extc_rc_pinPut((void **)slot, value, &old))\n"
                     "        trap_text(\"<mir-gc>\", 0, \"external root registration failed\");\n"
                     "    extc_rc_shade(value); extc_rc_inc(value);\n"
                     "    if (old) { extc_rc_shade(old); extc_rc_dec(old); }\n"
                     "}\n");
    }
    bufPuts(out, "static void *gc_root_at(GcRoot slot, size_t index, size_t *width) {\n"
                 "    (void)index; switch (slot.type) {\n"
                 "    case 0: { void *v; memcpy(&v, slot.address, sizeof v); *width = 1; return v; }\n");
    if (gc->externalOption)
        bufPrintf(out, "    case %zu: { const t%zu *opt = slot.address; *width = 1;\n"
                       "        return opt->tag == 1 ? (void *)opt->data.v1.f0 : NULL; }\n",
                  gc->externalOption, gc->externalOption);
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirTraceLayout *layout = &gc->layouts[id];
        if (!layout->count || !layout->paths[0].length) continue;
        bufPrintf(out, "    case %zu: {\n        const t%zu *node = slot.address; *width = %zu;\n",
                  id, id, layout->width);
        rootOrdinal(out, layout->paths, layout->count, 0);
        bufPuts(out, "    }\n");
    }
    bufPuts(out, "    default: trap_text(\"<mir-gc>\", 0, \"unknown root layout\");\n    }\n}\n");
    if (gc->lazyRoots && !event) emitWideSeed(out, m, gc);
    bufPutn(out, (const char *)extc_rt_reclaim_shared, extc_rt_reclaim_shared_len);
}

/** @brief Embed the collector selected by the verified reclamation plan. */
void mcEmitCollector(Buf *out, MirModule *m, const MirReclamation *gc, const char **types) {
    if (gc->tier == MIR_GC_SWEEP && !mcGcModel()) {
        bufPuts(out, "#define EXTC_MIR_ROOTS 1\n");
        if (gc->calls) bufPuts(out, "#define EXTC_MIR_FRAME_SEEDS 1\n");
        if (gc->externalOption) bufPuts(out, "#define EXTC_MIR_PIN_SEEDS 1\n");
        if (gc->retainRoots) bufPuts(out, "#define EXTC_MIR_RETAIN_ROOTS 1\n");
        if (gc->lazyRoots && gc->calls) bufPuts(out, "#define EXTC_MIR_FRAME_TAILS 1\n");
        if (gc->lazyRoots) bufPrintf(out, "#define EXTC_MIR_WIDE_SEEDS %zuu\n", gc->lazyRoots);
        if (gc->calls || gc->externalOption || gc->lazyRoots)
            bufPuts(out, "#define EXTC_MIR_DEFER_SEEDS 1\n");
    }
    bufPutn(out, (const char *)extc_rt_reclaim_frames, extc_rt_reclaim_frames_len);
    if (gc->tier == MIR_GC_EVENT || !mcGcModel()) {
        emitSharedCollector(out, m, gc, types);
        return;
    }
    bool segmented = false;
    for (size_t id = 1; id < m->types.len; ++id)
        if (gc->heapMaps[id].pool && gc->layouts[id].width > 8) segmented = true;
    bufPrintf(out, "enum { GC_CROSS = %d, GC_POOLS = %zu, GC_SEGMENTED = %d, GC_ROOT_LIMIT = %d };\n",
              gc->multi, gc->pools, segmented, gc->arrays ? 4096 : 256);
    bufPuts(out, "static const struct { size_t type, size, width; } gc_layout[GC_POOLS] = {\n");
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirTraceLayout *layout = &gc->layouts[id];
        if (gc->heapMaps[id].pool)
            bufPrintf(out, "    [%zu] = {%zu, sizeof(%s), %zu},\n",
                      gc->heapMaps[id].pool - 1, id, types[id], layout->width);
    }
    bufPuts(out, "};\n");
    bufPutn(out, (const char *)extc_rt_reclaim, extc_rt_reclaim_len);
    bufPuts(out, "\nstatic inline void gc_trace(struct GcRegion *g, size_t type, const void *raw, "
                 "size_t begin, size_t end) {\n"
                 "    (void)g; (void)raw; (void)begin; (void)end;\n    switch (type) {\n");
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirTraceLayout *layout = &gc->layouts[id];
        if (gc->heapMaps[id].pool)
            bufPrintf(out, "    _Static_assert(_Alignof(%s) <= _Alignof(GcSlot), \"slot alignment\");\n", types[id]);
        if (!layout->count || !layout->paths[0].length) continue;
        bufPrintf(out, "    case %zu: {\n        const t%zu *node = raw;\n", id, id);
        size_t at = 0;
        for (size_t k = 0; k < layout->count; ++k) {
            const MirTracePath *path = &layout->paths[k];
            if (path->repeat > 1)
                bufPrintf(out, "        for (size_t gi = begin > %zu ? begin - %zu : 0; "
                          "gi < %zu && gi + %zu < end; ++gi)\n            ", at, at, path->repeat, at);
            else bufPrintf(out, "        if (begin <= %zu && end > %zu) ", at, at);
            bufPuts(out, "gc_visit(g, node");
            mcTraceSuffix(out, path, true);
            bufPuts(out, ");\n");
            at += path->repeat;
        }
        bufPuts(out, "        break;\n    }\n");
    }
    bufPuts(out, "    default: trap_text(\"<mir-gc>\", 0, \"unknown trace layout\");\n    }\n}\n");
}

static void rootLocation(Buf *list, const MirReclamation *gc, MirTypeId id, char prefix,
                         size_t index, bool indirect, size_t *count, size_t *width) {
    const MirTraceLayout *layout = &gc->layouts[id];
    if (gc->externalOption && id == gc->externalOption) {
        bufPrintf(list, "%s{%s%c%zu, %zu}", (*count)++ ? ", " : "", indirect ? "" : "&", prefix, index, id);
        ++*width;
        return;
    }
    if (!layout->width) return;
    if (!layout->paths[0].length && layout->paths[0].view)
        bufPrintf(list, "%s{&%c%zu%sgc_base, 0}", (*count)++ ? ", " : "", prefix, index,
                  indirect ? "->" : ".");
    else bufPrintf(list, "%s{%s%c%zu, %zu}", (*count)++ ? ", " : "", indirect ? "" : "&",
              prefix, index, layout->paths[0].length ? id : (size_t)0);
    *width += layout->width;
}

/** @brief Generate traversal over the reference slots of an aggregate. */
void mcTraceLoop(Buf *out, const MirTracePath *path) {
    if (path->repeat > 1)
        bufPrintf(out, "    for (size_t gi = 0; gi < %zu; ++gi)\n    ", path->repeat);
}

/* vRhs is already a snapshot. Update every edge before the single C
 * assignment, without loading any old fields after they are overwritten. */
/** @brief Generate planned write barriers for a store. */
void mcEmitBarriers(Buf *out, MirModule *m, const MirReclamation *gc, const MirInst *i, const char *loc) {
    const MirTraceLayout *layout = &gc->layouts[i->typeId];
    /* For one direct reference, prove the two shades and foreign edge
     * maintenance independently. A registered outgoing edge always uses
     * the full update protocol, even if the new target is null. */
    MirShade action = mirSharedBarrier(gc->points ? &gc->points[i->uid] : NULL);
    if (action != MIR_SHADE_FULL && !mcGcModel()) {
        if (action == MIR_SHADE_OLD) bufPrintf(out, "    extc_rc_shade((void *)%s);\n", loc);
        if (action == MIR_SHADE_NEW) bufPrintf(out, "    extc_rc_shade((void *)v%zu);\n", i->value->uid);
        return;
    }
    for (size_t k = 0; k < layout->count; ++k) {
        const MirTracePath *path = &layout->paths[k];
        mcTraceLoop(out, path);
        const MirInst *owner = gc->owners[i->uid];
        bufPrintf(out, "    gc_store(v%zu%s, &(%s", owner->uid,
                  mirIsView(mirType(m, owner->typeId)) ? ".gc_base" : "", loc);
        mcTraceSuffix(out, path, false);
        bufPrintf(out, "), %s", loc);
        mcTraceSuffix(out, path, false);
        bufPrintf(out, ", v%zu", i->value->uid);
        mcTraceSuffix(out, path, false);
        bufPuts(out, ");\n");
    }
}

/* The single-region barrier only shades. Read both complete ranges before
 * memmove so that overlapping copies see the original reference values. */
/** @brief Emit barriers for copied reference slots. */
void mcCopyBarriers(Buf *out, const MirTraceLayout *layout, size_t dst, size_t src, size_t n) {
    bufPrintf(out, "    if (GC_CROSS || extc_rc_wb) for (size_t j = 0; j < (size_t)v%zu; ++j) {\n", n);
    for (size_t k = 0; k < layout->count; ++k) {
        const MirTracePath *path = &layout->paths[k];
        mcTraceLoop(out, path);
        bufPrintf(out, "        gc_store(v%zu.gc_base, &(v%zu.data[j]", dst, dst);
        mcTraceSuffix(out, path, false);
        bufPrintf(out, "), v%zu.data[j]", dst);
        mcTraceSuffix(out, path, false);
        bufPrintf(out, ", v%zu.data[j]", src);
        mcTraceSuffix(out, path, false);
        bufPuts(out, ");\n");
    }
    bufPuts(out, "    }\n");
}

/** @brief Check whether the current collection point can skip a root. */
static bool omitRoot(const MirGcPoint *point, size_t j) {
    return point && point->roots &&
           (mirHas(point->empty, j) || mirHas(point->dead, j) || mirHas(point->covered, j));
}

/* Share the root-table filter. A borrowed poll elsewhere in this function
 * does not force a block for a binding omitted at every borrowed site. */
/** @brief Preserve the storage needed by incremental root scanning. */
bool mcRetainWideLocal(const MirReclamation *gc, const MirStorage *storage,
                            MirBody *fn, size_t slot) {
    if (!gc->points) return true;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            MirGcOp op = gc->ops[i->uid];
            if ((op == MIR_GC_NEW || op == MIR_GC_ARRAY || op == MIR_GC_SAVE) &&
                mirGcBorrowed(storage, i) && !omitRoot(&gc->points[i->uid], slot))
                return true;
        }
    }
    return false;
}

/* Root direct locals at their uses and pin address-exposed locations.
 * MIR temporaries never cross blocks. Save locations (not copies) so an
 * allocating callee can replace a field in a caller-owned stack record. */
/** @brief Construct the function's root table from the reclamation plan. */
const char *mcRootTable(MirModule *m, const MirReclamation *gc, Vec *locals,
                             MirBlock *b, size_t at, const OperandPlan *plan,
                             size_t params, const MirStorage *storage) {
    Buf list;
    bufInit(&list, m->arena);
    size_t count = 0, width = 0;
    const MirInst *site = *(MirInst **)vecAt(&b->code, at);
    /* The suffix is stable either in the owning activation or in a retained
     * block. SAVE descriptors themselves are temporary until gc_pop. */
    bool defer = gc->lazyRoots && !mcGcModel();
    Buf suffix;
    if (defer) bufInit(&suffix, m->arena);
    size_t wide = 0;
    const MirGcPoint *point = gc->points ? &gc->points[site->uid] : NULL;
    for (size_t j = 0; j < locals->len; ++j) {
        if (omitRoot(point, j)) continue;
        Local *x = vecAt(locals, j);
        if (defer && j >= params && !x->indirect && gc->layouts[x->typeId].width > MIR_GC_EAGER_WIDTH) {
            bufPrintf(&suffix, "%s{&x%zu, %zu}", wide++ ? ", " : "", j, x->typeId);
        } else rootLocation(&list, gc, x->typeId, 'x', j, x->indirect, &count, &width);
    }
    for (size_t k = 0; k < at; ++k) {
        MirInst *v = *(MirInst **)vecAt(&b->code, k);
        if (gc->lastUse[v->uid] < at) continue;
        /* The analysis extends the slot owner's lifetime through a projection. */
        if (v->opcode == MIR_ADDR && (v->place.kind == MP_FIELD || v->place.kind == MP_INDEX)) continue;
        rootLocation(&list, gc, v->typeId, 'v', v->uid, plan[k].borrow, &count, &width);
    }
    if (wide) {
        bufPrintf(&list, "%s%s", count ? ", " : "", bufCstr(&suffix));
        count += wide;
    }
    const char *keeper = "";
    if (gc->retainRoots && !mcGcModel())
        keeper = wide && mirGcBorrowed(storage, site) ? ", &wide->refs" : ", NULL";
    return count ? arenaPrintf(m->arena, "(GcRoots){(const GcRoot[]){%s}, %zu, %zu%s}",
                               bufCstr(&list), count, defer ? wide : width, keeper)
                 : "(GcRoots){0}";
}

/* A stack slot outlives its lexical Arena in the generated C. Never
 * seed the next round from a pointer into a retired or recycled chunk. */
/** @brief Clear expired roots, or test for work when out is NULL. */
bool mcClearExitedRoots(Buf *out, const MirReclamation *gc,
                        Vec *locals, MirBody *fn, size_t scope, bool retired) {
    bool cleared = false;
    for (size_t j = fn->params.len; j < locals->len; ++j) {
        Local *x = vecAt(locals, j);
        if (!mirOutlives(fn, scope, x->scope)) continue;
        const MirTraceLayout *layout = &gc->layouts[x->typeId];
        bool option = gc->externalOption && x->typeId == gc->externalOption;
        bool counted = gc->tier == MIR_GC_EVENT && layout->width;
        /* Even when storage was hoisted, an expired pointer binding can
         * retain an entire graph. Keep inline storage and view descriptors
         * intact unless their physical region itself was retired. */
        if (!option && !counted && (!layout->count ||
            (!retired && (layout->paths[0].length || layout->paths[0].view)))) continue;
        if (!out) return true;
        cleared = true;
        if (option) {
            bufPrintf(out, "    x%zu.tag = 0;\n", j);
            continue;
        }
        if (counted) {
            bufPrintf(out, "    if (x%zu) { extc_rc_dec((void *)x%zu); x%zu = NULL; }\n", j, j, j);
            continue;
        }
        for (size_t k = 0; k < layout->count; ++k) {
            mcTraceLoop(out, &layout->paths[k]);
            bufPrintf(out, "    x%zu", j);
            mcTraceSuffix(out, &layout->paths[k], false);
            bufPuts(out, layout->paths[k].option ? ".tag = 0;\n" : " = NULL;\n");
        }
    }
    return cleared;
}
