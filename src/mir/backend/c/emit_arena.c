#include "emit_internal.h"

#include "rt_arena.inc"
#include "rt_joint.inc"
#include "rt_arena_numeric.inc"
/** @brief One terminal path for checked operations and user-supplied bytes. */
void mcTrapRuntime(Buf *out, bool console, bool threads, bool runner) {
    /* No extra file on success. A failed child has no value stream, so its
     * private output can carry the request id and a bounded trap reason.
     * Neither stdout nor stderr is a protocol. */
    if (runner) bufPuts(out,
        "static _Thread_local uint32_t extc_ct_site;\n"
        "static _Thread_local char extc_ct_reason[512];\n"
        "static void extc_ct_failure(void) {\n"
        "    if (!extc_ct_site) return;\n"
        "    const char *p = getenv(\"EXTC_COMPTIME_OUT\"); FILE *f = p ? fopen(p, \"wb\") : NULL;\n"
        "    if (f) { fwrite(\"EXTCERR1\",1,8,f); fwrite(&extc_ct_site,4,1,f); "
        "fputs(extc_ct_reason,f); fclose(f); }\n"
        "}\n");
    if (threads) bufPuts(out, "static _Noreturn void task_abort(void);\n");
    bufPuts(out, "static inline void trap_begin(const char *file, int line) {\n");
    if (console) bufPuts(out, "    extc_cout_flush();\n");
    bufPuts(out,
        "    fflush(stdout);\n"
        "    fprintf(stderr, \"%s:%d: trap: \", file, line);\n"
        "}\n"
        "static inline _Noreturn void trap_end(void) {\n"
        "    fputc('\\n', stderr); ");
    bufPuts(out, threads ? "task_abort();\n" : "extc_fail();\n");
    bufPuts(out, "}\n"
        "EXTC_MIR_LOCAL inline _Noreturn void trap_text(const char *file, int line, const char *msg) {\n");
    if (runner) bufPuts(out, "    snprintf(extc_ct_reason, sizeof extc_ct_reason, \"%s\", msg);\n");
    bufPuts(out, "    trap_begin(file, line); fputs(msg, stderr); trap_end();\n"
        "}\n");
}

/* Per-activation bump arena with optional active slots. Keep the
 * backing allocation untyped and align both the header and every slot. */
/** @brief Embed the Arena operations required by this program. */
void mcArenaRuntime(Buf *out, bool slots, bool weak, bool accounting, bool frames, const MirReclamation *gc) {
    bool sweep = gc->ops != NULL;
    if (sweep) bufPrintf(out, "typedef struct { const void *address; size_t type; } GcRoot;\n"
                           "typedef struct { const GcRoot *slots; uint32_t count, %s;%s } GcRoots;\n"
                           "typedef struct GcFrame GcFrame;\n"
                           "typedef struct GcRegion GcRegion; static void gc_drop(GcRegion *);\n",
                           gc->lazyRoots && !mcGcModel() ? "wideCount" : "width",
                           gc->retainRoots && !mcGcModel() ? " size_t *keeper;" : "");
    if (weak) bufPuts(out, "typedef struct WeakHold WeakHold;\n");
    if (slots) bufPuts(out,
        "typedef struct Live Live;\n"
        "struct Live { Live *next, **back; void (*run)(Live *); };\n"
        "static inline void unlink_live(Live *s) {\n"
        "    *s->back = s->next; if (s->next) s->next->back = s->back;\n"
        "}\n"
        "EXTC_MIR_LOCAL inline void link_live(Live **head, Live *s, void (*run)(Live *)) {\n"
        "    *s = (Live){*head, head, run}; if (*head) (*head)->back = &s->next; *head = s;\n"
        "}\n");
    bufPuts(out,
        "#include <stddef.h>\n"
        "typedef union Chunk Chunk;\n"
        "typedef struct { Chunk *head, **cache; ");
    if (gc->tier == MIR_GC_JOINT) bufPuts(out, "struct JointBlock *joint; struct JointHold *holds; ");
    if (sweep) bufPuts(out, "GcRegion *gc; GcFrame *caller; ");
    if (slots) bufPuts(out, "Live *live; ");
    if (frames) bufPuts(out, "Live *frames; ");
    if (accounting) bufPuts(out, "int64_t payloads; ");
    if (weak) bufPuts(out, "WeakHold *weak; uint64_t generation; ");
    bufPuts(out, "} Arena;\n");
    bufPutn(out, (const char *)extc_rt_arena, extc_rt_arena_len);
    if (gc->entryArrays) bufPutn(out, (const char *)extc_rt_arena_numeric, extc_rt_arena_numeric_len);
    if (gc->tier == MIR_GC_JOINT) bufPutn(out, (const char *)extc_rt_joint, extc_rt_joint_len);
    if (weak) mirEmitWeak(out);
    if (slots) bufPuts(out,
        "static inline void retire_live(Arena *a) {\n"
        "    while (a->live) { Live *s = a->live; unlink_live(s); s->run(s); }\n"
        "}\n");
    if (frames) bufPuts(out,
        "static inline void arena_quiesce(Arena *a) {\n"
        "    while (a->frames) { Live *s = a->frames; unlink_live(s); s->run(s); }\n}\n");
    else bufPuts(out, "#define arena_quiesce(a) ((void)(a))\n");
    bufPuts(out, "EXTC_ARENA_OPTIONAL static inline void arena_drop(Arena *a) {\n");
    if (frames) bufPuts(out, "    arena_quiesce(a);\n");
    if (slots) bufPuts(out, "    retire_live(a);\n");
    if (sweep) bufPuts(out, "    gc_drop(a->gc); a->gc = NULL;\n");
    if (gc->tier == MIR_GC_JOINT) bufPuts(out, "    j_leave(a);\n");
    if (weak) bufPuts(out, "    weak_finish(a);\n");
    if (accounting) bufPuts(out, "    extc_live_payloads -= a->payloads; a->payloads = 0;\n");
    bufPuts(out,
        "    arena_release_chunks(a);\n"
        "}\n");
}

enum { MAX_RESTORE_WRITES = 8 };

/** @brief Restore a dead local integer array when all writes have known subscripts.
 *
 * Restrict the proof to a fresh, single-binding array in the same block
 * as its arena exit. Every use of every load of that binding must be a
 * scalar index or length operation, or a dereference of the first
 * element of a counted block. An address, alias, subview, call
 * argument or transfer invalidates the proof. The original subscript
 * temporaries were evaluated and bounds-checked before each store. */
void mcRestoreArray(Buf *out, MirModule *m, MirBlock *b, const MirInst *exit,
                    const MirStorage *storage, const OperandPlan *plan, bool counted) {
    size_t indices[MAX_RESTORE_WRITES], writes = 0;
    MirInst **code = (MirInst **)b->code.data;
    if (exit->id + 1 != b->code.len || exit->id < 2) return;
    size_t k = exit->id;
    while (k && code[k-1]->opcode != MIR_ALLOC) --k;
    if (!k || k >= exit->id) return;
    const MirInst *alloc = code[k-1], *bind = code[k];
    const MirType *t = mirType(m, alloc->typeId);
    if ((counted ? t->kind != MT_REF : !mirIsView(t)) ||
        !mcIntegerType(mirType(m, t->element)) || alloc->inputs.len != 1 ||
        alloc->data.reuse || alloc->data.upgrade || plan[alloc->id].uses != 1 ||
        bind->opcode != MIR_STORE || bind->place.kind != MP_LOCAL || !bind->declaration ||
        bind->data.join || bind->value != alloc || bind->typeId != alloc->typeId) return;
    MirArenaOperands operands = storage->operands[alloc->uid];
    if (operands.count != 1 || operands.args[0].ownerSlot ||
        operands.args[0].scope != exit->data.arenaId) return;
    size_t uses = 0, handled = 0;
    for (size_t j = k + 1; j < exit->id; ++j) {
        const MirInst *i = code[j];
        if (mirScopeChange(i)) return;
        if (i->place.kind == MP_LOCAL && !strcmp(i->place.key, bind->place.key)) {
            if (i->opcode != MIR_LOAD) return;
            uses += plan[j].uses;
        }
        const MirInst *base = i->place.base;
        if (!base || base->id <= k || base->opcode != MIR_LOAD || base->place.kind != MP_LOCAL ||
            strcmp(base->place.key, bind->place.key)) continue;
        if (counted) {
            if (i->place.kind != MP_DEREF || i->typeId != t->element) return;
            if (i->opcode == MIR_STORE) writes = 1;
            else if (i->opcode != MIR_LOAD) return;
            ++handled;
            continue;
        }
        if (i->place.kind == MP_FIELD && i->opcode == MIR_LOAD && !strcmp(i->place.key, "len")) {
            ++handled;
            continue;
        }
        if (i->place.kind != MP_INDEX || i->typeId != t->element) return;
        if (i->opcode == MIR_STORE) {
            if (writes == MAX_RESTORE_WRITES) return;
            indices[writes++] = i->place.subscript->uid;
        } else if (i->opcode != MIR_LOAD) return;
        ++handled;
    }
    if (uses != handled) return;
    if (counted) {
        bufPrintf(out, "    %sarena_restore(&a%zu, v%zu, bytes%zu)", writes ? "if (" : "(void)",
                  exit->data.arenaId, alloc->uid, alloc->uid);
        if (writes) bufPrintf(out, ") *v%zu = 0", alloc->uid);
        bufPuts(out, ";\n");
        return;
    }
    bufPrintf(out, "    %sarena_restore(&a%zu, v%zu.data, (size_t)n%zu * sizeof *v%zu.data)%s\n",
              writes ? "if (" : "(void)", exit->data.arenaId, alloc->uid,
              alloc->uid, alloc->uid, writes ? ") {" : ";");
    for (size_t j = 0; j < writes; ++j)
        bufPrintf(out, "        v%zu.data[v%zu] = 0;\n", alloc->uid, indices[j]);
    if (writes) bufPuts(out, "    }\n");
}

/** @brief Restore sparse writes to integer fields and inline integer arrays.
 *
 * Both the allocation and the local exit must be in this block. Account
 * for every use of the reference and of each array field address. A
 * borrowed pointer, whole-record store, alias or deferred use cannot be
 * reconstructed from the store list. Use the original checked indices.
 * No expression or call can run between arena_restore and the zero stores. */
const char *mcPlanRecordRestore(MirModule *m, MirBlock *b, const MirStorage *storage,
                                const OperandPlan *plan, const MirValidity *access,
                                const bool *weak, const bool *queues) {
    if (b->code.len < 3 || access->external) return NULL;
    MirInst **code = (MirInst **)b->code.data;
    const MirInst *site = code[0], *bind = code[1], *exit = code[b->code.len - 1];
    if (site->opcode != MIR_ALLOC || site->inputs.len || site->data.reuse ||
        site->data.upgrade || site->data.payload || plan[0].uses != 1 ||
        access->guard[site->uid] || access->guard[bind->uid] ||
        bind->opcode != MIR_STORE || bind->place.kind != MP_LOCAL || !bind->declaration ||
        bind->data.join || bind->value != site || bind->typeId != site->typeId || plan[1].uses ||
        !mirScopeExit(exit) || exit->data.arenaId != b->scope ||
        (queues && queues[b->scope]) || storage->scopes[b->scope] != MIR_STORAGE_LOCAL)
        return NULL;
    MirArenaOperands row = storage->operands[site->uid];
    if (row.count != 1 || row.args[0].ownerSlot || row.args[0].scope != b->scope) return NULL;
    const MirType *ref = mirType(m, site->typeId);
    if (ref->kind != MT_REF || !ref->writable || ref->nullable) return NULL;
    MirTypeId id = ref->element;
    const MirRecord *r = mirRecord(m, id);
    if (weak[id] || (access->inlineStorage && access->inlineStorage[id]) ||
        !mirZeroRecord(m, id) || !mcScalarRecord(m, id, r, true)) return NULL;
    /* Clearing a few words directly costs less than certifying a chunk.
     * Only consider larger records with sparse scalar writes. */
    enum { MIN_RECORD_BYTES = 128, BYTES_PER_WRITE = 64 };
    size_t bytes = mirPackedWidth(m, id);
    if (bytes < MIN_RECORD_BYTES) return NULL;
    size_t writes = 0, uses = 0, consumed = 0;
    struct { size_t fieldIndex; const MirInst *subscript; } touched[MAX_RESTORE_WRITES];
    for (size_t k = 2; k < exit->id; ++k) {
        const MirInst *i = code[k];
        if (access->guard[i->uid]) return NULL;
        if (i->place.kind == MP_LOCAL && !strcmp(i->place.key, bind->place.key)) {
            if (i->opcode != MIR_LOAD || i->typeId != site->typeId) return NULL;
            uses += plan[k].uses;
            continue;
        }
        if (i->place.kind == MP_NONE || i->place.kind == MP_LOCAL) {
            if (!mcScalarType(mirType(m, i->typeId)) ||
                (i->opcode != MIR_LOAD && i->opcode != MIR_STORE && i->opcode != MIR_INT &&
                 i->opcode != MIR_BOOL && i->opcode != MIR_FLOAT && i->opcode != MIR_CAST &&
                 i->opcode != MIR_UNARY && i->opcode != MIR_BINARY)) return NULL;
            continue;
        }
        bool indexed = i->place.kind == MP_INDEX;
        const MirInst *field = indexed ? i->place.base : i;
        if (!field || field->place.kind != MP_FIELD || (indexed && field->opcode != MIR_ADDR))
            return NULL;
        const MirInst *base = field->place.base;
        if (!base || base->opcode != MIR_LOAD || base->place.kind != MP_LOCAL ||
            strcmp(base->place.key, bind->place.key)) return NULL;
        ++consumed;
        size_t f = mirFieldIndex(r, field->place.key);
        if (f >= r->count) return NULL;
        const MirType *member = mirType(m, r->fields[f].type);
        if (!indexed && i->opcode == MIR_ADDR) {
            if (member->kind != MT_ARRAY) return NULL;
            uses += plan[k].uses;
            continue;
        }
        if (indexed) {
            if (!i->place.subscript || member->kind != MT_ARRAY || member->element != i->typeId)
                return NULL;
        } else if (member->kind != MT_BUILTIN || r->fields[f].type != i->typeId) return NULL;
        if (i->opcode == MIR_LOAD) continue;
        if (i->opcode != MIR_STORE || writes == MAX_RESTORE_WRITES) return NULL;
        touched[writes].fieldIndex = f;
        touched[writes++].subscript = indexed ? i->place.subscript : NULL;
    }
    if (uses != consumed || writes > bytes / BYTES_PER_WRITE) return NULL;
    /* Fixed-width integers admit an all-zero byte representation, already
     * supplied by arena_new. Only certify the entire chunk when the C
     * target also proves there is no padding between or after fields. */
    if (!writes)
        return arenaPrintf(m->arena, "    if (sizeof *v%zu == %zu) (void)arena_restore(&a%zu, v%zu, sizeof *v%zu);\n",
                           site->uid, bytes, b->scope, site->uid, site->uid);
    Buf clear;
    bufInit(&clear, m->arena);
    bufPrintf(&clear, "    if (sizeof *v%zu == %zu && arena_restore(&a%zu, v%zu, sizeof *v%zu)) {\n",
              site->uid, bytes, b->scope, site->uid, site->uid);
    for (size_t j = 0; j < writes; ++j) {
        bufPrintf(&clear, "        v%zu->%s", site->uid, MC_MEMBER(r, touched[j].fieldIndex));
        if (touched[j].subscript) bufPrintf(&clear, ".data[v%zu]", touched[j].subscript->uid);
        bufPuts(&clear, " = 0;\n");
    }
    bufPuts(&clear, "    }\n");
    return bufCstr(&clear);
}

/** @brief A reuse cell belongs to one activation or one caller site.
 * Geometric growth keeps old buffers valid until the selected Arena ends. */
void mcReuseRuntime(Buf *out) {
    bufPuts(out,
        "typedef struct { void *ptr; size_t capacity; } Reuse;\n"
        "static inline void *arena_reuse(Reuse *cell, Arena *a, size_t n, const char *file, int line) {\n"
        "    if (!cell->ptr || n > cell->capacity) {\n"
        "        size_t cap = cell->capacity;\n"
        "        if (cap && cap <= (SIZE_MAX - sizeof(Chunk) - _Alignof(max_align_t)) / 2) cap *= 2;\n"
        "        if (cap < n) cap = n;\n"
        "        cell->ptr = arena_new(a, cap ? cap : 1, file, line); cell->capacity = cap;\n"
        "    }\n"
        "    return cell->ptr;\n"
        "}\n");
}
