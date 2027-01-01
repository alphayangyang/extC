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
            case MIR_SCOPE_EVENT: if (mirScopeDrain(i)) return false; break;
            case MIR_LOAD: case MIR_ADDR:
            case MIR_NULL: case MIR_INT: case MIR_FLOAT: case MIR_BOOL:
            case MIR_UNARY: case MIR_BINARY: case MIR_CAST:
                break;
            default: return false;
            }
        }
    }
    return found;
}

/** @brief Substitute only same-block SSA value numbers. Do not edit verified
 * MIR or use the producer as a replacement for its consuming instruction. */
static MirInst *forwardOperands(MirInst *i, const MirScalarStep *row, MirInst *copy,
                                MirInst **inputs) {
    if (!row || !mirScalarConsumer(i)) return i;
    bool changed = false;
    for (size_t n = 0; n < i->inputs.len; n++) {
        MirInst *v = mcInput(i, n);
        if (row[v->id].action == MIR_SSA_FORWARD) {
            v = row[v->id].value;
            changed = true;
        }
        inputs[n] = v;
    }
    if (!changed) return i;
    *copy = *i;
    copy->inputs.data = inputs;
    return copy;
}

/** @brief Emit the blocks and local state of one MIR function. */
static const char *emitBody(Arena *temp, Buf *out, MirModule *m, const char **types, MirBody *fn, MirOrigins *o,
                        const MirStorage *storage, MirAnalyses *a, const bool *queues, bool slots, const bool *weakTypes, bool threads, const char *path, bool partitioned) {
    size_t literals = 0;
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
    /* Specialized branch emission constructs expressions from the original
     * places. Leave that plan, resumable state and grouped tasks intact. */
    const bool useBranches = checked && !frame && !threads && !slots && gc->tier == MIR_GC_SWEEP;
    MirScalarStep **ssa = !frame && !fn->groups.len && !useBranches ?
                          mirScalarSSA(temp, m, fn) : NULL;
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
    const bool restore = !gc->jointTypes && cache && checked && !threads && !slots && !gc->ops;
    const bool restoreRecord = restore && gc->tier == MIR_GC_IDLE && gc->sites == 1 &&
                               gc->pools && !gc->views && !gc->arrays;
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        *(Local *)vecPush(&locals) = (Local){p->binding, p->typeId, mirAbiIndirect(layout, j), false, fn->root, false, NULL};
        if (arrayBody) bufPrintf(out, "    %s x%zu = *arg%zu;\n", types[p->typeId], j, j);
        bufPrintf(out, "    (void)x%zu;\n", j);
    }
    size_t width = 1;
    const MirControl *control = mirControl(a, fn->id);
    if (control->scalarOutput)
        bufPrintf(out, "    char fmt[%d]; (void)fmt;\n", control->floatOutput ? 64 : 21);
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
            size_t slot = mcSlot(&locals, i);
            if (slot != SIZE_MAX && i->opcode == MIR_STORE && i->data.join &&
                ((Local *)vecAt(&locals, slot))->typeId == i->typeId) continue;
            if (!type || !strcmp(type, "void") || slot != SIZE_MAX)
                return arenaPrintf(m->arena, "%s: unsupported binding %s", fn->decl->name, i->place.key);
            if (ssa && ssa[j] && (ssa[j][k].action == MIR_SSA_ERASE_STORE ||
                                    ssa[j][k].action == MIR_SSA_ARGUMENT)) {
                if (ssa[j][k].action == MIR_SSA_ARGUMENT) {
                    size_t uid = ssa[j][k].value->uid;
                    bufPrintf(out, "    %s v%zu%s; (void)&v%zu;\n", type, uid, gc->ops ? " = {0}" : "", uid);
                }
                /* Keep all other slot ids stable, including root-table indices. */
                *(Local *)vecPush(&locals) = (Local){.name = i->place.key, .typeId = i->typeId, .scope = b->scope};
                continue;
            }
            bool saved = frame && mirHas(frame->saved, locals.len);
            bool keep = mayRetain && gc->layouts[i->typeId].width > MIR_GC_EAGER_WIDTH &&
                        mcRetainWideLocal(gc, storage, fn, locals.len);
            if (keep) {
                retained = true;
                bufPrintf(&members, " %s field%zu;", type, locals.len);
            } else if (!saved) bufPrintf(out, "    %s x%zu%s;\n", type, locals.len,
                                  gc->ops || (gc->jointTypes && gc->jointTypes[i->typeId]) ? " = {0}" : "");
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
            const char *owner = arenaPrintf(m->arena, "x0->%s", MC_MEMBER(mirRecord(m, self->element), access->receiverField));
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
    BranchPlan *branches = useBranches ?
        mcPlanBranches(m, a, fn, &locals, plan, storage, gc, access, control, weakTypes) : NULL;
    const McEdges edges = {
        .m = m, .fn = fn, .origins = o, .storage = storage, .gc = gc, .access = access,
        .locals = &locals, .queues = queues, .path = path, .cache = initialCache,
        .slots = slots, .restore = restore, .stackLocals = !frame && !retained
    };
    /* Resume switches and specialized branch plans have their own label references. */
    const size_t *requests = m->runnerSlots && !fn->id ? o->runnerSites : NULL;
    const size_t *next = frame || branches || requests ? NULL : mcForwardEdges(&edges, control);
    if (frame) mcFrameResume(out, fn, frame);
    else bufPrintf(out, "    goto b%zu;\n", next ? next[0] : (size_t)0);
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (!control->blocks[j].reached || (next && next[j] != j)) continue;
        MirScopeEdge edge = mirScopeEdge(b);
        const MirInst *stop = control->blocks[j].stop;
        bufPrintf(out, "b%zu: {\n", j);
        if (requests && requests[j]) bufPrintf(out, "    extc_ct_site = %zu;\n", requests[j]);
        const MirScalarStep *row = ssa ? ssa[j] : NULL;
        bool parameter = row && row[0].action == MIR_SSA_PARAMETER;
        bool cleanup = !stop && mcEdgeEffects(&edges, b, edge);
        const char *term = stop || gc->jointTypes || cleanup ? NULL :
            mcScalarTerm(m, b, edge.codeLen, &locals, storage, spare, parameter);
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
        McJointMap rootsInBlock = {0};
        for (size_t k = 0; !term && k < edge.codeLen; k++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (fixed && i == b->value) continue;
            if (row && row[k].action != MIR_SSA_KEEP) {
                if (row[k].action == MIR_SSA_COPY)
                    bufPrintf(out, "    %s v%zu = v%zu; (void)v%zu;\n", types[i->typeId],
                              i->uid, row[k].value->uid, i->uid);
                else if (row[k].action == MIR_SSA_ARGUMENT) {
                    const MirScalarStep *src = &row[i->value->id];
                    size_t uid = src->action == MIR_SSA_FORWARD ? src->value->uid : i->value->uid;
                    bufPrintf(out, "    v%zu = v%zu;\n", row[k].value->uid, uid);
                }
                continue;
            }
            if (branch && k >= 2 && mcBranchValue(out, types, branch, i)) continue;
            plan[k].checked = checked;
            plan[k].proven = control->proven[i->uid];
            bool joint = gc->jointTypes && mcJointPush(out, m, gc, fn, b, i, &locals, plan, &rootsInBlock);
            if (checked && (access->guard[i->uid] || ((access->external || access->inlineStorage) &&
                (i->place.base || i->opcode == MIR_CALL || i->opcode == MIR_VIEW ||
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
                if (joint) bufPrintf(out, "    j_stack = jf%zu.prev;\n", i->uid);
                continue;
            }
            if ((fn->groups.len || mirCompletesAccess(i)) &&
                mcGroupOperation(out, m, types, fn, i, storage, gc, path, mirLine(o, i->uid))) {
                if (joint) bufPrintf(out, "    j_stack = jf%zu.prev;\n", i->uid);
                continue;
            }
            if (mirIndependentCall(i) ||
                (i->opcode == MIR_ALLOC && mirCapabilityElement(m, i->data.payload, PF_STATE))) {
                if (mcProviderOperation(out, m, types, i, storage, checked, path, mirLine(o, i->uid))) {
                    if (joint) bufPrintf(out, "    j_stack = jf%zu.prev;\n", i->uid);
                    continue;
                }
                return arenaPrintf(m->arena, "%s:%d: unsupported synchronization layout", path, mirLine(o, i->uid));
            }
            MirGcOp op = gc->ops ? gc->ops[i->uid] : MIR_GC_SKIP;
            /* The lexical home owns this entire isolated graph. Retain the
             * conservative GC plan for the model runtime and verification. */
            if (mcLexicalGraph(gc, op, i->uid)) {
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
            Buf *target = branch && k < 2 ? &branch->allocation : out;
            MirInst copy, *inputs[2];
            MirInst *opInst = forwardOperands(i, row, &copy, inputs);
            if (!mcInstruction(target, m, types, &locals, opInst, o, path, storage, plan, access, weakTypes,
                             live, gc, op, roots, partitioned && i->opcode == MIR_STRING ? ++literals : 0))
                return arenaPrintf(m->arena, "%s:%d: unsupported MIR instruction in %s (bb%zu %%%zu)",
                                   path, mirLine(o, i->uid), fn->decl->name, j, k);
            if (joint) bufPrintf(out, "    j_stack = jf%zu.prev;\n", i->uid);
            if (gc->jointTypes && i->opcode == MIR_ALLOC) mcJointWatch(out, m, gc, storage, i);
            if (conditional)
                bufPrintf(out, "    if (published%zu) gc_pop(homes%zu, saved%zu, 1);\n", i->uid, i->uid, i->uid);
            else if (op == MIR_GC_SAVE)
                bufPrintf(out, "    gc_pop(homes%zu, saved%zu, %zu);\n", i->uid, i->uid, homes.count);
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
        if (cleanup) mcEmitEdge(out, &edges, b, edge, plan, clear);
        /* Keep both labels referenced under -Wunused-label. A literal
         * condition needs neither a local load nor a runtime test. */
        if (fixed) term = live == MIR_LIVE ? "true" : "false";
        if (!term && b->value) {
            const MirInst *value = b->value;
            if (row && row[value->id].action == MIR_SSA_FORWARD) value = row[value->id].value;
            term = arenaPrintf(m->arena, "v%zu", value->uid);
        }
        if (cache && !borrowed && mirFinalReturn(b)) bufPuts(out, "    if (spare) extc_disown(spare);\n");
        if (b->term == MIR_TRAP) {
            size_t uid = b->value->uid;
            if (checked && (access->external || access->inlineStorage || access->guard[uid])) mcGuardOperand(out, m, access, b->value, path, b->line);
            if (m->freestanding) {
                bufPuts(out, "    extc_host_trap(");
                mirCString(out, path);
                bufPrintf(out, ", %d, v%zu.data, (size_t)v%zu.len);\n", b->line, uid, uid);
            } else if (!prefixed) {
                bufPuts(out, "    trap_begin(");
                mirCString(out, path);
                bufPrintf(out, ", %d);\n", b->line);
            }
            if (m->runnerSlots)
                bufPrintf(out, "    if (v%zu.len) memcpy(extc_ct_reason, v%zu.data, (size_t)v%zu.len < 511 ? (size_t)v%zu.len : 511);\n",
                          uid, uid, uid, uid);
            if (!m->freestanding) bufPrintf(out, "    if (v%zu.len) fwrite(v%zu.data, 1, (size_t)v%zu.len, stderr);\n"
                           "    trap_end();\n", uid, uid, uid);
        } else if (frame && b->term == MIR_RETURN) {
            size_t state = mirReturnState(b);
            if (!state) bufPuts(out, "    goto finished;\n");
            else bufPrintf(out, "    state->pc = %zu; state->busy = false; return true;\n", state);
        } else if (branch) mcBranchExit(out, branch, b, term);
        else if (b->term == MIR_BRANCH) {
            if (branches && !queues && branches[j].bypass) {
                /* Evaluate the original selector exactly once, including any fused call. */
                bufPrintf(out, "    bool selected = %s;\n%s", term, branches[j].bypass);
                term = "selected";
            }
            bufPrintf(out, "    if (%s) goto b%zu; else goto b%zu;\n", term,
                      next ? next[b->yes->id] : b->yes->id, next ? next[b->no->id] : b->no->id);
        }
        else if (b->term == MIR_JUMP)
            bufPrintf(out, "    goto b%zu;\n", next ? next[b->yes->id] : b->yes->id);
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
    if (mcReadable) mcReadable->functions[fn->id].locals = locals;
    if (retained)
        for (size_t j = fn->params.len; j < locals.len; ++j)
            if (((Local *)vecAt(&locals, j))->retained)
                bufPrintf(out, "#undef x%zu\n", j);
    if (frame) {
        bufPuts(out, "finished:\n    if (state->link.back) unlink_live(&state->link);\n");
        if (gc->jointTypes) bufPuts(out, "    j_leave(&state->roots);\n");
        bufPuts(out, "    x0->activation = NULL; --extc_active_frames; extc_disown(state); return false;\n");
        mcFrameAliases(out, frame, storage, queues, false);
    }
    bufPuts(out, "}\n");
    return NULL;
}

/** @brief Release the per-body optimization plan even when emission rejects a layout. */
const char *mcBody(Buf *out, MirModule *m, const char **types, MirBody *fn, MirOrigins *o,
                        const MirStorage *storage, MirAnalyses *a, const bool *queues, bool slots, const bool *weakTypes, bool threads, const char *path, bool partitioned) {
    Arena temp;
    arenaInit(&temp, 4096);
    const char *error = emitBody(&temp, out, m, types, fn, o, storage, a, queues, slots,
                                 weakTypes, threads, path, partitioned);
    arenaReset(&temp);
    return error;
}
