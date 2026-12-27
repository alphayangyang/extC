#include "emit_internal.h"

/* Native resume entries share the ordinary statement and lvalue emitter.
 * Only the binding's storage and the initial continuation selection differ. */

/** @brief Alias a native local to its stable frame position during one body. */
static void frameName(Buf *out, bool begin, const char *name, size_t id, const char *field) {
    if (begin) bufPrintf(out, "#define %s%zu (state->%s%zu)\n", name, id, field, id);
    else bufPrintf(out, "#undef %s%zu\n", name, id);
}

/** @brief Persist active arenas and pending queues alongside the liveness-selected bindings. */
void mcFrameAliases(Buf *out, const MirSuspension *frame, const MirStorage *storage,
                         const bool *queues, bool begin) {
    for (MirSet p = frame->saved; p; p = p->rest) {
        frameName(out, begin, "x", p->id, "slot");
        frameName(out, begin, "live", p->id, "active");
        frameName(out, begin, "epoch", p->id, "version");
    }
    for (size_t j = 1; j < storage->scopeCount; j++) {
        if (storage->scopes[j] == MIR_STORAGE_LOCAL) frameName(out, begin, "a", j, "arena");
        if (queues && queues[j]) frameName(out, begin, "q", j, "queue");
    }
}

/** @brief Closing an unstarted procedure performs no work. A suspended
 * procedure has a cleanup continuation for the precise suspension point. */
void mcFrameResume(Buf *out, MirBody *fn, const MirControl *control) {
    bufPrintf(out, "    Frame%zu *state = x0->activation;\n", fn->id);
    bufPuts(out, "    if (!state) return false;\n");
    if (!fn->decl->unchecked)
        bufPuts(out, "    if (state->busy) trap_text(\"coroutine\", 0, \"reentrant resume\");\n");
    bufPuts(out, "    state->busy = true;\n    switch (state->pc) {\n"
                 "    case 0: if (x2) goto finished; goto b0;\n");
    for (size_t k = 0; k < fn->blocks.len; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        if (b->term != MIR_SUSPEND || !control->blocks[k].reached || control->blocks[k].stop) continue;
        bufPrintf(out, "    case %zu: if (x2) goto b%zu; goto b%zu;\n", k+1, b->no->id, b->yes->id);
    }
    if (!fn->decl->unchecked)
        bufPuts(out, "    default: trap_text(\"coroutine\", 0, \"invalid continuation\");\n");
    bufPuts(out, "    }\n");
}

/* Cancellation has no caller-supplied owner. Permit owner parameters
 * only when no path from any close continuation ever consumes one. */
/** @brief Generate cleanup for a coroutine local. */
static bool localClose(MirModule *m, MirBody *fn, const MirStorage *storage) {
    if (storage->blocked) return false;
    bool *close = arenaAllocZero(m->arena,fn->blocks.len * sizeof *close);
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks,j);
        if (b->term == MIR_SUSPEND) close[b->no->id] = true;
    }
    bool changed;
    do {
        changed = false;
        for (size_t j = 0; j < fn->blocks.len; ++j) {
            if (!close[j]) continue;
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks,j);
            for (size_t k = 0; k < b->code.len; ++k) {
                MirInst *i = *(MirInst **)vecAt(&b->code,k);
                MirArenaOperands row = storage->operands[i->uid];
                for (size_t n = 0; n < row.count; ++n)
                    if (row.args[n].ownerSlot) return false;
            }
            if (b->yes && !close[b->yes->id]) close[b->yes->id] = changed = true;
            if (b->no && !close[b->no->id]) close[b->no->id] = changed = true;
        }
    } while (changed);
    return true;
}

/** @brief Define native task storage and attach it to the logical owner.
 * Completion unlinks the frame immediately. Aliases retain a small
 * environment with a cleared activation, so checking them never reads freed memory. */
const char *mcEmitFrames(Buf *out, MirModule *m, const char **types, MirAnalyses *a, bool **queues) {
    bool live = false, used = false;
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirDecl *d = mirDecl(m, j);
        used |= d->resumes != 0;
        const MirBoundary *c = d->boundary;
        if (!c || c->exported || c->body || !c->library || strcmp(c->library, "extc-runtime") ||
            !c->symbol || strcmp(c->symbol, "extc_task_live")) continue;
        const MirType *ret = mirType(m, d->returnType);
        if (d->parameterTypes.len || !ret || ret->kind != MT_BUILTIN || strcmp(ret->name, "i64"))
            return "invalid task count import";
        live = true;
    }
    if (used || live) bufPuts(out, "static _Thread_local int64_t extc_active_frames;\n");
    if (live) bufPuts(out, "int64_t extc_task_live(void) { return extc_active_frames; }\n");
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        if (!fn->decl->resumes) continue;
        const MirSuspension *frame = mirSuspension(a, j);
        const MirStorage *storage = mirStorage(a, j);
        const MirAbiLayout *layout = mirAbiLayout(a, fn->decl->id);
        const MirActivity *activity = mirActivity(a, j);
        const MirValidity *access = mirValidity(a, j);
        const MirTypeId *params = (const MirTypeId *)fn->decl->parameterTypes.data;
        if (!frame || layout->home != SIZE_MAX || (layout->ownerHomes && !localClose(m,fn,storage)) || layout->reuse ||
            mirAbiIndirect(layout, 0) || mirAbiIndirect(layout, 2))
            return arenaPrintf(m->arena, "%s: unsupported external frame storage", fn->decl->name);
        bufPrintf(out, "typedef struct { Live link; %s env; size_t pc; bool busy;\n", types[params[0]]);
        mcGroupLocals(out, fn, true);
        const MirReclamation *gc = mirReclamation(a);
        if (gc->privateSlots) for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t l = 0; l < b->code.len; ++l) {
                MirInst *i = *(MirInst **)vecAt(&b->code, l);
                if (gc->privateSlots[i->uid] == 2) bufPrintf(out, "    void *single%zu;\n", i->uid);
            }
        }
        for (MirSet p = frame->saved; p; p = p->rest) {
            const MirField *binding = &frame->bindings[p->id];
            MirTypeId id = binding->type;
            const MirType *t = mirType(m, id);
            if (!types[id]) return "unsupported persistent binding type";
            bufPrintf(out, "    %s slot%zu;\n", types[id], p->id);
            if (access->tracked[id] || (t->kind == MT_ARRAY && access->tracked[t->element]))
                bufPrintf(out, "    uint64_t version%zu;\n", p->id);
            for (size_t k = 0; k < activity->count; k++)
                if (!strcmp(binding->name, activity->names[k])) bufPrintf(out, "    bool active%zu;\n", p->id);
        }
        for (size_t k = 1; k < storage->scopeCount; k++) {
            if (storage->scopes[k] == MIR_STORAGE_LOCAL) bufPrintf(out, "    Arena arena%zu;\n", k);
            if (queues[j] && queues[j][k]) bufPrintf(out, "    struct Pending *queue%zu;\n", k);
        }
        bufPrintf(out, "} Frame%zu;\n", j);
        bufPrintf(out, "static void cancel%zu(Live *link) {\n    Frame%zu *s = (Frame%zu *)link;\n"
                       "    s->link.back = NULL; (void)f%zu(", j, j, j, j);
        for (MirSet owner = layout->ownerHomes; owner; owner = owner->rest) bufPuts(out, "NULL, ");
        bufPrintf(out, "s->env, %s(%s){0}, true);\n}\n", mirAbiIndirect(layout, 1) ? "&" : "", types[params[1]]);
        bufPrintf(out, "static inline void attach%zu(Arena *a, %s env, const char *file, int line) {\n"
                       "    Frame%zu *s = extc_owned(1, sizeof *s, true);\n"
                       "    if (!s) trap_text(file, line, \"out of memory\");\n"
                       "    s->env = env; env->activation = s; ++extc_active_frames;\n"
                       "    link_live(&a->frames, &s->link, cancel%zu);\n}\n",
                  j, types[params[0]], j, j);
    }
    return NULL;
}
