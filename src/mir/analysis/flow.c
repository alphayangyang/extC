/* Finite may-analysis over MIR. Each function has its own universe of
 * parameter, field, allocation and call sites. Only formal paths and FRESH
 * cross a function boundary. No object address is an analysis key. */
#include "analysis_internal.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef MirSet Set;
typedef struct {
    size_t index;
    Set value;
} FlowCell;

typedef MirEffects Effects;
typedef MirSite Site;
typedef struct MirFlow MirFlow;
/* Structural limits for a function and one flow state. */
enum { MAX_CELLS = MIR_FLOW_MAX_CELLS, MAX_NAMES = MIR_FLOW_MAX_NAMES };

typedef struct {
    MirBody *fn;
    MirModule *moduleIR;
    const MirBlockControl *control;
    Effects effects;
    MirProjection *projections;
    Set projectionSites, resultProjections, readSites, writeSites, exportedWrites;
    Set stable, usedPaths, results, historyOwners;
    bool *recursivePaths; /* indexed by formal or projection site */
    Set *backEdges; /* additional parent sites for recursive field paths */
    Set repeatedReads, reusable, program;
    bool exportsProgram, checkOrigins, checkingLifetime;
    Set *writes, *history;
    MirFieldEffect *updates;
    bool recording, grew;
    MirProvenance *provenance;
    MirSetPool *pool;
    Site *sites;
    MirTypeId *ownerTypes, *typedLeaves;
    const char **names, **fieldNames;
    Vec args; /* reused across calls during the fixed point */
    size_t siteCount, locals, width, cells, maxCode;
    Set params, formals, allocated, *work, *values;
    Vec *inputs; /* nonempty FlowCells per block, reused across solves */
    uint32_t *touched;
    uint32_t *firstEdge, *nextEdge; /* nonempty heap cells at an exit */
    uint8_t *marks;
    size_t touchedCount;
    bool *seen, *pending;
    size_t *first, *site, *queue, *bindingScope;
    Set descriptors;
    Set *slotSites, shared; /* addressable records with observable slot identity */
    const char *limit;
} Flow;

struct MirFlow {
    Arena scratch; /* private block states through the final provenance replay */
    /* One block runs at a time, including the lifetime and provenance passes.
     * Only sparse input rows survive a switch to another body. */
    Flow *active;
    Set *work;
    uint32_t *touched, *firstEdge, *nextEdge;
    uint8_t *marks;
    size_t capacity;
    Vec reverse;
    MirModule *moduleIR;
    Flow *items;
    Vec *callers; /* reverse summary dependencies by body id */
    size_t *queue, head, queued;
    bool *pending;
    Set *split; /* proven independent fresh outputs by body */
    Vec *paths; /* borrowed leaves by type, independent of physical layout */
    size_t len;
};

/** @brief Fetch the block identified by a verified body-local index. */
static MirBlock *at(Flow *f, size_t id) {
    return *(MirBlock **)vecAt(&f->fn->blocks, id);
}

/** @brief Find a name in a binding or field table, returning the table length on failure. */
static size_t indexOf(const char **names, size_t n, const char *name) {
    for (size_t i = 0; i < n; i++) if (!strcmp(names[i], name)) return i;
    return n;
}

/** @brief Assign a stable name index unless the bounded table is full. */
static bool intern(Arena *arena, const char ***names, size_t *n, const char *name) {
    if (indexOf(*names, *n, name) < *n) return true;
    if (*n == MAX_NAMES) return false;
    if (!(*n & (*n - 1))) {
        const char **next = arenaAlloc(arena, (*n ? 2 * *n : 1) * sizeof *next);
        if (*n) memcpy(next, *names, *n * sizeof *next);
        *names = next;
    }
    (*names)[(*n)++] = name;
    return true;
}

/** @brief Test whether control can return to the allocation block, preventing a strong update.
 *
 * A store can kill an old edge only for one concrete allocation. Check
 * whether the allocation block can be re-entered, independent of block order. */
static bool repeats(Flow *f, MirBlock *origin) {
    size_t n = f->fn->blocks.len;
    memset(f->seen, 0, n * sizeof(bool));
    size_t head = 0, tail = 0;
    f->queue[tail++] = origin->id;
    while (head < tail) {
        MirBlock *b = at(f, f->queue[head++]);
        MirBlock *succ[] = {b->yes, b->no};
        for (int k = 0; k < 2 && succ[k]; k++) {
            size_t id = succ[k]->id;
            if (id == origin->id) return true;
            if (!f->seen[id]) {
                f->seen[id] = true;
                f->queue[tail++] = id;
            }
        }
    }
    return false;
}

/** @brief Mark effects incomplete without losing known proof gaps. */
static void incomplete(Effects *e, unsigned reasons) {
    e->unknown = true;
    e->reasons |= reasons;
}

/** @brief Attribute missing evidence to both the function and its instruction when available.
 *
 * Preserve every witness across iterations, including gaps seen before
 * a loop or a recursive summary converged. Never subtract reason masks:
 * two instructions may independently report the same missing evidence. */
static void issue(Flow *f, MirInst *i, unsigned reasons) {
    incomplete(&f->effects, reasons);
    if (i) f->provenance[i->uid].gaps |= reasons;
}

/** @brief Recognize an addressed local whose record contains reference-bearing members.
 *
 * A field assignment takes the address of the destination slot. If
 * that address is consumed only by direct member accesses, model each
 * write as a new record value, preserving copies made before the write. */
static bool recordSlot(MirModule *m, MirInst *addr) {
    if (!addr || addr->opcode != MIR_ADDR || addr->place.kind != MP_LOCAL) return false;
    const MirType *type = mirType(m, addr->typeId);
    return type && type->kind == MT_REF && mirShape(m, type->element) == MIR_REFS;
}

/** @brief The address of a descriptor identifies its mutable binding,
 * independently of the storage referenced by the current descriptor. */
static bool descriptorSlot(MirModule *m, MirInst *i) {
    if (!i || i->opcode != MIR_ADDR || i->place.kind != MP_LOCAL) return false;
    const MirType *ptr = mirType(m, i->typeId);
    const MirType *t = ptr && ptr->kind == MT_REF ? mirType(m, ptr->element) : NULL;
    return t && (mirIsView(t) || t->kind == MT_REF);
}

/** @brief Find a local slot through by-value fields, stopping at any indirection. */
static MirInst *recordRoot(MirModule *m, MirInst *base) {
    while (base->opcode == MIR_ADDR && base->place.kind == MP_FIELD) base = base->place.base;
    return recordSlot(m, base) ? base : NULL;
}

/** @brief Local writes preserve earlier copies of the record. */
static MirInst *updatedSlot(MirModule *m, MirInst *i) {
    if (i->opcode != MIR_STORE || i->place.kind != MP_FIELD || !i->isRef) return NULL;
    return recordRoot(m, i->place.base);
}

/** @brief A nested value read creates a new snapshot of its borrowed leaves. */
static bool nestedField(MirModule *m, MirInst *i) {
    return (i->place.kind == MP_FIELD || i->place.kind == MP_INDEX) && i->isRef && mirBorrowedAggregate(m, i->typeId);
}

/** @brief Cache bounded logical paths. Stop at references, even for recursive records. */
static Vec *borrowPaths(MirFlow *unit, MirTypeId id) {
    MirModule *m = unit->moduleIR;
    if (!mirType(m, id)) id = 0;
    Vec *paths = &unit->paths[id];
    if (paths->len) return paths;
    vecInit(paths, m->arena, sizeof(const char *));
    const MirType *type = mirType(m, id);
    if (type && (type->kind == MT_ARRAY || mirIsView(type))) {
        const MirType *item = mirType(m, type->element);
        if (item && (item->kind == MT_REF || mirIsView(item))) {
            *(const char **)vecPush(paths) = "[*]";
        } else if (mirBorrowedAggregate(m, type->element)) {
            Vec *children = borrowPaths(unit, type->element);
            for (size_t k = 0; k < children->len; k++) {
                const char *child = *(const char **)vecAt(children, k);
                *(const char **)vecPush(paths) = arenaPrintf(m->arena, "[*].%s", child);
                if (paths->len == MAX_NAMES) return paths;
            }
        }
        return paths;
    }
    const MirEnum *layout = mirEnum(m, id);
    for (size_t j = 0; layout && j < layout->count; j++) {
        const MirVariant *v = &layout->variants[j];
        for (size_t k = 0; v->refKeys && k < v->count; k++) {
            if (!v->refKeys[k]) continue;
            if (mirBorrowedAggregate(m, v->payloadTypes[k])) {
                Vec *children = borrowPaths(unit, v->payloadTypes[k]);
                for (size_t p = 0; p < children->len; p++) {
                    const char *child = *(const char **)vecAt(children, p);
                    *(const char **)vecPush(paths) = arenaPrintf(m->arena, "%s.%s", v->refKeys[k], child);
                    if (paths->len == MAX_NAMES) return paths;
                }
            } else *(const char **)vecPush(paths) = v->refKeys[k];
            if (paths->len == MAX_NAMES) return paths;
        }
    }
    const MirRecord *r = mirRecord(m, id);
    for (size_t j = 0; r && j < r->count; j++) {
        const MirField *field = &r->fields[j];
        const MirType *member = mirType(m, field->type);
        if (member->kind == MT_REF || mirIsView(member)) {
            *(const char **)vecPush(paths) = field->name;
        } else if (mirBorrowedAggregate(m, field->type)) {
            Vec *children = borrowPaths(unit, field->type);
            for (size_t k = 0; k < children->len; k++) {
                const char *child = *(const char **)vecAt(children, k);
                *(const char **)vecPush(paths) = arenaPrintf(m->arena, "%s.%s", field->name, child);
                if (paths->len == MAX_NAMES) return paths;
            }
        }
        if (paths->len == MAX_NAMES) return paths;
    }
    return paths;
}

/** @brief Strip a projected field path, matching complete name components. */
static const char *relativePath(MirInst *i, const char *path) {
    MirInst *base = i->place.base;
    if (base->opcode == MIR_ADDR && (base->place.kind == MP_FIELD || base->place.kind == MP_INDEX))
        path = relativePath(base, path);
    if (!path) return NULL;
    const char *key = mirPlaceKey(&i->place);
    size_t n = strlen(key);
    if (strncmp(path, key, n)) return NULL;
    if (!path[n]) return path + n;
    return path[n] == '.' ? path + n + 1 : NULL;
}

/** @brief Strip addresses of by-value subobjects, preserving indirections. */
static MirInst *addressBase(MirInst *v) {
    while (v && v->opcode == MIR_ADDR && (v->place.kind == MP_FIELD || v->place.kind == MP_INDEX))
        v = v->place.base;
    return v;
}

/** @brief Get the object type directly addressed by a place or receiver. */
static MirTypeId objectType(MirModule *m, MirInst *v) {
    const MirType *type = v ? mirType(m, v->typeId) : NULL;
    return !type ? 0 : type->kind == MT_REF ? type->element : v->typeId;
}

/** @brief Include all legal leaves before sizing the heap matrix. */
static void registerLeaves(MirFlow *unit, Flow *f, MirTypeId id) {
    Vec *paths = borrowPaths(unit, id);
    if (paths->len == MAX_NAMES) f->limit = "fields";
    for (size_t p = 0; p < paths->len; p++)
        if (!intern(unit->moduleIR->arena, &f->fieldNames, &f->width, *(const char **)vecAt(paths, p)))
            f->limit = "fields";
}

/** @brief Reject escaping slot addresses and uses beyond direct member updates or scalar reads. */
static bool privateSlotAddress(MirModule *m, MirBlock *b, MirInst *addr) {
    if (b->value == addr) return false;
    for (size_t k = addr->id + 1; k < b->code.len; k++) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        if (i->value == addr || i->calleeValue == addr || i->place.subscript == addr) return false;
        if (i->place.base == addr) {
            if (i->opcode == MIR_ADDR && i->place.kind == MP_FIELD &&
                mirShape(m, mirType(m, i->typeId)->element) == MIR_REFS &&
                privateSlotAddress(m, b, i)) continue;
            /* Direct scalar reads cannot expose the slot. Reference
             * reads must use the record snapshot, not this address. */
            if (i->place.kind != MP_FIELD ||
                (i->opcode != MIR_STORE && (i->opcode != MIR_LOAD || i->isRef))) return false;
        }
        for (size_t t = 0; t < i->inputs.len; t++)
            if (i->inputs.data[t] == addr) return false;
    }
    return true;
}

/** @brief Decide whether a value or address requires a distinct abstract heap site. */
static bool hasSite(MirModule *m, MirInst *i) {
    if (i->place.kind == MP_GLOBAL) {
        const MirType *t = mirType(m, i->typeId);
        return i->opcode == MIR_ADDR || mirIsView(t) || t->kind == MT_REF || mirBorrowedAggregate(m, i->typeId);
    }
    return (mirIndependentCall(i) && mirBorrowedAggregate(m, i->typeId)) ||
           (i->opcode == MIR_VARIANT && mirPayloadKeys(m, i)) ||
           (i->opcode == MIR_PAYLOAD && mirBorrowedAggregate(m, i->typeId)) ||
           (i->opcode == MIR_LOAD && (nestedField(m, i) ||
             ((i->place.kind == MP_LOCAL || i->place.kind == MP_DEREF) && mirBorrowedAggregate(m, i->typeId)))) || updatedSlot(m, i) ||
           i->opcode == MIR_ALLOC || i->opcode == MIR_ENV ||
           (i->opcode == MIR_CALL && !mirProviderCall(i) && !mirCallSite(m, i)->output) ||
           i->opcode == MIR_AGGREGATE || (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL);
}

/** @brief Propagate reference field keys across calls before sizing body states.
 *
 * Number fields before sizing the per-block state. Only reference
 * operations need a slot across a call. A forwarding function may never
 * mention the field in its own instructions. */
static void collectKeys(MirFlow *unit, MirAnalyses *a) {
    MirFieldWaves *old = NULL;
    size_t wave = 0;
    if (a->reuse) {
        old = arenaAllocZero(&unit->scratch, unit->len * sizeof *old);
        for (size_t j = 0; j < unit->len; ++j)
            mirReplayFields(a, j, MAX_NAMES, &unit->items[j].fieldNames, &old[j]);
    }
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < unit->len; j++) {
            Flow *f = &unit->items[j];
            if (f->limit) continue;
            size_t before = f->width;
            if (old && old[j].wave) {
                /* Reveal only fields visible in this iteration. Otherwise
                 * fresh callers may number new paths in a different order. */
                while (f->width < old[j].width && old[j].wave[f->width] <= wave) ++f->width;
                changed |= before != f->width;
                continue;
            }
            const char *backing = f->fn->decl->invalidatedField;
            if (backing && !intern(unit->moduleIR->arena, &f->fieldNames, &f->width, backing)) f->limit = "fields";
            for (size_t k = 0; k < f->fn->blocks.len; k++) {
                MirBlock *b = at(f, k);
                for (size_t t = 0; t < b->code.len; t++) {
                    MirInst *i = *(MirInst **)vecAt(&b->code, t);
                    if (descriptorSlot(unit->moduleIR, i) &&
                        !intern(unit->moduleIR->arena, &f->fieldNames, &f->width, "<slot>")) f->limit = "fields";
                    if (i->isRef && (i->place.kind == MP_FIELD || i->place.kind == MP_DEREF) &&
                        (i->opcode == MIR_LOAD || i->opcode == MIR_STORE) &&
                        !intern(unit->moduleIR->arena, &f->fieldNames, &f->width, mirPlaceKey(&i->place)))
                        f->limit = "fields";
                    const char *const *keys = mirPayloadKeys(unit->moduleIR, i);
                    if (keys) {
                        MirTypeId owner = i->opcode == MIR_VARIANT ? i->typeId : i->inputs.data[0]->typeId;
                        registerLeaves(unit, f, owner);
                        if (i->opcode == MIR_PAYLOAD) registerLeaves(unit, f, i->typeId);
                        else for (size_t p = 0; p < i->inputs.len; p++) {
                            MirTypeId type = (i->inputs.data[p])->typeId;
                            if (keys[p] && mirBorrowedAggregate(unit->moduleIR, type))
                                registerLeaves(unit, f, type);
                        }
                    }
                    if (i->opcode == MIR_AGGREGATE || mirIndependentCall(i)) registerLeaves(unit, f, i->typeId);
                    if (i->opcode == MIR_ADDR || i->opcode == MIR_ALLOC ||
                        (i->place.base && i->isRef && i->place.kind != MP_LOCAL))
                        registerLeaves(unit, f, objectType(unit->moduleIR, addressBase(i->place.base ? i->place.base : i)));
                    MirInst *slot = updatedSlot(unit->moduleIR, i);
                    if (slot || nestedField(unit->moduleIR, i)) {
                        MirInst *base = slot ? slot : addressBase(i->place.base);
                        const MirType *t = mirType(unit->moduleIR, base->typeId);
                        MirTypeId owner = t && t->kind == MT_REF ? t->element : base->typeId;
                        Vec *paths = borrowPaths(unit, owner);
                        if (paths->len == MAX_NAMES) f->limit = "fields";
                        for (size_t p = 0; p < paths->len; p++) {
                            const char *key = *(const char **)vecAt(paths, p);
                            const char *tail = relativePath(i, key);
                            if (!intern(unit->moduleIR->arena, &f->fieldNames, &f->width, key) ||
                                (tail && *tail && !intern(unit->moduleIR->arena, &f->fieldNames, &f->width, tail))) f->limit = "fields";
                        }
                    }
                    if (i->opcode != MIR_CALL) continue;
                    Primitive op = mirMemoryOp(unit->moduleIR, i);
                    if (op == PRIM_COPY || op == PRIM_TAKE || op == PRIM_PUT || op == PRIM_DROP) {
                        MirInst *base = i->inputs.data[0];
                        registerLeaves(unit, f, base->typeId);
                        registerLeaves(unit, f, mirType(unit->moduleIR, base->typeId)->element);
                    }
                    MirBodyId id = mirCallee(unit->moduleIR, i);
                    if (id >= unit->len) continue;
                    Flow *callee = &unit->items[id];
                    for (size_t h = 1; h < callee->width; h++)
                        if (!intern(unit->moduleIR->arena, &f->fieldNames, &f->width, callee->fieldNames[h])) f->limit = "fields";
                }
            }
            changed |= before != f->width;
            if (old && (before != f->width || f->limit))
                mirRecordFields(a, j, wave, before, f->width, f->limit ? NULL : f->fieldNames);
        }
        ++wave;
    } while (changed);
}

/** @brief Follow a flattened by-value leaf, retaining its reference level. */
static MirTypeId leafHandle(MirModule *m, MirTypeId id, const char *key) {
    const MirType *type = mirType(m, id);
    if (!type) return 0;
    MirTypeId leaf = 0;
    const char *tail = strchr(key, '.');
    size_t len = tail ? (size_t)(tail - key) : strlen(key);
    if ((type->kind == MT_ARRAY || mirIsView(type)) && !strncmp(key, "[*]", len)) leaf = type->element;
    const MirRecord *r = mirRecord(m, id);
    for (size_t j = 0; r && j < r->count; j++) {
        const MirField *field = &r->fields[j];
        if (strlen(field->name) == len && !strncmp(key, field->name, len)) leaf = field->type;
    }
    if (tail && leaf) return leafHandle(m, leaf, tail + 1);
    const MirEnum *e = mirEnum(m, id);
    for (size_t j = 0; e && j < e->count; j++) {
        const MirVariant *v = &e->variants[j];
        for (size_t k = 0; v->refKeys && k < v->count; k++) {
            if (!v->refKeys[k]) continue;
            size_t prefix = strlen(v->refKeys[k]);
            if (strncmp(key, v->refKeys[k], prefix)) continue;
            if (key[prefix] == '.') return leafHandle(m, v->payloadTypes[k], key + prefix + 1);
            if (!key[prefix]) leaf = v->payloadTypes[k];
        }
    }
    return leaf;
}

/** @brief A reference leaf denotes its target, a view its own descriptor. */
static MirTypeId leafObject(MirModule *m, MirTypeId id, const char *key) {
    MirTypeId leaf = leafHandle(m, id, key);
    const MirType *item = mirType(m, leaf);
    return item && item->kind == MT_REF ? item->element : leaf;
}

/** @brief Enumerate finite paths parent first. A repeated object type
 * needs the separate recursive-chain abstraction and is never unrolled. */
static bool planPaths(MirFlow *unit, Flow *f, Vec *plan, size_t param, size_t parent,
                      MirTypeId handle, Set seen, bool value) {
    const MirType *t = mirType(unit->moduleIR, handle);
    MirTypeId object = t && t->kind == MT_REF ? t->element : handle;
    /* A reference to another reference or view has two identities. The
     * outer slot can be rebound independently of the object it names.
     * Follow nested handles identically for inputs and aggregate fields. */
    while (t && t->kind == MT_REF) {
        const MirType *item = mirType(unit->moduleIR, object);
        if (!item || (!mirIsView(item) && item->kind != MT_REF)) break;
        size_t id = f->fn->params.len + plan->len;
        if (id >= MAX_NAMES) return false;
        if (item->kind == MT_REF) object = item->element;
        *(MirProjection *)vecPush(plan) = (MirProjection){param, parent, "<slot>", object};
        parent = id;
        t = item;
    }
    if (!object || mirHas(seen, object)) return true;
    Vec *paths = borrowPaths(unit, object);
    if (paths->len == MAX_NAMES) return false;
    mirInclude(&seen, mirOne(f->pool, object));
    /* A byte reservation may supply a typed view at this use. Its logical
     * element leaves must remain addressable in the caller's summary. */
    if (mirType(unit->moduleIR, object)->kind == MT_BYTES) {
        for (size_t k = 1; k < f->width; k++) {
            const char *key = f->fieldNames[k];
            if (strncmp(key, "[*]", 3)) continue;
            if (f->fn->params.len + plan->len >= MAX_NAMES) return false;
            *(MirProjection *)vecPush(plan) = (MirProjection){param, parent, key, f->typedLeaves[k]};
        }
    }
    for (size_t j = 0; j < paths->len; j++) {
        const char *key = *(const char **)vecAt(paths, j);
        if (!value && indexOf(f->fieldNames, f->width, key) == f->width) continue;
        size_t id = f->fn->params.len + plan->len;
        if (id >= MAX_NAMES) return false;
        MirTypeId child = leafHandle(unit->moduleIR, object, key);
        const MirType *type = mirType(unit->moduleIR, child);
        MirTypeId leaf = type && type->kind == MT_REF ? type->element : child;
        *(MirProjection *)vecPush(plan) = (MirProjection){param, parent, key, leaf};
        if (!planPaths(unit, f, plan, param, id, child, seen, false)) return false;
    }
    return true;
}

/** @brief Assign local and site indices and allocate bounded flow state for a single body. */
static const char *prepare(MirFlow *unit, Flow *f, MirOrigins *origins) {
    MirModule *m = unit->moduleIR;
    Arena *a = m->arena;
    MirBody *fn = f->fn;
    size_t n = fn->blocks.len;
    Vec *params = &fn->params;
    if (params->len > MAX_NAMES || !n || n > MAX_CELLS) return "size";
    size_t code = 0, extra = 0, symbols = params->len;
    for (size_t j = 0; j < n; j++) {
        MirBlock *b = at(f, j);
        if (b->code.len > MAX_CELLS - code) return "instructions";
        code += b->code.len;
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            MirBodyId target = i->opcode == MIR_CALL ? mirCallee(m, i) : SIZE_MAX;
            if (target < unit->len && unit->split[target])
                extra += mirCount(unit->split[target]) - 1;
        }
        if (extra > MAX_CELLS) return "output sites";
    }
    /* Reinterpreted byte storage can inherit a concrete element path only
     * when all typed views of that path agree on the referenced object. */
    f->typedLeaves = arenaAllocZero(a, f->width * sizeof *f->typedLeaves);
    for (size_t k = 1; k < f->width; k++) {
        const char *key = f->fieldNames[k];
        if (strncmp(key, "[*]", 3)) continue;
        for (MirTypeId id = 1; id < m->types.len; id++) {
            if (!mirIsView(mirType(m, id))) continue;
            MirTypeId leaf = leafObject(m, id, key);
            if (!leaf) continue;
            if (f->typedLeaves[k] && f->typedLeaves[k] != leaf) {
                f->typedLeaves[k] = 0;
                break;
            }
            f->typedLeaves[k] = leaf;
        }
    }
    Vec plan;
    vecInit(&plan, a, sizeof(MirProjection));
    for (size_t j = 0; j < params->len; j++) {
        MirParam *p = vecAt(params, j);
        if (p->kind != MIR_PARAM_FIELDS && p->kind != MIR_PARAM_REF && p->kind != MIR_PARAM_VIEW) continue;
        if (!planPaths(unit, f, &plan, j, j, p->typeId, NULL, p->kind == MIR_PARAM_FIELDS)) return "field sites";
    }
    symbols += plan.len;
    size_t capacity = 1 + code + extra + symbols;
    size_t *bindingScope = arenaAlloc(a, capacity * sizeof *bindingScope);
    const char **addresses = arenaAlloc(a, capacity * sizeof *addresses);
    size_t addressCount = 0, *addressIds = arenaAllocZero(a, capacity * sizeof *addressIds);
    f->backEdges = arenaAllocZero(a, (1 + symbols) * sizeof *f->backEdges);
    f->projections = arenaAllocZero(a, (1 + symbols) * sizeof *f->projections);
    f->recursivePaths = arenaAllocZero(&unit->scratch, (1 + symbols) * sizeof *f->recursivePaths);
    f->sites = arenaAllocZero(a, capacity * sizeof *f->sites);
    f->ownerTypes = arenaAllocZero(a, capacity * sizeof *f->ownerTypes);
    f->effects.stores = arenaAllocZero(a, (1 + params->len) * sizeof(Set));
    vecInit(&f->args, a, sizeof(Set));
    f->siteCount = params->len;
    for (size_t j = 0; j < params->len; j++) {
        MirParam *p = vecAt(params, j);
        bindingScope[f->locals] = fn->root;
        if (!intern(a, &f->names, &f->locals, p->binding)) return "bindings";
        if (p->kind == MIR_PARAM_REF || p->kind == MIR_PARAM_VIEW || p->kind == MIR_PARAM_FIELDS)
            mirInclude(&f->params, mirOne(f->pool, j));
        else if (p->kind != MIR_PARAM_SCALAR) incomplete(&f->effects, MIR_GAP_PARAMETER);
        const MirType *t = mirType(m, p->typeId);
        f->ownerTypes[j] = t && t->kind == MT_REF ? t->element : p->typeId;
        f->sites[j] = (Site){p->name, SIZE_MAX, SIZE_MAX, false, false, MIR_LOAD, 0};
    }
    for (size_t j = 0; j < plan.len; j++) {
        size_t id = f->siteCount++;
        MirProjection path = *(MirProjection *)vecAt(&plan, j);
        f->projections[id] = path;
        f->ownerTypes[id] = path.object;
        /* Every step in a cycle can denote several objects, as can
         * projections below those steps. Never strongly update them. */
        for (size_t k = path.parent; path.object; k = f->projections[k].parent) {
            if (f->ownerTypes[k] == path.object) {
                for (size_t n = id; n != k; n = f->projections[n].parent)
                    f->recursivePaths[n] = true;
                break;
            }
            if (k < params->len) break;
        }
        f->sites[id] = (Site){arenaPrintf(a, "%s.%s", f->sites[path.parent].name, path.field),
                              SIZE_MAX, SIZE_MAX, false, false, MIR_LOAD, 0};
        const char *backing = fn->decl->invalidatedField;
        if (!path.parent && backing && !strcmp(backing, path.field))
            mirInclude(&f->usedPaths, mirOne(f->pool, id));
    }
    size_t firstLocal = f->siteCount;
    for (size_t j = params->len; j < firstLocal; ++j)
        if (f->recursivePaths[f->projections[j].parent])
            f->recursivePaths[j] = true;
    /* Build contiguous ranges from the end to share sorted suffixes. */
    for (size_t k = firstLocal; k > params->len; k--)
        mirInclude(&f->projectionSites, mirOne(f->pool, k - 1));
    f->formals = mirUnion(f->params, f->projectionSites);
    f->stable = f->params;
    size_t total = 0;
    for (size_t j = 0; j < n; j++) {
        MirBlock *b = at(f, j);
        if (b->code.len > MAX_CELLS - total) return "instructions";
        total += b->code.len;
        if (b->code.len > f->maxCode) f->maxCode = b->code.len;
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind == MP_LOCAL && (i->opcode == MIR_STORE || i->opcode == MIR_ADDR)) {
                size_t slot = indexOf(f->names, params->len, i->place.key);
                if (slot < params->len) f->stable = mirWithout(f->stable, mirOne(f->pool, slot));
            }
            if (i->declaration) {
                size_t before = f->locals;
                if (!intern(a, &f->names, &f->locals, i->place.key)) return "bindings";
                if (i->data.join) {
                    MirBlock *join = at(f, i->data.join);
                    if (before != f->locals) bindingScope[before] = join->scope;
                    else if (bindingScope[indexOf(f->names, before, i->place.key)] != join->scope)
                        return "join scope";
                } else if (before != f->locals) bindingScope[before] = b->scope;
            }
            if (i->place.base && (i->opcode == MIR_LOAD || i->opcode == MIR_STORE) &&
                !intern(unit->moduleIR->arena, &f->fieldNames, &f->width, mirPlaceKey(&i->place))) return "fields";
            if (hasSite(m, i)) {
                if (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL &&
                    indexOf(addresses, addressCount, i->place.key) < addressCount) continue;
                if (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL) addresses[addressCount++] = i->place.key;
                f->siteCount++;
            }
        }
    }
    f->siteCount += extra;
    f->bindingScope = bindingScope;
    /* Last row tracks which incoming fields might still be present. */
    if (1 + f->siteCount > (MAX_CELLS - f->locals) / f->width)
        return arenaPrintf(a, "state row exceeds %u cells (blocks=%zu locals=%zu sites=%zu width=%zu)",
                           (unsigned)MAX_CELLS, n, f->locals, f->siteCount, f->width);
    f->cells = f->locals + (1 + f->siteCount) * f->width;
    f->updates = arenaAllocZero(a, f->width * sizeof *f->updates);
    f->writes = arenaAllocZero(a, (1 + f->siteCount) * sizeof(Set));
    f->history = arenaAllocZero(a, (1 + f->siteCount) * sizeof(Set));
    Arena *scratch = &unit->scratch;
    f->inputs = arenaAlloc(scratch, n * sizeof *f->inputs);
    for (size_t j = 0; j < n; j++) vecInit(&f->inputs[j], scratch, sizeof(FlowCell));
    f->values = arenaAlloc(scratch, (1 + f->maxCode + f->width) * sizeof(Set));
    f->seen = arenaAllocZero(scratch, n * sizeof(bool));
    f->pending = arenaAllocZero(scratch, n * sizeof(bool));
    f->queue = arenaAlloc(scratch, n * sizeof(size_t));
    f->first = arenaAlloc(a, n * sizeof(size_t));
    f->site = arenaAllocZero(a, (1 + total) * sizeof(size_t));
    size_t id = firstLocal;
    total = 0;
    for (size_t j = 0; j < n; j++) {
        MirBlock *b = at(f, j);
        f->first[j] = total;
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (!hasSite(m, i)) continue;
            f->site[total + k] = id;
            if (i->place.kind == MP_GLOBAL) {
                const MirGlobal *g = vecAt(&m->globals, i->place.globalId);
                f->ownerTypes[id] = g->typeId;
                mirInclude(&f->program, mirOne(f->pool, id));
                f->sites[id++] = (Site){arenaPrintf(a, "G%zu.%s", i->place.globalId, g->name),
                                      i->uid, MIR_CALLER_REGION, false, false, MIR_ADDR, 0};
                continue;
            }
            size_t origin = b->scope;
            if (descriptorSlot(m, i) || (recordSlot(m, i) && !privateSlotAddress(m, b, i))) {
                size_t local = indexOf(f->names, f->locals, i->place.key);
                if (local < f->locals) {
                    mirInclude(&f->shared, mirOne(f->pool, local));
                    if (descriptorSlot(m, i)) mirInclude(&f->descriptors, mirOne(f->pool, local));
                }
            }
            if (i->opcode == MIR_ADDR) {
                size_t address = indexOf(addresses, addressCount, i->place.key);
                if (addressIds[address]) {
                    f->site[total + k] = addressIds[address] - 1;
                    continue;
                }
                addressIds[address] = id + 1;
                size_t slot = indexOf(f->names, f->locals, i->place.key);
                if (slot < f->locals && (recordSlot(m, i) || descriptorSlot(m, i))) {
                    if (!f->slotSites) f->slotSites = arenaAllocZero(a, f->locals * sizeof(Set));
                    f->slotSites[slot] = mirOne(f->pool, id);
                }
                origin = slot < f->locals ? bindingScope[slot] : SIZE_MAX;
            }
            const char *label = i->opcode == MIR_STORE ? "copy" :
                                i->opcode == MIR_LOAD ? (i->place.kind == MP_LOCAL ? "copy" : "projection") :
                                i->opcode == MIR_ADDR ? i->place.key :
                                i->opcode == MIR_AGGREGATE ? "aggregate" : i->name;
            MirInst *snapshot = updatedSlot(m, i);
            f->ownerTypes[id] = objectType(m, snapshot ? snapshot : i);
            f->sites[id++] = (Site){
                arenaPrintf(a, "%s@L%d/b%zu.%zu", label ? label : "new", mirLine(origins, i->uid), j, k),
                i->uid, origin, (recordSlot(m, i) || descriptorSlot(m, i) ||
                    (((i->opcode == MIR_ALLOC && !i->data.upgrade) || i->opcode == MIR_ENV) && !repeats(f, b))),
                i->opcode == MIR_CALL && !mirProviderCall(i),
                (mirIndependentCall(i) || i->opcode == MIR_STORE || i->opcode == MIR_VARIANT ||
                 i->opcode == MIR_PAYLOAD || i->opcode == MIR_LOAD) ? MIR_AGGREGATE : i->opcode, 0};
            MirBodyId target = i->opcode == MIR_CALL ? mirCallee(m, i) : SIZE_MAX;
            if (target < unit->len && unit->split[target]) {
                Site model = f->sites[--id];
                for (Set s = unit->split[target]; s; s = s->rest) {
                    f->sites[id] = model;
                    f->sites[id].name = arenaPrintf(a, "%s.arg%zu", model.name, s->id);
                    f->sites[id++].ownerSlot = s->id + 1;
                }
            }
        }
        total += b->code.len;
    }
    for (size_t k = f->siteCount; k > firstLocal; k--)
        if (f->sites[k - 1].producer == MIR_ALLOC) mirInclude(&f->allocated, mirOne(f->pool, k - 1));
    return NULL;
}

/* Transfer needs random access, including strong updates to empty. Track
 * each written index once, even if cleared and rewritten in the same block.
 * MAX_CELLS bounds one scratch row and fits in a uint32_t. */
enum { UNTOUCHED, TOUCHED, JOINED };

/** @brief Mark a state cell for sparse clearing before returning writable storage. */
static Set *writeCell(Flow *f, size_t index) {
    if (f->marks[index] == UNTOUCHED) {
        f->marks[index] = TOUCHED;
        f->touched[f->touchedCount++] = (uint32_t)index;
    }
    return &f->work[index];
}

/** @brief Reset only state cells touched since the previous block load. */
static void clearWork(Flow *f) {
    while (f->touchedCount) {
        size_t index = f->touched[--f->touchedCount];
        f->marks[index] = UNTOUCHED;
        f->work[index] = NULL;
    }
}

/** @brief Lend the cleared temporary row to the next block. */
static void beginBlock(MirFlow *unit, Flow *f) {
    if (unit->active) clearWork(unit->active);
    unit->active = f;
    f->work = unit->work;
    f->marks = unit->marks;
    f->touched = unit->touched;
    f->firstEdge = unit->firstEdge;
    f->nextEdge = unit->nextEdge;
}

/** @brief Restore a block's sparse input row into the working state. */
static void loadBlock(MirFlow *unit, Flow *f, size_t id) {
    beginBlock(unit, f);
    Vec *row = &f->inputs[id];
    for (size_t j = 0; j < row->len; j++) {
        const FlowCell *cell = vecAt(row, j);
        *writeCell(f, cell->index) = cell->value;
    }
}

/** @brief Merge the current state into a successor and report growth of its input row.
 *
 * Missing entries denote the empty set. Union existing entries first,
 * then append only new ones. Restore marks for a second successor. */
static bool joinBlock(Flow *f, size_t id) {
    Vec *row = &f->inputs[id];
    bool changed = false;
    for (size_t j = 0; j < row->len; j++) {
        FlowCell *cell = vecAt(row, j);
        if (!f->work[cell->index]) continue;
        changed |= mirInclude(&cell->value, f->work[cell->index]);
        f->marks[cell->index] = JOINED;
    }
    for (size_t j = 0; j < f->touchedCount; j++) {
        size_t index = f->touched[j];
        if (f->marks[index] == JOINED) {
            f->marks[index] = TOUCHED;
        } else if (f->work[index]) {
            *(FlowCell *)vecPush(row) = (FlowCell){index, f->work[index]};
            changed = true;
        }
    }
    return changed;
}

/** @brief Return a writable object-field cell and register it for clearing. */
static Set *writeEdge(Flow *f, size_t obj, size_t field) {
    return writeCell(f, f->locals + obj * f->width + field);
}

/** @brief Read an object-field cell without changing the touched set. */
static const Set *edge(Flow *f, size_t obj, size_t field) {
    return &f->work[f->locals + obj * f->width + field];
}

/** @brief Index only real, nonempty heap edges after a return block's
 * transfer. Exclude the binding prefix and the synthetic preservation row.
 * All root closures at this exit read the same immutable working state. */
static void indexExit(Flow *f) {
    memset(f->firstEdge, 0, f->siteCount * sizeof *f->firstEdge);
    for (size_t n = 0; n < f->touchedCount; ++n) {
        size_t i = f->touched[n];
        if (i < f->locals || i >= f->cells - f->width || !f->work[i]) continue;
        size_t owner = (i - f->locals) / f->width;
        f->nextEdge[n] = f->firstEdge[owner];
        f->firstEdge[owner] = (uint32_t)n + 1;
    }
}

/** @brief Compare exit cells in the original row-major traversal order. */
static int orderEdge(const void *left, const void *right) {
    const MirExitEdge *a = left, *b = right;
    if (a->site != b->site) return a->site < b->site ? -1 : 1;
    return (a->field > b->field) - (a->field < b->field);
}

/** @brief Retain exactly the graph reachable from this exit's roots. Each
 * touched cell occurs once. Restore field order for dumps and replay keys. */
static void saveExit(Arena *arena, Flow *f, MirExit *x) {
    size_t count = 0;
    for (Set s = x->live; s; s = s->rest)
        for (uint32_t e = f->firstEdge[s->id]; e; e = f->nextEdge[e-1]) ++count;
    if (!count) return;
    MirExitEdge *edges = arenaAlloc(arena, count * sizeof *edges);
    for (Set s = x->live; s; s = s->rest) {
        for (uint32_t e = f->firstEdge[s->id]; e; e = f->nextEdge[e-1]) {
            size_t i = f->touched[e-1];
            edges[x->edgeCount++] = (MirExitEdge){s->id, (i - f->locals) % f->width, f->work[i]};
        }
    }
    if (count > 1) qsort(edges, count, sizeof *edges, orderEdge);
    x->edges = edges;
}

/** @brief Close a root set over the indexed exit edges. */
static Set reachable(Flow *f, Set roots) {
    Set seen = 0;
    for (Set todo; (todo = mirWithout(roots, seen)); ) {
        /* The input sets are immutable and roots only grows. Consume the
         * whole frontier, sharing the existing sorted tail instead of
         * interning a different prefix for each successive site. */
        seen = roots;
        for (Set s = todo; s; s = s->rest)
            for (uint32_t e = f->firstEdge[s->id]; e; e = f->nextEdge[e-1])
                mirInclude(&roots, f->work[f->touched[e-1]]);
    }
    return roots;
}

/** @brief Collapse formal projections to their owning ABI parameter indices.
 *
 * Ordinary effect masks use ABI parameter numbers. Never export a
 * body-local field bit or mistake it for freshly allocated storage. */
static Set parameterRoots(Flow *f, Set sites) {
    Set roots = mirIntersect(sites, f->params);
    size_t begin = f->fn->params.len, end = begin + mirCount(f->projectionSites);
    for (Set s = sites; s && s->id < end; s = s->rest)
        if (s->id >= begin)
            mirInclude(&roots, mirOne(f->pool, f->projections[s->id].parameter));
    return roots;
}

/** @brief Summarize effects as ABI parameters and an optional fresh-site marker. */
static Set project(Flow *f, Set set) {
    Set roots = parameterRoots(f, set);
    return mirWithout(set, mirUnion(f->params, f->projectionSites)) ?
           mirUnion(roots, mirOne(f->pool, MIR_FRESH_SITE)) : roots;
}

/** @brief Combine ABI parameters with all symbolic projections rooted at them. */
static Set formalSites(Flow *f) { return f->formals; }

/** @brief Projection ids occupy the consecutive interval immediately after
 * all parameters. Scalar parameters are not roots. */
static size_t exportedId(Flow *f, size_t id) {
    size_t start = f->fn->params.len;
    bool formal = id < start ? mirHas(f->params, id) : id - start < mirCount(f->projectionSites);
    return formal ? id : MIR_FRESH_SITE;
}

/** @brief Preserve formal field paths in a call summary and collapse private sites to fresh. */
static Set exported(Flow *f, Set sites) {
    if (!sites) return NULL;
    if (mirSingle(sites)) return exportedId(f, sites->id) == sites->id ?
                                 sites : mirOne(f->pool, MIR_FRESH_SITE);
    Set formal = mirIntersect(sites, formalSites(f));
    return formal == sites ? formal : mirUnion(formal, mirOne(f->pool, MIR_FRESH_SITE));
}

/** @brief Look up the symbolic field path rooted at a formal parameter. */
static Set projection(Flow *f, size_t param, const char *key) {
    for (Set s = f->projectionSites; s; s = s->rest) {
        size_t id = s->id;
        const MirProjection *path = &f->projections[id];
        if (path->parent == param && !strcmp(path->field, key)) return mirOne(f->pool, id);
    }
    return 0;
}

/** @brief Different formal roots may alias an enclosing record and
 * one interior row. Compare complete components, never text fragments. */
static bool pathSuffix(const char *path, const char *tail) {
    size_t n = strlen(path), m = strlen(tail);
    return n >= m && (n == m || path[n - m - 1] == '.') && !strcmp(path + n - m, tail);
}

/** @brief Resolve field reads from current owners and record unsupported heap accesses. */
static Set memberSources(Flow *f, MirInst *i, Set owners, const char *key) {
    Set result = 0;
    size_t field = indexOf(f->fieldNames, f->width, key);
    if (field == f->width) {
        issue(f, i, MIR_GAP_HEAP);
        return 0;
    }
    for (Set s = owners; s; s = s->rest) {
        size_t j = s->id;
        if (exportedId(f, j) != MIR_FRESH_SITE && mirHas(*edge(f, f->siteCount, field), j)) {
            Set path = projection(f, j, key);
            if (!path && mirHas(f->projectionSites, j) &&
                f->ownerTypes[j] == f->ownerTypes[f->projections[j].parent] &&
                !strcmp(f->projections[j].field, key)) {
                path = mirOne(f->pool, j);
                if (!mirOverlaps(f->repeatedReads, path)) f->grew = true;
                mirInclude(&f->repeatedReads, path);
            }
            /* Fold a recursive occurrence onto the outgoing transitions of
             * its nearest like-typed ancestor. Keep the extra parent so the
             * caller expands mixed paths (left.right, node.edge.to, ...). */
            if (!path && mirHas(f->projectionSites, j) && f->ownerTypes[j]) {
                size_t ancestor = j;
                while (mirHas(f->projectionSites, ancestor)) {
                    ancestor = f->projections[ancestor].parent;
                    if (f->ownerTypes[ancestor] != f->ownerTypes[j]) continue;
                    path = projection(f, ancestor, key);
                    if (path) f->grew |= mirInclude(&f->backEdges[path->id], mirOne(f->pool,j));
                    break;
                }
            }
            if (!path) issue(f, i, MIR_GAP_HEAP);
            mirInclude(&f->usedPaths, path);
            mirInclude(&result, path);
        }
        if (*edge(f, j, 0)) issue(f, i, MIR_GAP_HEAP);
        mirInclude(&result, *edge(f, j, field));
        mirInclude(&result, *edge(f, j, 0));
    }
    /* Different input names can denote one object. Include writes
     * through other formal roots when reading an incoming heap. */
    if (mirOverlaps(owners, formalSites(f))) {
        /* Every non-empty edge is in touched. Skip locals, non-formal
         * owners and the final preservation row without scanning the
         * entire product of formal projections and possible fields. */
        size_t begin = f->fn->params.len, end = begin + mirCount(f->projectionSites);
        for (size_t n = 0; n < f->touchedCount; n++) {
            size_t index = f->touched[n];
            Set writes = f->work[index];
            if (!writes || index < f->locals || index >= f->locals + end * f->width) continue;
            size_t id = (index - f->locals) / f->width;
            size_t k = (index - f->locals) % f->width;
            if (!k || (id < begin && !mirHas(f->params, id)) || mirHas(owners, id)) continue;
            if (!(k == field || pathSuffix(f->fieldNames[k], key) || pathSuffix(key, f->fieldNames[k])))
                continue;
            /* A suffix may be common to two generic instantiations.
             * Distinct typed fields cannot alias just because both are
             * called vals. Retain all candidates with unknown layout. */
            MirTypeId stored = leafObject(f->moduleIR, f->ownerTypes[id], f->fieldNames[k]);
            if (!stored) stored = f->typedLeaves[k];
            for (Set o = owners; o; o = o->rest) {
                MirTypeId read = leafObject(f->moduleIR, f->ownerTypes[o->id], key);
                if (!read) read = f->typedLeaves[field];
                if (read && stored && read != stored) continue;
                mirInclude(&result, writes);
                break;
            }
        }
    }
    return result;
}

/** @brief Accumulate all writes observed for possible owners across solver iterations. */
static void remember(Flow *f, Set owners, Set values) {
    /* A later write can feed an earlier foreign result on replay. */
    for (; owners; owners = owners->rest) f->grew |= mirInclude(&f->writes[owners->id], values);
}

/** @brief Kill a previous field edge only for a strong update on a unique owner.
 *
 * No kill on a join of possible bases, an allocation inside a loop,
 * or a proxy representing several objects from the same call. */
static void replaceField(Flow *f, Set owners, size_t field) {
    if (!mirSingle(owners) || strstr(f->fieldNames[field], "[*]")) return;
    size_t j = owners->id;
    bool formal = exportedId(f, j) != MIR_FRESH_SITE;
    if (!formal && !f->sites[j].unique) return;
    /* A recursive projection denotes every reachable hop. */
    if (j < f->fn->params.len + mirCount(f->projectionSites) && f->recursivePaths[j]) return;
    *writeEdge(f, j, field) = 0;
    if (formal) *writeEdge(f, f->siteCount, field) = mirWithout(*edge(f, f->siteCount, field), owners);
}

/** @brief Resolve a relative member against the actual containing site.
 * An interior pointer held in a binding may refer to any compatible sibling.
 * Match all suffixes in that case and forbid strong updates of a union. */
static Set memberFields(MirFlow *unit, Flow *f, MirInst *base, size_t owner, const char *key) {
    MirInst *root = addressBase(base);
    /* A call proxy may stand for both a returned table and its nested
     * storage. Resolve the concrete receiver path for each use. */
    MirTypeId object = f->sites[owner].proxy ? objectType(unit->moduleIR, root) : f->ownerTypes[owner];
    /* Reborrowing raw storage through a typed view preserves the storage
     * identity. The index path denotes an element of the exposed view. */
    const MirType *physical = mirType(unit->moduleIR, object);
    MirTypeId logical = objectType(unit->moduleIR, root);
    if (physical && physical->kind == MT_BYTES && mirIsView(mirType(unit->moduleIR, logical)))
        object = logical;
    bool direct = !object || !base || object == logical;
    if (direct && root == base) {
        size_t k = indexOf(f->fieldNames, f->width, key);
        return k < f->width ? mirOne(f->pool, k) : NULL;
    }
    Set fields = 0;
    Vec *paths = borrowPaths(unit, object ? object : objectType(unit->moduleIR, root));
    for (size_t j = 0; j < paths->len; j++) {
        const char *path = *(const char **)vecAt(paths, j);
        for (const char *start = path; start; ) {
            const char *tail = base != root ? relativePath(base, start) : start;
            if (tail && (!strcmp(tail, key) || (!strcmp(key, "<slot>") && (!*tail || !direct)))) {
                size_t k = indexOf(f->fieldNames, f->width, path);
                if (k < f->width) mirInclude(&fields, mirOne(f->pool, k));
                break;
            }
            if (direct) break;
            start = strchr(start, '.');
            if (start) start++;
        }
    }
    return fields;
}

/** @brief Read using the actual address expression before applying writes. */
static Set readMember(MirFlow *unit, Flow *f, MirInst *at, MirInst *base, Set owners, const char *key) {
    Set result = NULL;
    for (Set s = owners; s; s = s->rest) {
        Set fields = memberFields(unit, f, base, s->id, key);
        if (!fields) issue(f, at, MIR_GAP_HEAP);
        for (; fields; fields = fields->rest)
            mirInclude(&result, memberSources(f, at, mirOne(f->pool, s->id), f->fieldNames[fields->id]));
    }
    return result;
}

/** @brief Translate direct addresses exactly. Unknown aliases weakly add
 * every feasible edge and never remove a sibling's contents. */
static void writeMember(MirFlow *unit, Flow *f, MirInst *at, MirInst *base, Set owners,
                        const char *key, bool replace, Set values) {
    for (Set s = owners; s; s = s->rest) {
        Set fields = memberFields(unit, f, base, s->id, key);
        if (!fields) issue(f, at, MIR_GAP_HEAP);
        if (replace && mirSingle(fields)) replaceField(f, owners, fields->id);
        for (; fields; fields = fields->rest) mirInclude(writeEdge(f, s->id, fields->id), values);
    }
}

/** @brief Rebase callee source sets onto actual arguments and the caller's fresh result. */
Set mirSubstituteSites(Set mask, const Set *args, Set fresh) {
    Set v = NULL;
    for (; mask; mask = mask->rest)
        mirInclude(&v, mask->id == MIR_FRESH_SITE ? fresh : args[mask->id]);
    return v;
}

/** @brief Substitute a fresh leaf with its own proxy for each proven
 * independent output. Other calls retain one conservative proxy. */
static Set outputSite(Flow *f, Set first, Set split, size_t owner) {
    for (size_t j = first->id; split; j++, split = split->rest)
        if (split->id == owner) return mirOne(f->pool, j);
    return first;
}

/** @brief Neither fresh C storage nor a returned alias means a Native Arena
 * operand. Without Ret=0 include all reachable argument lifetimes. */
static Set applyForeign(MirFlow *unit, Flow *f, MirInst *i, Set fresh, const MirBoundary *b) {
    MirModule *m = unit->moduleIR;
    const MirType *ret = mirType(m, i->typeId);
    bool borrow = ret && (ret->kind == MT_REF || mirIsView(ret) || mirBorrowedAggregate(m, i->typeId));
    f->effects.external |= mirForeignEffects(b);
    Set result = borrow ? fresh : NULL;
    /* Out-of-frame and static are distinct. A provider that transfers new
     * storage cannot keep the bytes or their contents after handoff. */
    if (borrow && !b->ownedResult) mirInclude(&f->program, fresh);
    for (size_t n = 0; n < i->inputs.len; n++) {
        unsigned bits = mirForeignAccess(m, i, n);
        if (!bits) continue;
        MirInst *arg = i->inputs.data[n];
        Set sources = f->values[arg->id];
        Set formal = mirIntersect(sources, formalSites(f));
        if (bits & MIR_ACCESS_READ) {
            f->effects.operations |= MIR_CAP_READ;
            mirInclude(&f->readSites, formal);
        }
        if (bits & MIR_ACCESS_WRITE) {
            f->effects.operations |= MIR_CAP_WRITE;
            mirInclude(&f->writeSites, formal);
        }
        if (bits & MIR_ACCESS_RETAIN) {
            f->effects.operations |= MIR_CAP_RETAIN;
            f->checkOrigins = true;
            if (f->checkingLifetime &&
                (mirWithout(sources, f->program) || mirOverlaps(sources, f->allocated) ||
                 (!sources && arg->opcode != MIR_NULL && arg->opcode != MIR_STRING)))
                issue(f, i, MIR_GAP_ALIAS);
        }
        if (borrow && !b->freshResult) {
            mirInclude(&result, sources);
            for (Set s = sources; s; s = s->rest) mirInclude(&result, f->writes[s->id]);
        }
    }
    return result;
}

/** @brief Describe storage effects using the same element projections as
 * indexing. View construction preserves the exact backing storage. */
static Set applyMemory(MirFlow *unit, Flow *f, MirInst *i, Primitive op, Set fresh) {
    MirModule *m = unit->moduleIR;
    MirInst *const *args = (MirInst *const *)i->inputs.data;
    for (size_t n = 0; n < i->inputs.len; n++) {
        unsigned bits = mirPrimitiveAccess(op, n);
        Set formal = mirIntersect(f->values[args[n]->id], formalSites(f));
        if (bits & MIR_ACCESS_READ) {
            f->effects.operations |= MIR_CAP_READ;
            mirInclude(&f->readSites, formal);
        }
        if (bits & MIR_ACCESS_WRITE) {
            f->effects.operations |= MIR_CAP_WRITE;
            mirInclude(&f->writeSites, formal);
        }
    }
    if (op == PRIM_VIEW || op == PRIM_BYTE_VIEW) return f->values[args[0]->id];
    if (op == PRIM_COPY || op == PRIM_TAKE || op == PRIM_PUT) {
        MirTypeId item = mirType(m, args[0]->typeId)->element;
        const MirType *t = mirType(m, item);
        if (op == PRIM_COPY && (mirValueObligations(m, item).effective & MIR_VALUE_RESOURCE)) {
            issue(f, i, MIR_GAP_OPERATION);
            return NULL;
        }
        if (mirBorrowedAggregate(m, item)) {
            Vec *paths = borrowPaths(unit, item);
            Vec *indices = borrowPaths(unit, args[0]->typeId);
            if (indices->len != paths->len) {
                issue(f, i, MIR_GAP_HEAP);
                return NULL;
            }
            Set dst = op == PRIM_TAKE ? fresh : f->values[args[0]->id];
            MirInst *src = op == PRIM_PUT ? args[2] : op == PRIM_COPY ? args[1] : args[0];
            Set owners = f->values[src->id];
            for (size_t n = 0; n < paths->len; n++) {
                const char *key = *(const char **)vecAt(paths, n);
                const char *indexed = *(const char **)vecAt(indices, n);
                Set copied = op == PRIM_PUT ? memberSources(f, i, owners, key) :
                             readMember(unit, f, i, src, owners, indexed);
                remember(f, dst, copied);
                if (op == PRIM_TAKE) {
                    size_t k = indexOf(f->fieldNames, f->width, key);
                    if (k == f->width) issue(f, i, MIR_GAP_HEAP);
                    else for (Set s = dst; s; s = s->rest) mirInclude(writeEdge(f, s->id, k), copied);
                } else writeMember(unit, f, i, args[0], dst, indexed, false, copied);
            }
            if (op == PRIM_TAKE) return dst;
        } else if (mirIsView(t) || t->kind == MT_REF) {
            Set dst = f->values[args[0]->id];
            if (op == PRIM_TAKE) return readMember(unit, f, i, args[0], dst, "[*]");
            Set copied = op == PRIM_PUT ? f->values[args[2]->id] :
                         readMember(unit, f, i, args[1], f->values[args[1]->id], "[*]");
            remember(f, dst, copied);
            writeMember(unit, f, i, args[0], dst, "[*]", false, copied);
        }
    }
    return NULL;
}

/** @brief A task result projects its ticket. A received message carries
 * independent storage. Provider writes do not overwrite the caller's handle. */
static Set applyProtocol(MirFlow *unit, Flow *f, MirInst *i, Set fresh) {
    if (mirCompletesAccess(i)) return f->values[(i->inputs.data[0])->id];
    Effects *e = &f->effects;
    e->external |= MIR_EXT_SHARED;
    for (size_t j = 0; j < i->inputs.len; j++) {
        MirInst *arg = i->inputs.data[j];
        unsigned access = mirProviderAccess(unit->moduleIR, i, j);
        Set sources = mirIntersect(f->values[arg->id], formalSites(f));
        if (access & MIR_ACCESS_READ) {
            e->operations |= MIR_CAP_READ;
            mirInclude(&f->readSites, sources);
        }
        if (access & MIR_ACCESS_WRITE) {
            e->operations |= MIR_CAP_WRITE;
            mirInclude(&f->writeSites, sources);
        }
    }
    if (!mirBorrowedAggregate(unit->moduleIR, i->typeId)) return NULL;
    Vec *paths = borrowPaths(unit, i->typeId);
    for (size_t j = 0; j < paths->len; j++) {
        size_t field = indexOf(f->fieldNames, f->width, *(const char **)vecAt(paths, j));
        if (field == f->width) issue(f, i, MIR_GAP_HEAP);
        else mirInclude(writeEdge(f, fresh->id, field), fresh);
    }
    return fresh;
}

/** @brief Interpret a call's effects and return the possible sources of its result. */
static Set apply(MirFlow *unit, Flow *f, MirInst *i, Set fresh) {
    Effects *e = &f->effects;
    MirOutput output = mirCallSite(unit->moduleIR, i)->output;
    if (output) {
        e->external |= mirOutputEffects(output);
        if (i->inputs.len) {
            MirInst *arg = i->inputs.data[i->inputs.len - 1];
            if (mirType(unit->moduleIR, arg->typeId)->kind == MT_BYTES) {
                e->operations |= MIR_CAP_READ;
                mirInclude(&f->readSites, mirIntersect(f->values[arg->id], formalSites(f)));
            }
        }
        return 0;
    }
    if (mirProviderCall(i)) return applyProtocol(unit, f, i, fresh);
    Primitive op = mirMemoryOp(unit->moduleIR, i);
    if (op) return applyMemory(unit, f, i, op, fresh);
    const MirBoundary *foreign = mirForeign(unit->moduleIR, i);
    if (foreign) return applyForeign(unit, f, i, fresh, foreign);
    MirBodyId target = mirCallee(unit->moduleIR, i);
    Flow *callee = target < unit->len ? &unit->items[target] : NULL;
    if (!callee || callee->limit || i->inputs.len != callee->fn->params.len) {
        issue(f, i, !callee ? MIR_GAP_CALLEE : callee->limit ? MIR_GAP_LIMIT : MIR_GAP_ARITY);
        return 0;
    }
    Effects summary = callee->effects;
    size_t count = i->inputs.len + mirCount(callee->projectionSites);
    while (f->args.len < count) vecPush(&f->args);
    Set *args = (Set *)f->args.data;
    if (count) memset(args, 0, count * sizeof *args);
    for (size_t k = 0; k < i->inputs.len; k++) {
        MirInst *arg = i->inputs.data[k];
        args[k] = f->values[arg->id];
    }
    /* FRESH alone also describes aggregates returned by value. Only
     * propagate allocation identity when the target exports storage. */
    Set split = unit->split[target];
    if (callee->exportsProgram) mirInclude(&f->program, fresh);
    if (summary.escapesAllocation) {
        mirInclude(&f->allocated, fresh);
        for (Set s = split; s; s = s->rest)
            mirInclude(&f->allocated, outputSite(f, fresh, split, s->id));
    }
    if (summary.unknown) issue(f, i, summary.reasons);
    e->external |= summary.external;
    e->operations |= summary.operations;
    e->allocates |= summary.allocates;
    e->activates |= summary.activates;
    /* Extend the argument map with the callee's symbolic members. Use
     * the state at this call, before importing any stores. */
    for (Set paths = callee->usedPaths; paths; paths = paths->rest) {
        size_t id = paths->id;
        const MirProjection *path = &callee->projections[id];
        Set owner = args[path->parent];
        MirInst *actual = path->parent < i->inputs.len ? i->inputs.data[path->parent] : NULL;
        args[id] = readMember(unit, f, i, actual, owner, path->field);
        /* Expand against the caller's current heap, including cycles and
         * collapsed allocation sites. Each site enters the worklist once. */
        if (mirHas(callee->repeatedReads, id)) {
            Set seen = 0;
            for (Set todo; (todo = mirWithout(args[id], seen)); ) {
                mirInclude(&seen, todo);
                mirInclude(&args[id], memberSources(f, i, todo, path->field));
            }
        }
    }
    /* Least solution over actual sites. A back edge can enlarge a child
     * after expansion, including one along an ordinary single-key chain. */
    bool cyclic = false;
    for (Set s = callee->usedPaths; s; s = s->rest)
        if (callee->backEdges[s->id]) cyclic = true;
    while (cyclic) {
        cyclic = false;
        for (Set s = callee->usedPaths; s; s = s->rest) {
            size_t id = s->id;
            const MirProjection *path = &callee->projections[id];
            Set parents = NULL;
            if (path->parent >= i->inputs.len) parents = args[path->parent];
            for (Set b = callee->backEdges[id]; b; b = b->rest) mirInclude(&parents, args[b->id]);
            if (mirHas(callee->repeatedReads,id)) mirInclude(&parents, args[id]);
            if (parents) cyclic |= mirInclude(&args[id], memberSources(f,i,parents,path->field));
        }
    }
    if (f->recording && callee->projectionSites) {
        size_t bytes = (callee->fn->params.len + mirCount(callee->projectionSites)) * sizeof *args;
        f->provenance[i->uid].fieldArguments = memcpy(arenaAlloc(unit->moduleIR->arena, bytes), args, bytes);
    }
    Set formal = mirUnion(f->params, f->projectionSites);
    mirInclude(&f->readSites, mirIntersect(mirSubstituteSites(callee->readSites, args, 0), formal));
    mirInclude(&f->writeSites, mirIntersect(mirSubstituteSites(callee->writeSites, args, 0), formal));
    /* Resolve every kill before the first addition, including aliases
     * reached via different actual field paths. */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t k = 0; k < callee->width; k++) {
            const MirFieldEffect *u = &callee->updates[k];
            if (pass && !u->values) continue;
            for (Set s = pass ? u->owners : u->replaced; s; s = s->rest) {
                size_t id = s->id;
                Set owners = id == MIR_FRESH_SITE ? fresh : args[id];
                MirInst *base = id < i->inputs.len ? i->inputs.data[id] : NULL;
                Set added = pass ? mirSubstituteSites(u->values[mirRow(id, callee->siteCount)], args,
                                                     outputSite(f, fresh, split, id)) : NULL;
                writeMember(unit, f, i, base, owners, callee->fieldNames[k], !pass, added);
            }
        }
    }
    for (Set s = callee->historyOwners; s; s = s->rest) {
        size_t id = s->id;
        remember(f, id == MIR_FRESH_SITE ? fresh : args[id],
                 mirSubstituteSites(callee->history[mirRow(id, callee->siteCount)], args,
                                    outputSite(f, fresh, split, id)));
    }
    return mirSubstituteSites(callee->results, args, fresh);
}

/** @brief Embed or extract a value by renaming its leaves. A local update
 * builds a fresh snapshot and preserves all paths outside the destination. */
static void transferFields(MirFlow *unit, Flow *f, MirInst *i, MirInst *slot,
                           Set base, Set value, Set snapshot) {
    MirInst *owner = slot ? slot : addressBase(i->place.base);
    const MirType *t = mirType(unit->moduleIR, owner->typeId);
    Vec *paths = borrowPaths(unit, t && t->kind == MT_REF ? t->element : owner->typeId);
    if (!paths->len) {
        issue(f, i, MIR_GAP_HEAP);
        return;
    }
    bool load = i->opcode == MIR_LOAD;
    Set destination = load || slot ? snapshot : base;
    if (slot) {
        size_t local = indexOf(f->names, f->locals, slot->place.key);
        if (local == f->locals) {
            issue(f, i, MIR_GAP_BINDING);
            return;
        }
        base = f->work[local];
        if (mirHas(f->shared, local)) {
            /* A loan of the address identifies the mutable slot. Only a
             * load by value snapshots that slot, so all aliases see stores. */
            destination = base = f->slotSites[local];
            slot = NULL;
        } else *writeCell(f, local) = destination;
    }
    bool matched = false;
    for (size_t j = 0; j < paths->len; j++) {
        const char *key = *(const char **)vecAt(paths, j);
        const char *tail = relativePath(i, key);
        if (tail) matched = true;
        else if (!slot) continue;
        Set sources = load || !tail ? readMember(unit, f, i, owner, base, key) :
                      *tail ? memberSources(f, i, value, tail) : value;
        size_t k = indexOf(f->fieldNames, f->width, load ? tail : key);
        if (k == f->width) {
            issue(f, i, MIR_GAP_HEAP);
            continue;
        }
        if (!load && !slot) writeMember(unit, f, i, owner, destination, key, true, sources);
        else for (Set s = destination; s; s = s->rest) mirInclude(writeEdge(f, s->id, k), sources);
        remember(f, destination, sources);
    }
    if (!matched) issue(f, i, MIR_GAP_HEAP);
}

/** @brief Copy borrowed leaves between a value and a mutable record slot.
 * Replacing a binding kills the previous contents, but old copies retain
 * their own edges. The write history still constrains every stored value. */
static void copySlot(MirFlow *unit, Flow *f, MirInst *i, MirTypeId id, Set dst, Set src, bool replace) {
    Vec *paths = borrowPaths(unit, id);
    for (size_t n = 0; n < paths->len; n++) {
        const char *key = *(const char **)vecAt(paths, n);
        size_t k = indexOf(f->fieldNames, f->width, key);
        if (k == f->width) {
            issue(f, i, MIR_GAP_HEAP);
            continue;
        }
        Set sources = memberSources(f, i, src, key);
        if (replace) replaceField(f, dst, k);
        for (Set s = dst; s; s = s->rest) mirInclude(writeEdge(f, s->id, k), sources);
        remember(f, dst, sources);
    }
}

/** @brief Arrays keep a weak union per borrowed leaf. All elements of a
 * literal are evaluated before their edges are installed. */
static void initializeArray(MirFlow *unit, Flow *f, MirInst *i, Set result) {
    Vec *paths = borrowPaths(unit, i->typeId);
    for (size_t t = 0; t < paths->len; t++) {
        const char *key = *(const char **)vecAt(paths, t);
        size_t k = indexOf(f->fieldNames, f->width, key);
        if (k == f->width) {
            issue(f, i, MIR_GAP_HEAP);
            continue;
        }
        for (size_t n = 0; n < i->inputs.len; n++) {
            MirInst *arg = i->inputs.data[n];
            Set values = f->values[arg->id];
            if (key[3]) values = memberSources(f, i, values, key + 4);
            mirInclude(writeEdge(f, result->id, k), values);
            remember(f, result, values);
        }
    }
}

/** @brief A by-value variant field snapshots the same leaf paths as a record.
 * A payload projection removes only its own tag and position prefix. */
static void payloadFields(MirFlow *unit, Flow *f, MirInst *i, MirTypeId owner,
                          const char *prefix, Set dst, Set src) {
    Vec *paths = borrowPaths(unit, owner);
    bool read = i->opcode == MIR_PAYLOAD;
    size_t length = strlen(prefix);
    for (size_t j = 0; j < paths->len; j++) {
        const char *path = *(const char **)vecAt(paths, j);
        if (strncmp(path, prefix, length) || path[length] != '.') continue;
        const char *tail = path + length + 1;
        Set refs = memberSources(f, i, src, read ? path : tail);
        size_t field = indexOf(f->fieldNames, f->width, read ? tail : path);
        if (field == f->width) { issue(f, i, MIR_GAP_HEAP); continue; }
        mirInclude(writeEdge(f, dst->id, field), refs);
        remember(f, dst, refs);
    }
}

/** @brief Simulate one reached block through its first call without a normal continuation. */
static void transfer(MirFlow *unit, Flow *f, MirBlock *b) {
    loadBlock(unit, f, b->id);
    Effects *e = &f->effects;
    for (size_t k = 0; k < b->code.len; k++) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        Set base = i->place.base ? f->values[i->place.base->id] : 0;
        Set v = i->value ? f->values[i->value->id] : 0;
        Set result = 0;
        if (i->opcode == MIR_RESERVE) { f->values[k] = 0; continue; }
        /* Static data has no Arena placement. Keep a program-duration
         * witness on every address and on any borrowed contents. */
        if (i->place.kind == MP_GLOBAL) {
            if (hasSite(unit->moduleIR, i)) {
                Set storage = mirOne(f->pool, f->site[f->first[b->id] + k]);
                if (i->opcode == MIR_STORE) {
                    /* Only the runner's private result slot performs a deep
                     * snapshot. All ordinary global stores retain aliases. */
                    if (!mirSnapshotStore(unit->moduleIR, i)) remember(f, storage, v);
                } else result = storage;
            }
            f->values[k] = result;
            continue;
        }
        if (i->place.kind == MP_LOCAL && i->opcode != MIR_ADDR) {
            size_t j = indexOf(f->names, f->locals, i->place.key);
            if (j == f->locals) issue(f, i, MIR_GAP_BINDING);
            else if (mirHas(f->shared, j)) {
                Set slot = f->slotSites[j];
                if (mirHas(f->descriptors, j)) {
                    if (i->opcode == MIR_STORE) {
                        writeMember(unit, f, i, NULL, slot, "<slot>", true, v);
                        remember(f, slot, v);
                    } else result = memberSources(f, i, slot, "<slot>");
                } else if (i->opcode == MIR_STORE) {
                    copySlot(unit, f, i, i->typeId, slot, v, true);
                    *writeCell(f, j) = slot;
                } else {
                    result = mirOne(f->pool, f->site[f->first[b->id] + k]);
                    copySlot(unit, f, i, i->typeId, result, slot, false);
                }
            } else if (i->opcode == MIR_STORE) {
                *writeCell(f, j) = v;
            } else result = f->work[j];
            f->values[k] = result;
            continue;
        }
        switch (mirOperation(i->opcode)) {
        case MIR_ADDR:
            if (f->provenance[i->uid].gaps & MIR_GAP_HEAP) issue(f, i, MIR_GAP_HEAP);
            /* Interior references share their owner's region. They never
             * become independent allocation sites or unique heap objects. */
            if (i->place.base) {
                result = base;
                if (!base) {
                    f->checkOrigins = true;
                    if (f->checkingLifetime && !mirEmptyRefinement(unit->moduleIR, f->fn, i->place.base))
                        issue(f, i, MIR_GAP_SOURCE);
                }
                break;
            }
            if (indexOf(f->names, f->locals, i->place.key) == f->locals) issue(f, i, MIR_GAP_BINDING);
            result = mirOne(f->pool, f->site[f->first[b->id] + k]);
            break;
        case MIR_CONSTRUCT: case MIR_ALLOC:
            if (i->opcode == MIR_VARIANT) {
                const char *const *keys = mirPayloadKeys(unit->moduleIR, i);
                if (!keys) break;
                size_t id = f->site[f->first[b->id] + k];
                result = mirOne(f->pool, id);
                for (size_t n = 0; n < i->inputs.len; n++) {
                    if (!keys[n]) continue;
                    MirInst *arg = i->inputs.data[n];
                    Set src = f->values[arg->id];
                    if (mirBorrowedAggregate(unit->moduleIR, arg->typeId)) {
                        payloadFields(unit, f, i, i->typeId, keys[n], result, src);
                        continue;
                    }
                    size_t field = indexOf(f->fieldNames, f->width, keys[n]);
                    if (field == f->width) { issue(f, i, MIR_GAP_HEAP); continue; }
                    mirInclude(writeEdge(f, id, field), src);
                    remember(f, result, src);
                }
                break;
            }
            if (i->opcode == MIR_ALLOC) {
                if (i->data.reuse) mirInclude(&f->reusable, mirOne(f->pool, i->uid));
                e->allocates = true;
                e->operations |= MIR_CAP_ALLOC;
                const MirType *payload = mirType(unit->moduleIR, i->data.payload);
                if (payload && payload->kind == MT_COROUTINE) e->activates = true;
            }
            result = mirOne(f->pool, f->site[f->first[b->id] + k]);
            if (i->opcode == MIR_AGGREGATE && i->inputs.len) initializeArray(unit, f, i, result);
            break;
        case MIR_LOAD: case MIR_STORE: {
            /* Record the operation even when its base has no known site. */
            e->operations |= i->opcode == MIR_LOAD ? MIR_CAP_READ : MIR_CAP_WRITE;
            if (i->opcode == MIR_STORE && i->isRef) e->operations |= MIR_CAP_RETAIN;
            if (i->opcode == MIR_LOAD) mirInclude(&f->readSites, mirIntersect(base, formalSites(f)));
            else mirInclude(&f->writeSites, mirIntersect(base, formalSites(f)));
            if (!i->isRef) break;
            if (i->opcode == MIR_LOAD && i->place.kind == MP_FIELD && !strcmp(i->place.key, "data")) {
                const MirType *ptr = mirType(unit->moduleIR, i->place.base->typeId);
                bool slot = ptr && ptr->kind == MT_REF;
                if (mirIsView(slot ? mirType(unit->moduleIR, ptr->element) : ptr)) {
                    result = slot ? readMember(unit, f, i, i->place.base, base, "<slot>") : base;
                    break;
                }
            }
            if (i->place.kind == MP_DEREF && mirBorrowedAggregate(unit->moduleIR, i->typeId)) {
                bool load = i->opcode == MIR_LOAD;
                if (load) result = mirOne(f->pool, f->site[f->first[b->id] + k]);
                Vec *paths = borrowPaths(unit, i->typeId);
                for (size_t j = 0; j < paths->len; j++) {
                    const char *key = *(const char **)vecAt(paths, j);
                    Set values = readMember(unit, f, i, load ? i->place.base : NULL, load ? base : v, key);
                    writeMember(unit, f, i, load ? NULL : i->place.base, load ? result : base, key, !load, values);
                    remember(f, load ? result : base, values);
                }
                break;
            }
            MirInst *slot = updatedSlot(unit->moduleIR, i);
            if (slot || nestedField(unit->moduleIR, i)) {
                Set snapshot = mirOne(f->pool, f->site[f->first[b->id] + k]);
                transferFields(unit, f, i, slot, base, v, snapshot);
                if (i->opcode == MIR_LOAD) result = snapshot;
                break;
            }
            if (i->opcode == MIR_LOAD) {
                result = readMember(unit, f, i, i->place.base, base, mirPlaceKey(&i->place));
                break;
            }
            remember(f, base, v);
            writeMember(unit, f, i, i->place.base, base, mirPlaceKey(&i->place), i->place.kind != MP_INDEX, v);
            break;
        }
        case MIR_PAYLOAD: {
            const char *const *keys = mirPayloadKeys(unit->moduleIR, i);
            const char *key = keys ? keys[i->data.payloadIndex] : NULL;
            MirInst *arg = i->inputs.data[0];
            if (key && mirBorrowedAggregate(unit->moduleIR, i->typeId)) {
                result = mirOne(f->pool, f->site[f->first[b->id] + k]);
                payloadFields(unit, f, i, arg->typeId, key, result, f->values[arg->id]);
            } else if (key) result = memberSources(f, i, f->values[arg->id], key);
            break;
        }
        case MIR_RESERVE: case MIR_ACTIVE: case MIR_END: break;
        case MIR_GAP: issue(f, i, MIR_GAP_OPERATION); break;
        case MIR_CALL:
            if (mirCallSite(unit->moduleIR, i)->partition) e->external |= MIR_EXT_SHARED;
            result = apply(unit, f, i, mirOne(f->pool, f->site[f->first[b->id] + k])); break;
        case MIR_VIEW:
            /* Taking a range borrows the base storage, including on a reslice. */
            result = f->values[(i->inputs.data[0])->id];
            break;
        case MIR_CONST: case MIR_COMPUTE: case MIR_CAST:
        case MIR_SCOPE_EVENT:
        case MIR_IS_VARIANT:
            break;
        }
        f->values[k] = result;
        if (i == f->control[b->id].stop) return;
    }
    if (b->term == MIR_TRAP) {
        e->external |= MIR_EXT_STDERR | MIR_EXT_FLUSH_ALL;
        e->operations |= MIR_CAP_READ;
        mirInclude(&f->readSites, mirIntersect(f->values[b->value->id], formalSites(f)));
    }
}

/** @brief Recognize a stable formal binding independently of the growing source approximation.
 *
 * Prove kills independently of the growing may sets. An initially
 * singleton approximation is not proof of a stable input. Only follow
 * immutable bindings and immutable by-value copies in this pass. */
static Set stableBase(Flow *f, MirInst *v) {
    if (!v || v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL) return 0;
    size_t id = indexOf(f->names, f->fn->params.len, v->place.key);
    return id < f->fn->params.len ? mirIntersect(f->stable, mirOne(f->pool, id)) : 0;
}

/** @brief Select a formal field projection on an immutable by-value parameter. */
static Set stableMember(Flow *f, Set base, const char *key) {
    if (!base) return 0;
    size_t id = base->id;
    MirParam *p = vecAt(&f->fn->params, id);
    return p->kind == MIR_PARAM_FIELDS ? projection(f, id, key) : 0;
}

/** @brief Resolve a strong-update target through a stable formal or its direct member. */
static Set stableOwner(Flow *f, MirInst *v) {
    if (v && v->opcode == MIR_LOAD && v->place.kind == MP_FIELD)
        return stableMember(f, stableBase(f, v->place.base), v->place.key);
    return stableBase(f, v);
}

/** @brief Apply a normal-return guarantee only to an unambiguous path. */
static void killMember(MirFlow *unit, Flow *f, MirInst *base, Set actual, const char *key) {
    if (!mirSingle(actual)) return;
    Set fields = memberFields(unit, f, base, actual->id, key);
    if (mirSingle(fields) && !strstr(f->fieldNames[fields->id], "[*]"))
        *writeCell(f, fields->id) = mirWithout(f->work[fields->id], actual);
}

/** @brief Track incoming fields still preserved through a block of stores and calls. */
static void transferKills(MirFlow *unit, Flow *f, MirBlock *b) {
    loadBlock(unit, f, b->id);
    for (size_t j = 0; j < b->code.len; j++) {
        MirInst *i = *(MirInst **)vecAt(&b->code, j);
        if (i->opcode == MIR_STORE && i->place.kind == MP_DEREF && i->isRef) {
            Set actual = stableOwner(f, addressBase(i->place.base));
            if (mirBorrowedAggregate(unit->moduleIR, i->typeId)) {
                Vec *paths = borrowPaths(unit, i->typeId);
                for (size_t p = 0; p < paths->len; p++)
                    killMember(unit, f, i->place.base, actual, *(const char **)vecAt(paths, p));
            } else killMember(unit, f, i->place.base, actual, "<slot>");
        }
        if (i->opcode == MIR_STORE && i->place.kind == MP_FIELD && i->isRef) {
            MirInst *root = addressBase(i->place.base);
            Set actual = stableOwner(f, root);
            if (actual && nestedField(unit->moduleIR, i)) {
                Vec *paths = borrowPaths(unit, objectType(unit->moduleIR, root));
                for (size_t p = 0; p < paths->len; p++) {
                    const char *key = *(const char **)vecAt(paths, p);
                    if (relativePath(i, key)) killMember(unit, f, root, actual, key);
                }
            } else killMember(unit, f, i->place.base, actual, i->place.key);
        }
        if (i->opcode != MIR_CALL || mirProviderCall(i) || mirCallSite(unit->moduleIR, i)->output) continue;
        MirBodyId id = mirCallee(unit->moduleIR, i);
        if (id >= unit->len) continue;
        Flow *callee = &unit->items[id];
        if (callee->limit || callee->fn->params.len != i->inputs.len) continue;
        for (size_t k = 1; k < callee->width; k++) {
            Set kill = callee->updates[k].replaced;
            if (!kill) continue;
            for (; kill; kill = kill->rest) {
                size_t site = kill->id;
                const MirProjection *path = site < i->inputs.len ? NULL : &callee->projections[site];
                MirInst *arg = i->inputs.data[path ? path->parameter : site];
                if (path && path->parent != path->parameter) continue;
                Set actual = path ? stableMember(f, stableBase(f, arg), path->field) :
                                    stableOwner(f, addressBase(arg));
                killMember(unit, f, path ? NULL : arg, actual, callee->fieldNames[k]);
            }
        }
    }
}

/** @brief Iterate reachable block inputs for either preservation or ordinary heap flow.
 *
 * Both passes join by union. For the kill proof a bit means that at
 * least one path still preserves the field present on entry. */
static void runBlocks(MirFlow *unit, Flow *f, bool kills) {
    size_t n = f->fn->blocks.len, stride = kills ? f->width : f->cells;
    memset(f->seen, 0, n * sizeof(bool));
    for (size_t j = 0; j < n; j++) f->inputs[j].len = 0;
    beginBlock(unit, f);
    if (!kills)
        for (Set s = f->params; s; s = s->rest) *writeCell(f, s->id) = mirOne(f->pool, s->id);
    for (size_t k = 0; k < f->width; k++)
        *writeCell(f, stride - f->width + k) = formalSites(f);
    if (!kills && f->shared) {
        for (Set s = f->shared; s && s->id < f->fn->params.len; s = s->rest) {
            MirParam *p = vecAt(&f->fn->params, s->id);
            if (mirHas(f->descriptors, s->id)) {
                writeMember(unit, f, NULL, NULL, f->slotSites[s->id], "<slot>", true, f->work[s->id]);
                remember(f, f->slotSites[s->id], f->work[s->id]);
            } else copySlot(unit, f, NULL, p->typeId, f->slotSites[s->id], f->work[s->id], true);
            *writeCell(f, s->id) = f->slotSites[s->id];
        }
    }
    joinBlock(f, 0);
    f->pending[0] = f->seen[0] = true;
    size_t queued = 1, head = 0;
    f->queue[0] = 0;
    while (queued) {
        size_t j = f->queue[head];
        head = (head + 1) % n;
        f->pending[j] = false;
        queued--;
        MirBlock *b = at(f, j);
        if (kills) transferKills(unit, f, b);
        else transfer(unit, f, b);
        if (f->control[j].stop) continue;
        MirBlock *succ[] = {b->yes, b->no};
        for (int k = 0; k < 2 && succ[k]; k++) {
            size_t id = succ[k]->id;
            /* First arrival schedules even an empty input. */
            bool changed = joinBlock(f, id) || !f->seen[id];
            f->seen[id] = true;
            if (changed && !f->pending[id]) {
                f->pending[id] = true;
                f->queue[(head + queued) % n] = id;
                queued++;
            }
        }
    }
}

/** @brief Record formal fields overwritten on every normal return path. */
static bool proveKills(MirFlow *unit, Flow *f) {
    if (!f->params || f->width == 1) return false;
    runBlocks(unit, f, true);
    bool returns = false, changed = false;
    Set *preserved = f->values;
    memset(preserved, 0, f->width * sizeof *preserved);
    for (size_t j = 0; j < f->fn->blocks.len; j++) {
        MirBlock *b = at(f, j);
        if (!f->seen[j] || f->control[j].stop || !mirFinalReturn(b)) continue;
        returns = true;
        transferKills(unit, f, b);
        for (size_t k = 1; k < f->width; k++) mirInclude(&preserved[k], f->work[k]);
    }
    if (!returns) return false;
    for (size_t k = 1; k < f->width; k++) {
        MirFieldEffect *u = &f->updates[k];
        Set replaced = mirWithout(formalSites(f), preserved[k]);
        changed |= mirInclude(&u->replaced, replaced);
        mirInclude(&u->owners, replaced);
    }
    return changed;
}

/** @brief Union summary facts and signal whether another solver visit may be needed. */
static void grow(Flow *f, Set *dst, Set bits) {
    f->grew |= mirInclude(dst, bits);
}

/** @brief Export heap edges visible through returned values and formal paths at one exit.
 *
 * A single call site represents all escaping locals. Keep field names
 * on this proxy, but never strong-update it. Do not export private
 * temporaries unrelated to any formal or returned object. */
static void exportExit(MirFlow *unit, Flow *f, Set roots) {
    grow(f, &f->results, exported(f, roots));
    Set live = reachable(f, mirUnion(roots, formalSites(f)));
    /* Descending insertion shares canonical tails. Re-exporting an existing
     * row need not intern (or even search for) its owner again. */
    Vec *ids = &unit->reverse;
    for (Set s = live; s; s = s->rest)
        if (f->firstEdge[s->id]) *(size_t *)vecPush(ids) = s->id;
    while (ids->len) {
        size_t j = *(size_t *)vecAt(ids, ids->len - 1);
        --ids->len;
        size_t owner = exportedId(f, j), row = mirRow(owner, f->siteCount);
        for (uint32_t e = f->firstEdge[j]; e; e = f->nextEdge[e-1]) {
            size_t cell = f->touched[e-1], k = (cell - f->locals) % f->width;
            Set values = f->work[cell];
            MirFieldEffect *u = &f->updates[k];
            if (!u->values)
                u->values = arenaAllocZero(unit->moduleIR->arena, (f->siteCount + 1) * sizeof(Set));
            if (!u->values[row]) mirInclude(&u->owners, mirOne(f->pool, owner));
            grow(f, &u->values[row], exported(f, values));
        }
    }
    Set seen = 0;
    for (Set todo; (todo = mirWithout(live, seen)); ) {
        seen = live;
        for (Set s = todo; s; s = s->rest) {
            Set values = f->writes[s->id];
            if (!values) continue;
            mirInclude(&live, values);
            /* An overwritten write still has a full lifetime obligation. */
            f->effects.escapesAllocation |= mirOverlaps(values, f->allocated);
            size_t owner = exportedId(f, s->id), row = mirRow(owner, f->siteCount);
            if (!f->history[row]) mirInclude(&f->historyOwners, mirOne(f->pool, owner));
            grow(f, &f->history[row], exported(f, values));
        }
    }
}

/** @brief Look for a writable handle transferred by value. Stop at each reference
 * boundary, including recursive types, and use the declared result permission. */
static bool exportsWrite(MirModule *m, MirTypeId id, size_t depth) {
    if (depth > m->types.len) return true;
    const MirType *t = mirType(m, id);
    if (!t) return false;
    if (t->kind == MT_REF || mirIsView(t)) return t->writable;
    if (t->kind == MT_ARRAY) return exportsWrite(m, t->element, depth + 1);
    const MirRecord *r = mirRecord(m, id);
    for (size_t k = 0; r && k < r->count; k++)
        if (exportsWrite(m, r->fields[k].type, depth + 1)) return true;
    const MirEnum *e = mirEnum(m, id);
    for (size_t k = 0; e && k < e->count; k++)
        for (size_t n = 0; n < e->variants[k].count; n++)
            if (exportsWrite(m, e->variants[k].payloadTypes[n], depth + 1)) return true;
    return false;
}

/** @brief Recompute a body's flow summary and report changes visible to dependent callers. */
static bool solve(MirFlow *unit, Flow *f) {
    size_t n = f->fn->blocks.len;
    Effects old = f->effects;
    bool staticBefore = f->exportsProgram;
    Set oldPaths = f->usedPaths, oldReads = f->readSites, oldWrites = f->writeSites;
    f->grew = false;
    runBlocks(unit, f, false);
    /* Extract exit facts only after local convergence. */
    for (size_t j = 0; j < n; j++) {
        MirBlock *b = at(f, j);
        if (!f->seen[j] || f->control[j].stop || !mirFinalReturn(b)) continue;
        transfer(unit, f, b);
        Set roots = b->value ? f->values[b->value->id] : 0;
        if (b->value && b->value->opcode != MIR_NULL && (roots || !mirIsScalarOp(b->value->opcode)))
            f->effects.operations |= MIR_CAP_RETAIN;
        indexExit(f);
        exportExit(unit, f, roots);
        mirInclude(&f->resultProjections, mirIntersect(roots, f->projectionSites));
        mirInclude(&f->effects.result, project(f, roots));
        Set returned = reachable(f, roots);
        if (f->fn->decl->closure && exportsWrite(f->moduleIR, f->fn->decl->returnType, 0))
            mirInclude(&f->exportedWrites, mirIntersect(returned, f->projectionSites));
        mirInclude(&f->effects.retained, parameterRoots(f, returned));
        f->effects.escapesAllocation |= mirOverlaps(returned, f->allocated);
        f->exportsProgram |= mirOverlaps(returned, f->program);
        for (Set s = formalSites(f); s; s = s->rest) {
            size_t k = (size_t)s->id;
            if (!f->firstEdge[k]) continue;
            Set self = mirOne(f->pool, k);
            Set stored = mirWithout(reachable(f, self), self);
            size_t root = k < f->fn->params.len ? k : f->projections[k].parameter;
            grow(f, &f->effects.stores[root], project(f, stored));
            if (root && f->fn->decl->closure && mirOverlaps(stored, f->projectionSites)) {
                MirTypeId id = *(MirTypeId *)vecAt(&f->fn->decl->parameterTypes, root);
                const MirType *param = mirType(f->moduleIR, id);
                if (param && param->kind == MT_REF && exportsWrite(f->moduleIR, param->element, 0))
                    mirInclude(&f->exportedWrites, mirIntersect(stored, f->projectionSites));
            }
            f->effects.escapesAllocation |= mirOverlaps(stored, f->allocated);
            f->exportsProgram |= mirOverlaps(stored, f->program);
        }
    }
    f->effects.reads = parameterRoots(f, f->readSites);
    f->effects.writes = parameterRoots(f, f->writeSites);
    return staticBefore != f->exportsProgram || oldReads != f->readSites || oldWrites != f->writeSites ||
           f->grew || oldPaths != f->usedPaths || old.escapesAllocation != f->effects.escapesAllocation ||
           old.external != f->effects.external || old.operations != f->effects.operations || old.reasons != f->effects.reasons ||
           old.reads != f->effects.reads || old.writes != f->effects.writes ||
           old.result != f->effects.result || old.retained != f->effects.retained ||
           old.allocates != f->effects.allocates || old.activates != f->effects.activates ||
           old.unknown != f->effects.unknown;
}

/** @brief Only split disjoint leaf allocations. A fresh value returned by
 * the function, holding another object, shared by two roots, or written
 * through an unbound projection keeps the common proxy. Include history
 * so two overwritten stores cannot erase evidence of sharing. */
static Set independentOutputs(Flow *f) {
    if (f->limit || f->effects.unknown || !f->effects.escapesAllocation ||
        mirHas(f->historyOwners, MIR_FRESH_SITE) || mirHas(f->results, MIR_FRESH_SITE)) return NULL;
    Set outputs = NULL, seen = NULL;
    for (Set s = f->historyOwners; s; s = s->rest) {
        size_t owner = s->id;
        if (!mirHas(f->history[owner], MIR_FRESH_SITE)) continue;
        if (!mirHas(f->params, owner)) return NULL;
        Set fresh = mirWithout(f->writes[owner], formalSites(f));
        if (!fresh || mirWithout(fresh, f->allocated) || mirOverlaps(seen, fresh)) return NULL;
        mirInclude(&seen, fresh);
        mirInclude(&outputs, mirOne(f->pool, owner));
    }
    return mirCount(outputs) > 1 ? outputs : NULL;
}

/** @brief Queue an analyzable function at most once until its next visit. */
static void schedule(MirFlow *unit, size_t id) {
    if (unit->items[id].limit || unit->pending[id]) return;
    unit->pending[id] = true;
    unit->queue[(unit->head + unit->queued++) % unit->len] = id;
}

/** @brief Schedule dependents of a function whose summary has grown. */
static void notifyCallers(MirFlow *unit, size_t id) {
    Vec *edges = &unit->callers[id];
    for (size_t j = 0; j < edges->len; j++)
        schedule(unit, *(size_t *)vecAt(edges, j));
}

/** @brief Allocate a bounded work queue and reverse call dependencies for this module. */
static void initSchedule(MirFlow *unit) {
    Arena *a = &unit->scratch;
    unit->pending = arenaAllocZero(a, unit->len * sizeof *unit->pending);
    unit->queue = arenaAlloc(a, unit->len * sizeof *unit->queue);
    unit->callers = arenaAlloc(a, unit->len * sizeof *unit->callers);
    for (size_t j = 0; j < unit->len; j++)
        vecInit(&unit->callers[j], a, sizeof(size_t));
    MirModule *m = unit->moduleIR;
    for (size_t j = 0; j < m->calls.len; j++) {
        const MirCallSite *site = vecAt(&m->calls, j);
        const MirDecl *d = mirDecl(m, site->declId);
        if (d && d->bodyId < unit->len && site->caller < unit->len)
            *(size_t *)vecPush(&unit->callers[d->bodyId]) = site->caller;
    }
}

/** @brief Process pending preservation proofs or flow summaries until no dependents change. */
static void converge(MirFlow *unit, bool kills) {
    while (unit->queued) {
        size_t id = unit->queue[unit->head];
        unit->head = (unit->head + 1) % unit->len;
        unit->queued--;
        unit->pending[id] = false;
        Flow *f = &unit->items[id];
        if (kills ? proveKills(unit, f) : solve(unit, f)) {
            /* Recursive projections can change the body's own reads even
             * when there is no explicit self-call. */
            if (!kills) schedule(unit, id);
            notifyCallers(unit, id);
        }
    }
}

/** @brief Refine only callers whose callee has gained a new proof. Each
 * body can gain it once. Unresolved recursive cycles stay conservative. */
static bool refineOutputs(MirFlow *unit, MirOrigins *origins) {
    Set changed = NULL;
    for (size_t j = 0; j < unit->len; j++) {
        if (unit->split[j]) continue;
        Flow *f = &unit->items[j];
        unit->split[j] = independentOutputs(f);
        if (unit->split[j]) mirInclude(&changed, mirOne(f->pool, j));
    }
    if (!changed) return false;
    /* Refinement may replace the active body, including its touched count. */
    if (unit->active) clearWork(unit->active);
    unit->active = NULL;
    Set callers = NULL;
    for (Set s = changed; s; s = s->rest) {
        Vec *edges = &unit->callers[s->id];
        for (size_t j = 0; j < edges->len; j++)
            mirInclude(&callers, mirOne(changed->pool, *(size_t *)vecAt(edges, j)));
    }
    for (Set s = callers; s; s = s->rest) {
        Flow *f = &unit->items[s->id];
        if (f->limit) continue;
        *f = (Flow){.fn = f->fn, .moduleIR = unit->moduleIR,
                    .control = f->control, .pool = f->pool, .provenance = f->provenance,
                    .fieldNames = f->fieldNames, .width = f->width};
        f->limit = prepare(unit, f, origins);
    }
    return callers != NULL;
}

/** @brief Solve interprocedural heap effects and retain provenance for reachable instructions. */
MirFacts *mirSolve(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    MirOrigins *origins = a->origins;
    MirProvenance *values = a->values;
    const MirControl *returns = a->control;
    MirFlow *unit = arenaAllocZero(m->arena, sizeof *unit);
    arenaInit(&unit->scratch, 0);
    vecInit(&unit->reverse, &unit->scratch, sizeof(size_t));
    unit->moduleIR = m;
    MirSetPool *pool = mirSetPool(m->arena);
    unit->len = m->bodies.len;
    unit->split = arenaAllocZero(m->arena, (1 + unit->len) * sizeof(Set));
    unit->paths = arenaAllocZero(m->arena, (1 + m->types.len) * sizeof(Vec));
    unit->items = arenaAllocZero(m->arena, (unit->len + 1) * sizeof(Flow));
    for (size_t j = 0; j < unit->len; j++) {
        Flow *f = &unit->items[j];
        f->fn = vecAt(&m->bodies, j);
        f->moduleIR = m;
        f->control = returns[j].blocks;
        f->provenance = values;
        f->pool = pool;
        intern(m->arena, &f->fieldNames, &f->width, "<call>");
    }
    collectKeys(unit, a);
    for (size_t j = 0; j < unit->len; j++) {
        Flow *f = &unit->items[j];
        if (!f->limit) f->limit = prepare(unit, f, origins);
    }
    initSchedule(unit);
    do {
        size_t cells = 0, sites = 0;
        for (size_t j = 0; j < unit->len; ++j) {
            Flow *f = &unit->items[j];
            if (!f->limit && f->cells > cells) cells = f->cells;
            if (!f->limit && f->siteCount > sites) sites = f->siteCount;
        }
        if (cells > unit->capacity) {
            unit->capacity = cells;
            unit->work = arenaAllocZero(&unit->scratch, cells * sizeof *unit->work);
            unit->marks = arenaAllocZero(&unit->scratch, cells * sizeof *unit->marks);
            unit->touched = arenaAlloc(&unit->scratch, cells * sizeof *unit->touched);
            unit->nextEdge = arenaAlloc(&unit->scratch, cells * sizeof *unit->nextEdge);
        }
        unit->firstEdge = arenaAlloc(&unit->scratch, (sites + 1) * sizeof *unit->firstEdge);
        /* Refinement can replace a body's entire site universe. Seed both
         * passes afresh, then revisit only affected dependencies. The second
         * pass also restores forward block inputs overwritten by proveKills. */
        for (size_t j = 0; j < unit->len; j++) schedule(unit, j);
        converge(unit, true);
        for (size_t j = 0; j < unit->len; j++) schedule(unit, j);
        converge(unit, false);
    } while (refineOutputs(unit, origins));

    /* Missing bases and program-duration origins are meaningful only after
     * solving the whole call graph. Recheck exactly those obligations, then
     * propagate failures through the same summary edges as other gaps. */
    for (size_t j = 0; j < unit->len; j++) {
        Flow *f = &unit->items[j];
        if (f->limit || !f->checkOrigins) continue;
        unsigned old = f->effects.reasons;
        f->checkingLifetime = true;
        for (size_t k = 0; k < f->fn->blocks.len; k++)
            if (f->seen[k]) transfer(unit, f, at(f, k));
        f->checkingLifetime = false;
        if (old != f->effects.reasons) {
            schedule(unit, j);
            notifyCallers(unit, j);
        }
    }
    converge(unit, false);

    MirFacts *facts = arenaAllocZero(m->arena, unit->len * sizeof *facts);
    for (size_t id = 0; id < unit->len; id++) {
        Flow *f = &unit->items[id];
        MirFacts *out = &facts[id];
        out->limit = f->limit;
        if (f->limit) {
            incomplete(&out->effects, MIR_GAP_LIMIT);
            continue;
        }
        f->recording = true;
        out->pool = pool;
        out->effects = f->effects;
        out->updates = f->updates;
        out->historyOwners = f->historyOwners;
        out->history = f->history;
        out->writes = f->writes;
        out->projectionSites = f->projectionSites;
        out->repeatedReads = f->repeatedReads;
        out->resultProjections = f->resultProjections;
        out->writeProjections = mirUnion(f->exportedWrites, mirIntersect(f->writeSites, f->projectionSites));
        out->projections = f->projections;
        out->params = f->params;
        out->reusable = f->reusable;
        out->program = f->program;
        out->sites = f->sites;
        out->fieldNames = f->fieldNames;
        out->siteCount = f->siteCount;
        out->width = f->width;
        Vec exits, captures;
        vecInit(&captures, m->arena, sizeof(MirCapture));
        vecInit(&exits, m->arena, sizeof(MirExit));
        for (size_t j = 0; j < f->fn->blocks.len; j++) {
            MirBlock *b = at(f, j);
            if (!f->seen[j]) continue;
            transfer(unit, f, b);
            for (size_t k = 0; k < b->code.len; k++) {
                MirInst *i = *(MirInst **)vecAt(&b->code, k);
                if (i->opcode == MIR_STORE && i->place.base && i->place.base->opcode == MIR_ENV) {
                    MirInst *v = i->value;
                    const MirUseOrigin *u = v->uid < origins->uses.len ? vecAt(&origins->uses, v->uid) : NULL;
                    MirInst *binding = v;
                    if (u && u->form == MIR_FROM_CLONE && v->opcode == MIR_CALL && v->inputs.len)
                        binding = v->inputs.data[0];
                    const MirType *type = mirType(m, v->typeId);
                    const MirRecord *env = mirRecord(m, i->place.base->typeId);
                    size_t field = mirFieldIndex(env, i->place.key);
                    *(MirCapture *)vecPush(&captures) = (MirCapture){
                        f->site[f->first[j] + i->place.base->id], i->place.key, mirPlaceKey(&binding->place),
                        f->values[v->id], u && u->form == MIR_FROM_TAKE ? MIR_CAPTURE_TAKE :
                        u && u->form == MIR_FROM_CLONE ? MIR_CAPTURE_CLONE :
                        v->opcode != MIR_ADDR ? MIR_CAPTURE_COPY :
                        type && type->writable ? MIR_CAPTURE_MUT : MIR_CAPTURE_REF,
                        field != SIZE_MAX && env->mutableCaptures && env->mutableCaptures[field]};
                }
                bool exact = i->place.kind == MP_GLOBAL || i->opcode == MIR_NULL ||
                             (mirIsScalarOp(i->opcode) && !f->values[k]) ||
                             (i->opcode == MIR_ALLOC && !i->data.upgrade) ||
                             i->opcode == MIR_ENV ||
                             (i->opcode == MIR_ADDR && i->place.kind == MP_LOCAL);
                size_t scope = SIZE_MAX;
                MirInst *root = updatedSlot(m, i);
                if (root || (i->opcode == MIR_STORE && i->place.kind == MP_LOCAL)) {
                    size_t slot = indexOf(f->names, f->locals, root ? root->place.key : i->place.key);
                    if (slot < f->locals) scope = f->bindingScope[slot];
                }
                MirProvenance *v = &values[i->uid];
                v->bodyId = id;
                v->sources = f->values[k];
                v->reached = true;
                v->opaque = f->effects.unknown;
                v->exact = exact;
                v->bindingScope = scope;
                if (i == f->control[j].stop) break;
            }
            if (f->control[j].stop || !mirFinalReturn(b)) continue;
            Set result = b->value ? f->values[b->value->id] : 0;
            indexExit(f);
            Set live = reachable(f, mirUnion(result, mirUnion(f->params, f->usedPaths)));
            MirExit *x = vecPush(&exits);
            *x = (MirExit){.blockId = j, .result = result, .live = live};
            saveExit(m->arena, f, x);
        }
        out->captureCount = captures.len;
        out->captureEntries = captures.len ? vecAt(&captures, 0) : NULL;
        out->exitCount = exits.len;
        out->exits = exits.len ? vecAt(&exits, 0) : NULL;
    }
    arenaReset(&unit->scratch);
    return facts;
}
