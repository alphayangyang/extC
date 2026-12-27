#include "emit_internal.h"

/** @brief Prove a direct helper can reach at most one poll on its only supplied home.
 *
 * Check the actual control-flow edges, including syntactically unreachable
 * back edges. No calls, extra allocations or local detach notifications
 * may change the start threshold between the caller test and that poll. */
static bool singlePoll(MirModule *m, MirAnalyses *a, const MirReclamation *gc, const MirInst *call) {
    if (gc->tier != MIR_GC_SWEEP || call->calleeValue || !gc->points || gc->lazyRoots || mcGcModel())
        return false;
    MirBodyId id = mirCallee(m, call);
    if (id >= m->bodies.len) return false;
    const MirInlineAdvice *advice = mirInlineAdvice(a, id);
    if (!advice->preferInline && !advice->loopSites) return false;
    MirBody *fn = vecAt(&m->bodies, id);
    bool found = false;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if ((b->yes && b->yes->id <= j) || (b->no && b->no->id <= j)) return false;
        for (size_t k = 0; k < b->code.len; ++k) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, k);
            switch (i->opcode) {
            case MIR_ALLOC:
                if (found || gc->ops[i->uid] != MIR_GC_NEW || !mirGcBorrowed(mirStorage(a, id), i))
                    return false;
                found = true;
                break;
            case MIR_STORE:
                if (!i->declaration && i->place.kind == MP_LOCAL && i->value->opcode == MIR_NULL)
                    return false;
                break;
            case MIR_ARENA_ENTER: case MIR_ARENA_EXIT: case MIR_LOAD: case MIR_ADDR:
            case MIR_NULL: case MIR_INT: case MIR_FLOAT: case MIR_BOOL:
            case MIR_UNARY: case MIR_BINARY: case MIR_CAST:
                break;
            default: return false;
            }
        }
    }
    return found;
}

/** @brief Emit the blocks and local state of one MIR function. */
const char *mcBody(Buf *out, MirModule *m, const char **types, MirBody *fn, MirOrigins *o,
                        const MirStorage *storage, MirAnalyses *a, const bool *queues, bool slots, const bool *weakTypes, bool threads, const char *path) {
    const MirAbiLayout *layout = mirAbiLayout(a, fn->decl->id);
    const MirReclamation *gc = mirReclamation(a);
    Vec locals;
    vecInit(&locals, m->arena, sizeof(Local));
    const bool arrayBody = mcInlineArray(m, a, fn);
    if (arrayBody) mcArrayBridge(out, types, fn);
    bufPuts(out, " {\n");
    const bool checked = !fn->decl->unchecked;
    if (checked && (threads || mirInlineAdvice(a, fn->id)->recursive)) {
        const MirBlock *entry = *(MirBlock **)fn->blocks.data;
        /* Use the same frame source as EXTC_MIR_STACK_TOP in both entry paths. */
        bufPuts(out, "#ifdef EXTC_MIR_FRAME\n"
                     "    if (task_stack_full(EXTC_MIR_FRAME())\n"
                     "#else\n"
                     "    unsigned char probe = 0; if (task_stack_full(&probe)\n"
                     "#endif\n");
        mcEmitTrap(out, path, entry->line, "recursion too deep");
    }
    const MirSuspension *frame = mirSuspension(a, fn->id);
    if (frame) mcFrameAliases(out, frame, storage, queues, true);
    else mcGroupLocals(out, fn, false);
    if (queues && !frame)
        for (size_t j = 1; j < storage->scopeCount; j++)
            if (queues[j]) bufPrintf(out, "    struct Pending *q%zu = NULL;\n", j);
    if (layout->home != SIZE_MAX) bufPuts(out, "    (void)home;\n");
    for (MirSet s = layout->ownerHomes; s; s = s->rest) bufPrintf(out, "    (void)owner%zu;\n", s->id);
    /* The private helper borrows the address of its caller's one spare
     * slot. Its Arena still releases at its own lexical exit. Only the
     * caller frees the spare on return. A trap discards the registered
     * chunk directly without following the departed stack pointer.
     * Never attach a stack cache to a resumable or caller-owned Arena. */
    const MirCallSite *spare = gc->spareCall;
    bool borrowed = spare && spare->declId == fn->decl->id;
    bool localArena = false, cache = borrowed || (spare && spare->caller == fn->id);
    for (size_t j = 1; !frame && j < storage->scopeCount; j++) {
        if (storage->scopes[j] != MIR_STORAGE_LOCAL) continue;
        localArena = true;
        bufPrintf(out, "    Arena a%zu;\n", j);
    }
    for (size_t j = 0; !cache && localArena && j < fn->blocks.len; j++) {
        MirBlock *block = *(MirBlock **)vecAt(&fn->blocks, j);
        if ((block->yes && block->yes->id <= j) || (block->no && block->no->id <= j)) {
            cache = true;
            break;
        }
    }
    if (cache && !borrowed) bufPuts(out, "    Chunk *spare = NULL; (void)spare;\n");
    const char *initialCache = borrowed ? ".cache = borrowed" : cache ? ".cache = &spare" : "0";
    const bool restore = cache && checked && !threads && !slots && !gc->ops;
    const bool restoreRecord = restore && gc->tier == MIR_GC_IDLE && gc->sites == 1 &&
                               gc->pools && !gc->views && !gc->arrays;
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        *(Local *)vecPush(&locals) = (Local){p->binding, p->typeId, mirAbiIndirect(layout, j), false, fn->root, false, NULL};
        if (arrayBody) bufPrintf(out, "    %s x%zu = *arg%zu;\n", types[p->typeId], j, j);
        bufPrintf(out, "    (void)x%zu;\n", j);
    }
    size_t width = 1;
    bool scratch = false;
    const MirControl *control = mirControl(a, fn->id);
    const MirActivity *activity = mirActivity(a, fn->id);
    bool mayRetain = gc->tier == MIR_GC_SWEEP && gc->retainRoots && gc->retainRoots[fn->id] && !mcGcModel();
    bool retained = false;
    Buf members;
    size_t firstLoop = fn->blocks.len;
    if (mayRetain) {
        bufInit(&members, m->arena);
        /* A declaration before every possible backward target executes
         * at most once. Its zero-filled location has no old referent. */
        for (size_t j = 0; j < fn->blocks.len; ++j) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
            if (b->yes && b->yes->id <= j && b->yes->id < firstLoop) firstLoop = b->yes->id;
            if (b->no && b->no->id <= j && b->no->id < firstLoop) firstLoop = b->no->id;
        }
    }
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (width < b->code.len) width = b->code.len;
        for (size_t k = 0; k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode == MIR_FORMAT && !scratch) {
                bufPuts(out, "    char fmt[64]; (void)fmt;\n");
                scratch = true;
            }
            if (gc->privateSlots && gc->privateSlots[i->uid] == 1)
                bufPrintf(out, "    void *single%zu = NULL; (void)single%zu;\n", i->uid, i->uid);
            if (storage->targets[i->uid] != SIZE_MAX) {
                if (i->opcode == MIR_ALLOC && i->data.reuse && storage->targets[i->uid])
                    bufPrintf(out, "    Reuse reuse%zu = {0};\n", i->uid);
                if (i->opcode == MIR_CALL) {
                    const MirAbiLayout *target = mirAbiLayout(a, mirCallSite(m, i)->declId);
                    for (MirSet s = target->reuse; s; s = s->rest)
                        bufPrintf(out, "    Reuse cell%zu_%zu = {0};\n", i->uid, s->id);
                }
            }
            if (!i->declaration) continue;
            const char *type = types[i->typeId];
            size_t slot = mcLocalId(&locals, i->place.key);
            if (slot != SIZE_MAX && i->opcode == MIR_STORE && i->data.join &&
                ((Local *)vecAt(&locals, slot))->typeId == i->typeId) continue;
            if (!type || !strcmp(type, "void") || slot != SIZE_MAX)
                return arenaPrintf(m->arena, "%s: unsupported binding %s", fn->decl->name, i->place.key);
            bool saved = frame && mirHas(frame->saved, locals.len);
            bool keep = mayRetain && gc->layouts[i->typeId].width > MIR_GC_EAGER_WIDTH &&
                        mcRetainWideLocal(gc, storage, fn, locals.len);
            if (keep) {
                retained = true;
                bufPrintf(&members, " %s field%zu;", type, locals.len);
            } else if (!saved) bufPrintf(out, "    %s x%zu%s;\n", type, locals.len,
                                  gc->ops ? " = {0}" : "");
            /* Preserve stable slot numbers after an inferred no-return call.
             * A dead declaration has no store that would mark its slot used. */
            const MirBlockControl *edge = &control->blocks[j];
            if (!saved && !keep && (!edge->reached || (edge->stop && edge->stop->id < k)))
                bufPrintf(out, "    (void)&x%zu;\n", locals.len);
            bool guarded = false;
            for (size_t n = 0; n < activity->count; n++)
                if (!strcmp(activity->names[n], i->place.key)) guarded = true;
            if (guarded && !saved) bufPrintf(out, "    bool live%zu = false; (void)live%zu;\n", locals.len, locals.len);
            size_t scope = b->scope;
            if (gc->ops) {
                const MirProvenance *v = mirProvenance(a, i->uid);
                if (v && v->bindingScope != SIZE_MAX) scope = v->bindingScope;
            }
            *(Local *)vecPush(&locals) = (Local){i->place.key, i->typeId, false, guarded, scope, keep,
                                              keep && i->opcode == MIR_STORE && !i->data.join && j < firstLoop ? i : NULL};
        }
    }
    if (retained) {
        bufPrintf(out, "    struct { size_t refs;%s } *wide = gc_keeper_new(sizeof *wide);\n"
                       "    wide->refs = 1;\n", bufCstr(&members));
        for (size_t j = fn->params.len; j < locals.len; ++j)
            if (((Local *)vecAt(&locals, j))->retained)
                bufPrintf(out, "#define x%zu (wide->field%zu)\n", j, j);
    }
    const MirValidity *access = mirValidity(a, fn->id);
    for (size_t j = 0; j < locals.len; j++) {
        MirTypeId id = ((Local *)vecAt(&locals, j))->typeId;
        const MirType *t = mirType(m, id);
        if (t && !(frame && mirHas(frame->saved, j)) &&
            (access->tracked[id] || (t->kind == MT_ARRAY && access->tracked[t->element])))
            bufPrintf(out, "    uint64_t epoch%zu = 0; (void)epoch%zu;\n", j, j);
    }
    if (access->receiverField != SIZE_MAX) {
        const MirType *self = mirType(m, ((MirParam *)fn->params.data)->typeId);
        MirTypeId field = mirRecord(m, self->element)->fields[access->receiverField].type;
        MirBlock *entry = *(MirBlock **)fn->blocks.data;
        int line = entry->code.len ? mirLine(o, (*(MirInst **)entry->code.data)->uid) : 0;
        if (mirType(m, field)->kind == MT_ARRAY) {
            size_t k = access->receiverField;
            if (checked) {
                bufPrintf(out, "    if (x0->generation%zu == UINT64_MAX", k);
                mcEmitTrap(out, path, line, "generation exhausted");
            }
            bufPrintf(out, "    ++x0->generation%zu;\n", k);
        } else if (access->tracked[mirType(m, field)->element]) {
            const char *owner = arenaPrintf(m->arena, "x0->m%zu", access->receiverField);
            if (fn->decl->validateAccess) {
                if (checked) {
                    bufPrintf(out, "    if (!%s.epoch || *%s.epoch != %s.stamp || %s.stamp == UINT64_MAX",
                              owner, owner, owner, owner);
                    mcEmitTrap(out, path, line, "invalidated or untracked backing");
                }
                bufPrintf(out, "    %s.stamp = ++*%s.epoch;\n", owner, owner);
            } else if (checked) {
                bufPrintf(out, "    if (%s.epoch && *%s.epoch != %s.stamp", owner, owner, owner);
                mcEmitTrap(out, path, line, "invalidated view");
            }
        }
    }
    OperandPlan *plan = arenaAlloc(m->arena, width * sizeof *plan);
    BranchPlan *branches = checked && !frame && !threads && !slots && gc->tier == MIR_GC_SWEEP ?
        mcPlanBranches(m, a, fn, &locals, plan, storage, gc, access, control, weakTypes) : NULL;
    if (frame) mcFrameResume(out, fn, control);
    else bufPuts(out, "    goto b0;\n");
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (!control->blocks[j].reached) continue;
        const MirInst *stop = control->blocks[j].stop;
        bufPrintf(out, "b%zu: {\n", j);
        const char *term = stop ? NULL : mcScalarTerm(m, b, &locals, storage, spare);
        /* whenActive emits a private terminal test. Only mixed incoming
         * states need a runtime branch or a per-local activity bit. */
        unsigned live = activity->tests ? activity->tests[j] : 0;
        bool fixed = !stop && b->term == MIR_BRANCH && b->value->opcode == MIR_ACTIVE &&
                     (live == MIR_LIVE || live == MIR_INACTIVE);
        bool prefixed = false;
        if (!term) mcPlanOperands(m, a, b, &locals, plan);
        const char *clear = restoreRecord && !term && !stop ?
            mcPlanRecordRestore(m, b, storage, plan, access, weakTypes, queues) : NULL;
        BranchAllocation *branch = branches ? branches[j].allocation : NULL;
        for (size_t k = 0; !term && k < b->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (fixed && i == b->value) continue;
            if (branch && k >= 2 && mcBranchValue(out, types, branch, i)) continue;
            plan[k].checked = checked;
            plan[k].proven = control->proven[i->uid];
            if (queues && i->opcode == MIR_ARENA_EXIT && queues[i->data.arenaId]) {
                size_t s = i->data.arenaId;
                if (slots && storage->scopes[s] == MIR_STORAGE_LOCAL)
                    bufPrintf(out, "    retire_live(&a%zu);\n", s);
                bufPrintf(out, "    while (q%zu) { struct Pending *p = q%zu; q%zu = p->next; p->run(p); extc_disown(p); }\n", s, s, s);
            }
            if (checked && (access->guard[i->uid] || ((access->external || access->inlineStorage) &&
                (i->place.base || i->opcode == MIR_CALL || i->opcode == MIR_SYNC || i->opcode == MIR_VIEW ||
                 mirReadsBytes(m, i))))) {
                int line = mirLine(o, i->uid);
                if (!(plan[k].proven & MIR_PROVEN_BASE_VALID))
                    mcGuardOperand(out, m, access, i->place.base, path, line);
                for (size_t n = 0; n < i->inputs.len; n++)
                    mcGuardOperand(out, m, access, mcInput(i, n), path, line);
            }
            if (i->opcode == MIR_CALL && mirCallSite(m, i)->output == MIR_IO_TRAP_PREFIX) {
                bufPuts(out, "    trap_begin(");
                mirCString(out, path);
                bufPrintf(out, ", %d);\n", b->line);
                prefixed = true;
            }
            if (i->opcode == MIR_CALL && mirCallSite(m, i)->partition) {
                mcParallelOperation(out, m, i, a, checked, path, mirLine(o, i->uid));
                continue;
            }
            if (fn->groups.len && mcGroupOperation(out, m, types, fn, i, storage, path, mirLine(o, i->uid))) continue;
            if (i->opcode == MIR_SYNC ||
                (i->opcode == MIR_ALLOC && (mirHandleElement(m, i->data.payload, MIR_ROLE_CHANNEL) ||
                                            mirHandleElement(m, i->data.payload, MIR_ROLE_SHARED)))) {
                if (mcSyncOperation(out, m, types, i, storage, checked, path, mirLine(o, i->uid))) continue;
                return arenaPrintf(m->arena, "%s:%d: unsupported synchronization layout", path, mirLine(o, i->uid));
            }
            MirGcOp op = gc->ops ? gc->ops[i->uid] : MIR_GC_SKIP;
            /* The lexical home owns this entire isolated graph. Retain the
             * conservative GC plan for the model runtime and verification. */
            if (gc->tier == MIR_GC_SWEEP && (op == MIR_GC_NEW || op == MIR_GC_BARRIER) &&
                gc->points && gc->points[i->uid].localBound && !mcGcModel()) {
                if (op == MIR_GC_NEW) {
                    MirTypeId id = mirType(m, i->typeId)->element;
                    if (gc->layouts[id].width) bufPrintf(out, "    (void)&gc_type%zu;\n", id);
                }
                op = MIR_GC_SKIP;
            }
            const char *roots = gc->tier == MIR_GC_SWEEP &&
                (op == MIR_GC_NEW || op == MIR_GC_ARRAY || op == MIR_GC_SAVE) ?
                mcRootTable(m, gc, &locals, b, k, plan, fn->params.len, storage) : NULL;
            MirArenaOperands homes = op == MIR_GC_SAVE ? storage->operands[i->uid] : (MirArenaOperands){0};
            bool conditional = homes.count == 1 && singlePoll(m, a, gc, i);
            if (op == MIR_GC_SAVE) {
                bufPrintf(out, "    Arena *homes%zu[] = {%s}; GcFrame saved%zu[%zu];\n",
                          i->uid, mcArenaOperands(m, homes), i->uid, homes.count);
                if (conditional) {
                    /* Keep the compound literal in the enclosing block.
                     * Its lifetime must extend through the matching pop. */
                    bufPrintf(out, "    bool published%zu = gc_needs_frame(homes%zu[0]) &&\n"
                                   "        (gc_push(homes%zu, saved%zu, 1, %s), gc_boundary(homes%zu, 1), true);\n",
                              i->uid, i->uid, i->uid, i->uid, roots, i->uid);
                } else {
                    bufPrintf(out, "    gc_push(homes%zu, saved%zu, %zu, %s);\n",
                              i->uid, i->uid, homes.count, roots);
                    if (!mcGcModel())
                        bufPrintf(out, "    gc_boundary(homes%zu, %zu);\n", i->uid, homes.count);
                }
            }
            if (restore && i->opcode == MIR_ARENA_EXIT &&
                (!queues || !queues[i->data.arenaId]) && storage->scopes[i->data.arenaId] == MIR_STORAGE_LOCAL) {
                if (clear) bufPuts(out, clear);
                else mcRestoreArray(out, m, b, i, storage, plan, gc->countedExit);
            }
            Buf *target = branch && k < 2 ? &branch->allocation : out;
            if (!mcInstruction(target, m, types, &locals, i, o, path, storage, plan, access, weakTypes, initialCache,
                             live, gc, op, roots))
                return arenaPrintf(m->arena, "%s:%d: unsupported MIR instruction in %s (bb%zu %%%zu)",
                                   path, mirLine(o, i->uid), fn->decl->name, j, k);
            if (conditional)
                bufPrintf(out, "    if (published%zu) gc_pop(homes%zu, saved%zu, 1);\n", i->uid, i->uid, i->uid);
            else if (op == MIR_GC_SAVE)
                bufPrintf(out, "    gc_pop(homes%zu, saved%zu, %zu);\n", i->uid, i->uid, homes.count);
            if (gc->ops && i->opcode == MIR_ARENA_EXIT && i->data.arenaId != fn->root)
                mcClearExitedRoots(out, gc, &locals, fn, i->data.arenaId,
                                 storage->scopes[i->data.arenaId] == MIR_STORAGE_LOCAL);
            if (checked && fn->decl->checkedHandle && i->opcode == MIR_PAYLOAD) {
                bufPrintf(out, "    if (!v%zu->activation", i->uid);
                mcEmitTrap(out, path, mirLine(o, i->uid), "expired coroutine handle");
            }
            if (i == stop) break;
        }
        if (stop) {
            bufPuts(out, "}\n");
            continue;
        }
        /* Keep both labels referenced under -Wunused-label. A literal
         * condition needs neither a local load nor a runtime test. */
        if (fixed) term = live == MIR_LIVE ? "true" : "false";
        if (!term && b->value) term = arenaPrintf(m->arena, "v%zu", b->value->uid);
        if (cache && !borrowed && b->term == MIR_RETURN) bufPuts(out, "    if (spare) extc_disown(spare);\n");
        if (b->term == MIR_TRAP) {
            size_t uid = b->value->uid;
            if (checked && (access->external || access->inlineStorage || access->guard[uid])) mcGuardOperand(out, m, access, b->value, path, b->line);
            if (!prefixed) {
                bufPuts(out, "    trap_begin(");
                mirCString(out, path);
                bufPrintf(out, ", %d);\n", b->line);
            }
            bufPrintf(out, "    if (v%zu.len) fwrite(v%zu.data, 1, (size_t)v%zu.len, stderr);\n"
                           "    trap_end();\n", uid, uid, uid);
        } else if (b->term == MIR_SUSPEND) {
            bufPrintf(out, "    state->pc = %zu; state->busy = false; return true;\n", b->id+1);
        } else if (frame && b->term == MIR_RETURN) bufPuts(out, "    goto finished;\n");
        else if (branch) mcBranchExit(out, branch, b, term);
        else if (b->term == MIR_BRANCH) {
            if (branches && !queues && branches[j].bypass) {
                /* Evaluate the original selector exactly once, including any fused call. */
                bufPrintf(out, "    bool selected = %s;\n%s", term, branches[j].bypass);
                term = "selected";
            }
            bufPrintf(out, "    if (%s) goto b%zu; else goto b%zu;\n", term, b->yes->id, b->no->id);
        }
        else if (b->term == MIR_JUMP) bufPrintf(out, "    goto b%zu;\n", b->yes->id);
        else if (arrayBody && term) {
            bufPrintf(out, "    *dst = %s;\n", term);
            if (retained) bufPuts(out, "    gc_keeper_return(&wide->refs, sizeof *wide);\n");
            bufPuts(out, "    return;\n");
        } else if (retained) {
            if (term) bufPrintf(out, "    %s result = %s;\n", types[fn->decl->returnType], term);
            bufPrintf(out, "    gc_keeper_return(&wide->refs, sizeof *wide);\n    return%s;\n", term ? " result" : "");
        } else if (term) bufPrintf(out, "    return %s;\n", term);
        else if (mirType(m, fn->decl->returnType)->kind == MT_VOID) bufPuts(out, "    return;\n");
        else return arenaPrintf(m->arena, "%s: missing return value", fn->decl->name);
        bufPuts(out, "}\n");
    }
    if (retained)
        for (size_t j = fn->params.len; j < locals.len; ++j)
            if (((Local *)vecAt(&locals, j))->retained)
                bufPrintf(out, "#undef x%zu\n", j);
    if (frame) {
        bufPuts(out, "finished:\n    if (state->link.back) unlink_live(&state->link);\n"
                     "    x0->activation = NULL; --extc_active_frames; extc_disown(state); return false;\n");
        mcFrameAliases(out, frame, storage, queues, false);
    }
    bufPuts(out, "}\n");
    return NULL;
}
