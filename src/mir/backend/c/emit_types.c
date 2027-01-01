#include "emit_internal.h"

/** @brief Look up width, signedness and C spelling for an integer type. */
const Integer *mcIntegerType(const MirType *t) {
    static const Integer integers[] = {
        {"i8", "int8_t", 8, true}, {"u8", "uint8_t", 8, false},
        {"i16", "int16_t", 16, true}, {"u16", "uint16_t", 16, false},
        {"i32", "int32_t", 32, true}, {"u32", "uint32_t", 32, false},
        {"i64", "int64_t", 64, true}, {"u64", "uint64_t", 64, false},
    };
    if (!t || t->kind != MT_BUILTIN || !t->name) return NULL;
    for (size_t j = 0; j < sizeof integers / sizeof *integers; j++)
        if (!strcmp(t->name, integers[j].name)) return &integers[j];
    return NULL;
}

/** @brief C representation of a floating-point scalar. */
const char *mcFloatType(const MirType *t) {
    if (!t || t->kind != MT_BUILTIN || !t->name) return NULL;
    if (!strcmp(t->name, "f32")) return "float";
    return !strcmp(t->name, "f64") ? "double" : NULL;
}

/** @brief Map a scalar to its C representation. */
const char *mcScalarType(const MirType *t) {
    const Integer *num = mcIntegerType(t);
    const char *real = mcFloatType(t);
    if (real) return real;
    if (num) return num->ctype;
    return t && t->kind == MT_BUILTIN && t->name && !strcmp(t->name, "bool") ? "bool" : NULL;
}

/** @brief Keep all fields plain, including arrays untouched by the current block. */
bool mcScalarRecord(MirModule *m, MirTypeId id, const MirRecord *r, bool integers) {
    if (!r || r->shape != MIR_PLAIN || r->role != PROVIDER_DATA || r->activation ||
        r->ownsStorage || r->closureEnv || r->nominalWrapper ||
        r->count > MC_SCALAR_FIELDS || mirValueObligations(m, id).effective) return false;
    for (size_t k = 0; k < r->count; ++k) {
        const MirType *t = mirType(m, r->fields[k].type);
        if (t->kind == MT_ARRAY) t = mirType(m, t->element);
        if (!t || t->nominal || (integers ? !mcIntegerType(t) : !mcScalarType(t))) return false;
    }
    return true;
}

/** @brief Use one native descriptor layout per element type across permission changes. */
const char *mcStampFields(bool tracked) {
    return tracked ? "uint64_t *epoch, stamp; " : "";
}

/** @brief Emit private native enum storage without imposing a C ABI on the MIR. */
static const char *enumType(Buf *out, MirModule *m, MirTypeId id, const char **names, bool *seen, const bool *tracked, bool viewRoots, const bool *jointSlots) {
    const MirEnum *layout = mirEnum(m, id);
    if (!layout) return NULL;
    if (layout->tagOnly) return "uint32_t";
    for (size_t j = 0; j < layout->count; j++) {
        const MirVariant *v = &layout->variants[j];
        for (size_t k = 0; k < v->count; k++)
            if (!mcEmitType(out, m, v->payloadTypes[k], names, seen, tracked, viewRoots, jointSlots)) return NULL;
    }
    bufPrintf(out, "struct t%zu { uint32_t tag; union { ", id);
    for (size_t j = 0; j < layout->count; j++) {
        const MirVariant *v = &layout->variants[j];
        if (!v->count) continue;
        bufPuts(out, "struct { ");
        for (size_t k = 0; k < v->count; k++)
            bufPrintf(out, "%s f%zu; ", names[v->payloadTypes[k]], k);
        bufPrintf(out, "} v%zu; ", j);
    }
    bufPuts(out, "} data; };\n");
    return arenaPrintf(m->arena, "t%zu", id);
}

/** @brief Emit static layout checks for a frozen record.
 * Let the target C compiler compute padding and alignment. The witness has
 * only declared fields, in MIR order, and uses native arrays instead of
 * the backend's assignable array wrappers. It needs no object or code. */
static void frozenLayout(Buf *out, MirModule *m, MirTypeId id, const MirRecord *r, const char **names) {
    bufPrintf(out, "struct extc_frozen_%zu { ", id);
    if (!r->count) bufPuts(out, "unsigned char unit; ");
    for (size_t k = 0; k < r->count; k++) {
        MirTypeId field = r->fields[k].type;
        MirTypeId item = field;
        while (mirType(m, item)->kind == MT_ARRAY) item = mirType(m, item)->element;
        bufPrintf(out, "%s f%zu", names[item], k);
        for (const MirType *a = mirType(m, field); a->kind == MT_ARRAY; a = mirType(m, a->element))
            bufPrintf(out, "[%lld]", (long long)a->length);
        bufPuts(out, "; ");
    }
    bufPuts(out, "};\n");
    const char *name = mirType(m, id)->name;
    bufPrintf(out, "_Static_assert(sizeof(t%zu) == sizeof(struct extc_frozen_%zu) && "
              "_Alignof(t%zu) == _Alignof(struct extc_frozen_%zu), "
              "\"extC @frozen: size or alignment changed for \" ", id, id, id, id);
    mcByteLiteral(out, name);
    bufPuts(out, ");\n");
    for (size_t k = 0; k < r->count; k++) {
        bufPrintf(out, "_Static_assert(offsetof(t%zu, %s) == offsetof(struct extc_frozen_%zu, f%zu), "
                  "\"extC @frozen: field offset changed for \" ", id, MC_MEMBER(r, k), id, k);
        mcByteLiteral(out, name);
        bufPuts(out, " \".\" ");
        mcByteLiteral(out, r->fields[k].name);
        bufPuts(out, ");\n");
    }
}

/* Nominal types can refer to later definitions. Memoize target names
 * independently of the logical layout and visit value dependencies first.
 * A cycle or unsupported member leaves the corresponding name absent. */
/** @brief Emit a type and its dependencies once and return its C name. */
const char *mcEmitType(Buf *out, MirModule *m, MirTypeId id, const char **names, bool *seen, const bool *tracked, bool viewRoots, const bool *jointSlots) {
    if (seen[id]) return names[id];
    seen[id] = true;
    const MirType *t = mirType(m, id);
    if (!t) return NULL;
    if (t->kind == MT_FUNCTION) {
        const char *result = mcEmitType(out, m, t->element, names, seen, tracked, viewRoots, jointSlots);
        if (!result) return NULL;
        for (size_t k = 0; k < t->argCount; k++)
            if (!mcEmitType(out, m, t->argIds[k], names, seen, tracked, viewRoots, jointSlots)) return NULL;
        bufPrintf(out, "typedef %s (*Fn%zu)(", result, id);
        for (size_t k = 0; k < t->argCount; k++)
            bufPrintf(out, "%s%s", k ? ", " : "", names[t->argIds[k]]);
        if (!t->argCount) bufPuts(out, "void");
        bufPuts(out, ");\n");
        return names[id] = arenaPrintf(m->arena, "Fn%zu", id);
    }
    if (mirEnum(m, id)) return names[id] = enumType(out, m, id, names, seen, tracked, viewRoots, jointSlots);
    if (t->kind == MT_BYTES) return names[id] = "Bytes";
    if (t->kind == MT_VIEW) {
        /* Permissions differ but the view ABI is shared. */
        for (size_t j = 1; j < m->types.len; j++) {
            if (names[j] && mirSameViewLayout(m, id, j))
                return names[id] = names[j];
        }
        if (!mirViewElement(m, t->element)) return NULL;
        const char *item = mcEmitType(out, m, t->element, names, seen, tracked, viewRoots, jointSlots);
        if (!item) return NULL;
        names[id] = arenaPrintf(m->arena, "View%zu", t->element);
        bool slots = mirSlotPayload(m, t->element) != 0;
        if (slots)
            bufPrintf(out, "typedef struct { Live link; %s *value; } Slot%zu;\n", item, t->element);
        const char *cells = slots ? arenaPrintf(m->arena, "Arena *owner; Slot%zu *cells; uint8_t *active; ", t->element) : "";
        bufPrintf(out, "typedef struct { %s *data; int64_t len; %s%s%s%s} %s;\n", item,
                  mcStampFields(tracked[t->element]), cells,
                  (mirManagedElement(m, t->element) || (jointSlots && jointSlots[t->element])) ? "void *slots; " : "",
                  viewRoots ? "void *gc_base; " : "", names[id]);
        return names[id];
    }
    if (t->kind == MT_VOID || t->kind == MT_NEVER) return names[id] = "void";
    if (t->kind == MT_REF) {
        const MirType *target = mirType(m, t->element);
        if (!target) return NULL;
        const MirEnum *sum = mirEnum(m, t->element);
        const char *name = mirRecord(m, t->element) || (sum && !sum->tagOnly) ?
                           arenaPrintf(m->arena, "t%zu", t->element) :
                           mcEmitType(out, m, t->element, names, seen, tracked, viewRoots, jointSlots);
        if (!name) return NULL;
        if (target->kind == MT_REF)
            return names[id] = arenaPrintf(m->arena, "%s%s *", name, t->writable ? "" : " const");
        return names[id] = arenaPrintf(m->arena, "%s%s *", t->writable ? "" : "const ", name);
    }
    if (t->kind != MT_ARRAY && t->kind != MT_RECORD) return names[id] = mcScalarType(t);
    const MirRecord *r = mirRecord(m, id);
    if (mirShape(m, id) == MIR_OPAQUE) return NULL;
    if (r) {
        for (size_t k = 0; k < r->count; k++)
            if (!mcEmitType(out, m, r->fields[k].type, names, seen, tracked, viewRoots, jointSlots)) return NULL;
    } else if (!mcEmitType(out, m, t->element, names, seen, tracked, viewRoots, jointSlots)) return NULL;
    if (r) {
        bufPrintf(out, mcReadable ? "\nstruct t%zu {\n" : "struct t%zu { ", id);
        if (mcReadable) {
            if (!r->count) bufPuts(out, "    unsigned char unit;\n");
            if (r->activation) bufPuts(out, "    void *activation;\n");
            if (providerHas(r->role, PF_HANDLE)) bufPuts(out, "    void *handle;\n");
        } else {
            if (!r->count) bufPuts(out, "unsigned char unit; ");
            if (r->activation) bufPuts(out, "void *activation; ");
            if (providerHas(r->role, PF_HANDLE)) bufPuts(out, "void *handle; ");
        }
        for (size_t k = 0; k < r->count; k++) {
            if (mcReadable) bufPrintf(out, "    %s %s;\n", names[r->fields[k].type], mcReadableMember(r, k));
            else bufPrintf(out, "%s m%zu; ", names[r->fields[k].type], k);
        }
        for (size_t k = 0; r->checkedArrays && k < r->count; k++)
            if (r->checkedArrays[k]) bufPrintf(out, mcReadable ? "    uint64_t generation%zu;\n" :
                                              "uint64_t generation%zu; ", k);
        bufPuts(out, "};\n");
        if (t->fixedLayout) frozenLayout(out, m, id, r, names);
    } else mcArrayLayout(out, id, t, names);
    names[id] = arenaPrintf(m->arena, "t%zu", id);
    return names[id];
}

/** @brief The main program and any detached constant definition use exactly
 * the same C aggregate, including the target compiler's alignment choices. */
void mcArrayLayout(Buf *out, MirTypeId id, const MirType *t, const char **names) {
    bufPrintf(out, "typedef struct { %s data[%lld]; } t%zu;\n",
              names[t->element], (long long)t->length, id);
}

/** @brief Resolve a checked local name to its numeric slot. */
size_t mcLocalId(Vec *locals, const char *name) {
    for (size_t j = 0; j < locals->len; j++)
        if (!strcmp(((Local *)vecAt(locals, j))->name, name)) return j;
    return SIZE_MAX;
}

/** @brief A target ABI can split a small struct into scalar registers before
 * inlining. Keep arrays intact for SLP by passing the already evaluated
 * argument temporaries and a fresh result slot across the private edge.
 * The original value entry remains available for all indirect calls.
 * Only an explicit always-inline request can select this representation. */
bool mcInlineArray(MirModule *m, MirAnalyses *a, MirBody *fn) {
    if (fn->decl->inlinePolicy != MIR_INLINE_ALWAYS || !fn->params.len ||
        fn->decl->abi != MIR_ABI_NATIVE) return false;
    const MirType *t = mirType(m, fn->decl->returnType);
    if (!t || t->kind != MT_ARRAY || t->length < 2 || !mcScalarType(mirType(m, t->element)))
        return false;
    const MirAbiLayout *layout = mirAbiLayout(a, fn->decl->id);
    if (layout->blocked || layout->firstParam || mirControl(a, fn->id)->neverReturns ||
        mirSuspension(a, fn->id)) return false;
    for (size_t j = 0; j < fn->params.len; j++) {
        const MirParam *p = vecAt(&fn->params, j);
        if (p->typeId != fn->decl->returnType || mirAbiIndirect(layout, j)) return false;
    }
    return true;
}

/** @brief Emit a private inlined array interface with a fresh result and read-only inputs. */
void mcArraySignature(Buf *out, const char **types, MirBody *fn) {
    const char *type = types[fn->decl->returnType];
    bufPrintf(out, "EXTC_MIR_INLINE void array%zu(%s *dst", fn->id, type);
    for (size_t j = 0; j < fn->params.len; ++j)
        bufPrintf(out, ", const %s *arg%zu", type, j);
    bufPuts(out, ")");
}

/** @brief Implement the value ABI in terms of the private array interface and open its definition. */
void mcArrayBridge(Buf *out, const char **types, MirBody *fn) {
    bufPrintf(out, " { %s r; array%zu(&r", types[fn->decl->returnType], fn->id);
    for (size_t j = 0; j < fn->params.len; ++j) bufPrintf(out, ", &x%zu", j);
    bufPuts(out, "); return r; }\n");
    mcArraySignature(out, types, fn);
}

/** @brief Write a function signature with its hidden ABI parameters. */
bool mcSignature(Buf *out, const char **types, MirBody *fn, const MirAbiLayout *layout,
                      bool neverReturns, const MirInlineAdvice *advice, const MirCallSite *spareCall, bool separate) {
    if ((layout->abi != MIR_ABI_NATIVE && layout->abi != MIR_ABI_C) || layout->blocked) return false;
    /* fN is always an implementation detail. cExports emits the public
     * name separately. Both prototype and definition use this same policy. */
    MirInlinePolicy policy = fn->decl->inlinePolicy;
    if (separate) bufPuts(out, "EXTC_UNIT_LINK(");
    if (policy == MIR_INLINE_ALWAYS || (policy == MIR_INLINE_DEFAULT && advice->preferInline))
        bufPuts(out, "EXTC_MIR_INLINE ");
    else if (policy == MIR_INLINE_NEVER || advice->keepSeparate)
        bufPuts(out, "EXTC_MIR_SEPARATE ");
    else if (layout->abi == MIR_ABI_C) bufPuts(out, "static inline ");
    else bufPuts(out, "EXTC_MIR_LOCAL ");
    if (separate) {
        bufPuts(out, ",");
        if (policy == MIR_INLINE_ALWAYS) bufPuts(out, "__attribute__((always_inline))");
        if (policy == MIR_INLINE_NEVER) bufPuts(out, "__attribute__((noinline))");
        bufPuts(out, ") ");
    }
    const char *ret = types[fn->decl->returnType];
    if (!ret) return false;
    if (neverReturns) bufPuts(out, "_Noreturn ");
    bufPrintf(out, "%s f%zu(", ret, fn->id);
    bool home = layout->home != SIZE_MAX;
    if (home) bufPuts(out, "Arena *home");
    /* This private argument never crosses a public ABI or function
     * pointer boundary, and never substitutes for an Arena operand. */
    if (spareCall && spareCall->declId == fn->decl->id) {
        if (home || layout->ownerHomes || layout->reuse) return false;
        bufPuts(out, "Chunk **borrowed");
        home = true;
    }
    for (MirSet s = layout->ownerHomes; s; s = s->rest) {
        bufPrintf(out, "%sArena *owner%zu", home ? ", " : "", s->id);
        home = true;
    }
    for (MirSet s = layout->reuse; s; s = s->rest) {
        bufPrintf(out, "%sReuse *reuse%zu", home ? ", " : "", s->id);
        home = true;
    }
    if (!home && !fn->params.len) bufPuts(out, "void");
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        const char *type = types[p->typeId];
        if (!type || !strcmp(type, "void")) return false;
        bool indirect = mirAbiIndirect(layout, j);
        bufPrintf(out, "%s%s%s%s x%zu", j || home ? ", " : "", indirect ? "const " : "",
                  type, indirect ? " *" : "", j);
    }
    bufPuts(out, ")");
    return true;
}

/** @brief A declaration is enough when an edge carries an address. */
void mirDeclareAggregates(Buf *out, MirModule *m, bool local) {
    bool needOffsets = !local; /* local layout probes already include stddef.h */
    for (size_t k = 1; k < m->types.len; k++) {
        if (!mirRecord(m, k) && (!mirEnum(m, k) || mirEnum(m, k)->tagOnly)) continue;
        if (needOffsets && mirType(m, k)->fixedLayout) {
            bufPuts(out, "#include <stddef.h>\n");
            needOffsets = false;
        }
        /* A probe in a local scope must hide the product's global tags.
         * Referents can be incomplete and still need a used typedef. */
        if (local) bufPrintf(out, "struct t%zu;\n", k);
        bufPrintf(out, "typedef struct t%zu t%zu;\n", k, k);
        if (local) bufPrintf(out, "_Static_assert(sizeof(t%zu *) > 0, \"incomplete pointer\");\n", k);
    }
}

/** @brief View descriptors, execution handles and their containers can depend on
 * the final GC and invalidation plan. Never guess their target layouts. */
const char *mirLayoutType(Buf *out, MirModule *m, MirTypeId id) {
    if (!id) return NULL;
    for (size_t k = 1; k < m->types.len; k++) {
        const MirType *t = mirType(m, k);
        const MirRecord *r = mirRecord(m, k);
        if (r && (r->role != PROVIDER_DATA || r->activation)) return NULL;
        if (mirIsView(t) || (!r && !mirEnum(m, k) && !mcScalarType(t) &&
            t->kind != MT_ARRAY && t->kind != MT_REF && t->kind != MT_FUNCTION)) return NULL;
    }
    const char **names = arenaAllocZero(m->arena, m->types.len * sizeof *names);
    bool *seen = arenaAllocZero(m->arena, m->types.len * sizeof *seen);
    mirDeclareAggregates(out, m, true);
    return mcEmitType(out, m, id, names, seen, NULL, false, NULL);
}
