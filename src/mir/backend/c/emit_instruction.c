#include "emit_internal.h"
#include <ctype.h>

/** @brief Terminate numeric escapes where C would consume more digits than extC. */
void mcByteLiteral(Buf *out, const char *s) {
    bufPutc(out, '"');
    while (*s) {
        char ch = *s++;
        bufPutc(out, ch);
        if (ch != '\\' || !*s) continue;
        ch = *s++;
        bufPutc(out, ch);
        if (ch == 'x') {
            for (int j = 0; j < 2 && isxdigit((unsigned char)*s); j++) bufPutc(out, *s++);
            if (isxdigit((unsigned char)*s)) bufPuts(out, "\"\"");
        } else if (ch == '0' && *s >= '0' && *s <= '7') bufPuts(out, "\"\"");
    }
    bufPutc(out, '"');
}

/** @brief Emit preselected Native operands in ABI order. */
const char *mcArenaOperands(MirModule *m, MirArenaOperands row) {
    if (!row.count) return NULL;
    Buf args;
    bufInit(&args, m->arena);
    for (size_t k = 0; k < row.count; k++) {
        MirArenaArg arg = row.args[k];
        if (k) bufPuts(&args, ", ");
        if (arg.ownerSlot) bufPrintf(&args, "owner%zu", arg.ownerSlot - 1);
        else if (arg.scope) bufPrintf(&args, "&a%zu", arg.scope);
        else bufPuts(&args, "home");
    }
    return bufCstr(&args);
}

/** @brief The generation belongs to the destination, including nested
 * positions. Array length affects runtime iteration, not generated size. */
static void renewInline(Buf *out, MirModule *m, const bool *layout, MirTypeId id,
                        const char *loc, const char *next, bool checked, const char *path, int line) {
    const MirRecord *r = mirRecord(m, id);
    if (!r) {
        const MirType *array = mirType(m, id);
        bufPrintf(out, "    for (size_t j%zu = 0; j%zu < %lld; j%zu++) {\n",
                  id, id, (long long)array->length, id);
        renewInline(out, m, layout, array->element,
                    arenaPrintf(m->arena, "(%s).data[j%zu]", loc, id),
                    arenaPrintf(m->arena, "%s.data[j%zu]", next, id), checked, path, line);
        bufPuts(out, "    }\n");
        return;
    }
    for (size_t k = 0; k < r->count; k++) {
        if (r->checkedArrays && r->checkedArrays[k]) {
            bufPrintf(out, "    %s.generation%zu = (%s).generation%zu + 1;\n", next, k, loc, k);
            if (checked) {
                bufPrintf(out, "    if (!%s.generation%zu", next, k);
                mcEmitTrap(out, path, line, "generation exhausted");
            }
        }
        if (layout[r->fields[k].type])
            renewInline(out, m, layout, r->fields[k].type,
                        arenaPrintf(m->arena, "(%s).%s", loc, MC_MEMBER(r, k)),
                        arenaPrintf(m->arena, "%s.%s", next, MC_MEMBER(r, k)), checked, path, line);
    }
}

/** @brief End inline views at the owner's release, including temporary receivers.
 *
 * An immediate hook can still read its receiver. A deferred hook sees an
 * independent snapshot, so the original expires as soon as it is queued.
 * Neither operation replaces the original record with a store. */
static void retireReceiver(Buf *out, MirModule *m, const MirValidity *access,
                           MirInst *i, const MirCallSite *call, bool checked,
                           const char *path, int line) {
    if (!call || !access->inlineStorage || !i->inputs.len) return;
    const MirDecl *d = mirDecl(m, call->declId);
    if (!d || !d->releaseHook) return;
    const MirInst *addr = mcInput(i, 0);
    const MirType *ref = mirType(m, addr->typeId);
    if (ref->kind != MT_REF || !access->inlineStorage[ref->element]) return;
    const char *slot = arenaPrintf(m->arena, "(*v%zu)", addr->uid);
    renewInline(out, m, access->inlineStorage, ref->element, slot, slot, checked, path, line);
}

/** @brief Preserve both extent guards when a counted block moves to a
 * lexical Arena. A reference needs a first element. A slice may be empty. */
static void emitBlockSize(Buf *out, MirInst *i, const char *item, size_t width,
                          const char *path, MirOrigins *o, bool checked, bool counted) {
    size_t v = i->uid;
    if (counted) {
        bufPrintf(out, "    uint64_t n%zu = (uint64_t)v%zu;\n", v, mcInput(i, 0)->uid);
        if (checked) {
            bufPrintf(out, "    if (!n%zu || n%zu > (SIZE_MAX - sizeof(Chunk) - _Alignof(max_align_t)) / sizeof(%s)",
                      v, v, item);
            mcEmitTrap(out, path, mirLine(o, v), "invalid allocation count");
        }
    }
    if (checked) {
        bufPrintf(out, "    if (n%zu > (INT64_MAX - 7) / sizeof(%s)", v, item);
        if (width) bufPrintf(out, " || n%zu > UINT32_MAX / %zu", v, width);
        mcEmitTrap(out, path, mirLine(o, v), "invalid array length");
    }
    bufPrintf(out, "    size_t bytes%zu = (size_t)n%zu * sizeof(%s);\n", v, v, item);
}

/** @brief Charge the checked byte count and select its repeated trace map. */
static void emitManagedBlock(Buf *out, MirModule *m, const MirReclamation *gc, MirInst *i,
                             const char *item, const char *arena, const char *roots,
                             const char *path, MirOrigins *o, bool checked, bool counted) {
    size_t v = i->uid, id = mirType(m, i->typeId)->element;
    const MirTraceLayout *layout = &gc->layouts[id];
    const char *td = layout->width ? arenaPrintf(m->arena, "&gc_repeat%zu", id) : "NULL";
    emitBlockSize(out, i, item, layout->width, path, o, checked, counted);
    bufPrintf(out, "    ExtcRcRegion *region%zu = gc_region(%s);\n"
                   "    if (gc_due(%s, bytes%zu)) gc_poll(%s, %s, false);\n"
                   "    void *base%zu = extc_rc_alloc(region%zu, bytes%zu, %s);\n",
              v, arena, arena, v, arena, roots, v, v, v, td);
    if (counted) bufPrintf(out, "    %s *v%zu = base%zu; (void)v%zu;\n", item, v, v, v);
}

/** @brief The target selects the carrier. Both halves come from one
 * multiplication, with the same low-first record ABI on every target. */
static void fullProduct(Buf *out, const char *type, MirInst *i) {
    size_t id = i->uid;
    bufPrintf(out, "    %s v%zu;\n"
                   "    { uint64_t a = v%zu, b = v%zu;\n"
                   "#if defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ == 16 && !defined(EXTC_NO_INT128)\n"
                   "      __extension__ typedef unsigned __int128 wide;\n"
                   "      wide product = (wide)a * b;\n"
                   "      v%zu.m0 = (uint64_t)product; v%zu.m1 = (uint64_t)(product >> 64);\n"
                   "#else\n"
                   "      uint64_t ah = a >> 32, al = (uint32_t)a, bh = b >> 32, bl = (uint32_t)b;\n"
                   "      uint64_t low = al * bl, mid = ah * bl + (low >> 32);\n"
                   "      uint64_t cross = (uint32_t)mid + al * bh;\n"
                   "      v%zu.m0 = (cross << 32) | (uint32_t)low;\n"
                   "      v%zu.m1 = ah * bh + (mid >> 32) + (cross >> 32);\n"
                   "#endif\n    }\n    (void)v%zu;\n",
              type, id, mcInput(i, 0)->uid, mcInput(i, 1)->uid, id, id, id, id, id);
}

/** @brief Arena byte zeroing is also a typed zero for ordinary integer
 * fields and inline integer arrays. Keep C initializers for any other
 * representation, including floating point and nullable pointers. */
static bool byteZeroRecord(MirModule *m, MirTypeId id) {
    return mirZeroRecord(m, id) && mcScalarRecord(m, id, mirRecord(m, id), true);
}

/** @brief Lower one instruction and its storage and cleanup obligations. */
bool mcInstruction(Buf *out, MirModule *m, const char **types, Vec *locals, MirInst *i,
                        MirOrigins *o, const char *path, const MirStorage *storage, OperandPlan *plan,
                        const MirValidity *access, const bool *weakTypes, unsigned activity,
                        const MirReclamation *gc, MirGcOp gcOp, const char *roots, size_t literal) {
    const bool checked = plan[i->id].checked;
    if (mirFloatBits(i)) {
        /* Fixed-size memcpy preserves signed zero and NaN payloads without
         * pointer punning, and lowers to a register transfer at -O3. */
        size_t src = mcInput(i, 0)->uid;
        bufPrintf(out, "    %s v%zu; _Static_assert(sizeof v%zu == sizeof v%zu, \"word width\"); "
                       "memcpy(&v%zu, &v%zu, sizeof v%zu); (void)v%zu;\n",
                  types[i->typeId], i->uid, src, i->uid, i->uid, src, i->uid, i->uid);
        return true;
    }
    if (mirFullProduct(i)) {
        fullProduct(out, types[i->typeId], i);
        return true;
    }
    if (i->opcode == MIR_RESERVE) {
        size_t slot = mcSlot(locals, i);
        if (slot == SIZE_MAX) return false;
        /* Zeroable siblings of required fields still default to zero, on
         * every entry, including a loop reusing the same physical slot. */
        bufPrintf(out, "    x%zu = (%s){0}; (void)&x%zu;\n", slot, types[i->typeId], slot);
        if (((Local *)vecAt(locals, slot))->guarded) bufPrintf(out, "    live%zu = false;\n", slot);
        return true;
    }
    if (i->opcode == MIR_ACTIVE || i->opcode == MIR_END) {
        size_t slot = mcLocalId(locals, i->name);
        if (slot == SIZE_MAX) return false;
        if (i->opcode == MIR_ACTIVE && activity != MIR_MAYBE_LIVE) {
            bufPrintf(out, "    bool v%zu = %s;\n", i->uid, activity == MIR_LIVE ? "true" : "false");
            return true;
        }
        if (!((Local *)vecAt(locals, slot))->guarded) return i->opcode == MIR_END;
        if (i->opcode == MIR_ACTIVE) bufPrintf(out, "    bool v%zu = live%zu;\n", i->uid, slot);
        else bufPrintf(out, "    live%zu = false;\n", slot);
        return true;
    }
    const bool *tracked = access->tracked;
    if (mirScopeDrain(i)) {
        size_t scope = i->data.arenaId;
        if (storage->scopes[scope] == MIR_STORAGE_LOCAL)
            bufPrintf(out, "    arena_quiesce(&a%zu);\n", scope);
        return true;
    }
    if (i->opcode == MIR_VIEW)
        return mcViewValue(out, m, types, i, o, path, checked, tracked[mirType(m, i->typeId)->element], locals, gc,
                         plan[i->id].proven);
    if (i->opcode == MIR_STRING) {
        /* Clang promotes a constant initializer to __const.fN.vUID. A
         * module-wide UID changes when any earlier function gains a value.
         * Name that constant by its ordinal in this function before LLVM
         * distributes it and its declarations across compilation units.
         * Use an assignment: an initializer would get another UID-named copy. */
        if (literal) bufPrintf(out, "    static const Bytes text%zu = {.data = (uint8_t *)", literal);
        else bufPrintf(out, "    Bytes v%zu = {.data = (uint8_t *)", i->uid);
        mcByteLiteral(out, i->data.string);
        bufPuts(out, ", .len = sizeof(");
        mcByteLiteral(out, i->data.string);
        bufPuts(out, ") - 1};");
        if (literal) bufPrintf(out, " Bytes v%zu; v%zu = text%zu;", i->uid, i->uid, literal);
        bufPrintf(out, " (void)v%zu;\n", i->uid);
        return true;
    }
    const MirCallSite *call = mirCallSite(m, i);
    if (checked && call && i->calleeValue) {
        bufPrintf(out, "    if (!v%zu", i->calleeValue->uid);
        mcEmitTrap(out, path, mirLine(o, i->uid), "null function pointer");
    }
    if (call && call->deferScope) {
        size_t target = mirCallee(m, i);
        if (target == SIZE_MAX || storage->targets[i->uid] != SIZE_MAX || i->inputs.len != 1) return false;
        bufPrintf(out, "    { struct Saved%zu *s = extc_record(sizeof *s, false, ", target);
        mirCString(out, path);
        bufPrintf(out, ", %d);\n", mirLine(o, i->uid));
        bufPrintf(out, "      s->value = *v%zu; s->header = (struct Pending){q%zu, run%zu%s}; q%zu = &s->header;",
                  mcInput(i, 0)->uid, call->deferScope, target, gc->jointTypes ? ", {0}" : "", call->deferScope);
        MirTypeId saved = mirType(m, mcInput(i, 0)->typeId)->element;
        if (gc->jointTypes && gc->jointTypes[saved])
            bufPrintf(out, " j_watch(&s->header.roots, &s->value, 1, sizeof s->value, %zu, false);", saved);
        bufPuts(out, " }\n");
        retireReceiver(out, m, access, i, call, checked, path, mirLine(o, i->uid));
        return true;
    }
    if (call && call->output) return mcOutputCall(out, m, i, call->output, checked, path, mirLine(o, i->uid));
    Primitive op = mirMemoryOp(m, i);
    if (op) return mcMemoryOperation(out, m, types, i, op, gc, access, checked, path, mirLine(o, i->uid));
    const char *arena = call && call == gc->spareCall ? "&spare" :
                        mcArenaOperands(m, storage->operands[i->uid]);
    const char *type = types[i->typeId];
    if (!type) return false;
    if (i->opcode == MIR_ALLOC) {
        Buf file;
        bufInit(&file, m->arena);
        mirCString(&file, path);
        const char *site = arenaPrintf(m->arena, "%s, %d", bufCstr(&file), mirLine(o, i->uid));
        if (gc->privateSlots && gc->privateSlots[i->uid] && !weakTypes[mirType(m, i->typeId)->element]) {
            const char *prefix = gc->privateSlots[i->uid] == 2 ? "state->" : "";
            const char *item = types[mirType(m, i->typeId)->element];
            bufPrintf(out, "    if (!%ssingle%zu) %ssingle%zu = arena_new(%s, sizeof(%s), %s);\n",
                      prefix, i->uid, prefix, i->uid, arena, item, site);
            bufPrintf(out, "    %s v%zu = %ssingle%zu; *v%zu = (%s){0};\n",
                      type, i->uid, prefix, i->uid, i->uid, item);
            return true;
        }
        if (gcOp == MIR_GC_NEW) {
            if (!arena || (!roots && gc->tier != MIR_GC_EVENT)) return false;
            MirTypeId id = mirType(m, i->typeId)->element;
            if (gc->tier == MIR_GC_EVENT) {
                const char *td = gc->layouts[id].width ? arenaPrintf(m->arena, "&gc_type%zu", id) : "NULL";
                bufPrintf(out, "    %s v%zu = extc_rc_alloc(gc_region(%s), sizeof(%s), %s); (void)v%zu;\n",
                          type, i->uid, arena, types[id], td, i->uid);
                return true;
            }
            if (!mcGcModel()) {
                const char *td = gc->layouts[id].width ? arenaPrintf(m->arena, "&gc_type%zu", id) : "NULL";
                bufPrintf(out, "    %s v%zu = gc_try_alloc(%s, sizeof(%s), %s);\n"
                               "    if (!v%zu) {\n"
                               "        ExtcRcRegion *region%zu = gc_region_for(%s, sizeof(%s));\n"
                               "        if (gc_due(%s, sizeof(%s))) gc_poll(%s, %s, false);\n"
                               "        v%zu = gc_cold_alloc(region%zu, sizeof(%s), %s);\n"
                               "    } (void)v%zu;\n",
                          type, i->uid, arena, types[id], td, i->uid, i->uid, arena, types[id],
                          arena, types[id], arena, roots, i->uid, i->uid, types[id], td, i->uid);
                return true;
            }
            bufPrintf(out, "    %s v%zu = gc_new(%s, %zu, %s, %s); *v%zu = (%s){0}; (void)v%zu;\n",
                      type, i->uid, arena, gc->heapMaps[id].pool - 1, roots, site, i->uid, types[id], i->uid);
            return true;
        }
        const MirType *target = mirType(m, i->typeId);
        bool joint = gc->jointTypes && gc->routes[i->uid] == MIR_ROUTE_TRACE;
        const char *allocate = joint ?
            arenaPrintf(m->arena, "j_new(%zu, sizeof(%s), ", gc->jointTypes[target->element] ? target->element : 0,
                        target->kind == MT_BYTES ? "uint8_t" : types[target->element]) : !i->data.reuse ? "arena_new(" :
            arenaPrintf(m->arena, "arena_reuse(%sreuse%zu, ", storage->targets[i->uid] ? "&" : "", i->uid);
        if (i->data.upgrade) {
            if (!arena) return false;
            bufPrintf(out, "    %s v%zu = weak_upgrade(%s, %zu, (uint64_t)v%zu, (uint64_t)v%zu, (uint64_t)v%zu, %s); (void)v%zu;\n",
                      type, i->uid, arena, target->element, mcInput(i, 0)->uid, mcInput(i, 1)->uid,
                      mcInput(i, 2)->uid, site, i->uid);
            return true;
        }
        if (i->data.payload && mirType(m, i->data.payload)->kind == MT_DYNAMIC && mirDynamicStats(m)) {
            if (!arena) return false;
            bufPrintf(out, "    ++(%s)->payloads; ++extc_live_payloads;\n", arena);
        }
        if (gcOp == MIR_GC_ARRAY && target->kind == MT_REF) {
            const char *item = types[target->element];
            if (!arena || !item || !roots) return false;
            emitManagedBlock(out, m, gc, i, item, arena, roots, path, o, checked, true);
            return true;
        }
        if (target->kind == MT_REF && weakTypes[target->element]) {
            const char *item = types[target->element];
            if (!item || !arena) return false;
            const char *count = i->inputs.len ? arenaPrintf(m->arena, "(uint64_t)v%zu", mcInput(i, 0)->uid) : "1";
            if (checked && i->inputs.len) {
                bufPrintf(out, "    if (!%s || %s > SIZE_MAX / sizeof(%s)", count, count, item);
                mcEmitTrap(out, path, mirLine(o, i->uid), "invalid allocation count");
            }
            const char *cell = !i->data.reuse ? "NULL" : arenaPrintf(m->arena, "&reuse%zu%sptr", i->uid,
                                                                  storage->targets[i->uid] ? "." : "->");
            bufPrintf(out, "    %s v%zu = weak_new(%s, %zu, %s * sizeof(%s), %s, %s); (void)v%zu;\n",
                      type, i->uid, arena, target->element, count, item, cell, site, i->uid);
            return true;
        }
        if (i->inputs.len && mirType(m, i->typeId)->kind == MT_REF) {
            MirTypeId id = mirType(m, i->typeId)->element;
            const char *item = types[id];
            if (!arena || !item || (mirValueObligations(m, id).effective & MIR_VALUE_RELEASE)) return false;
            if (gc->countedExit) {
                emitBlockSize(out, i, item, 0, path, o, checked, true);
                bufPrintf(out, "    %s v%zu = arena_new(%s, bytes%zu, %s); (void)v%zu;\n",
                          type, i->uid, arena, i->uid, site, i->uid);
                return true;
            }
            size_t n = mcInput(i, 0)->uid;
            if (checked) {
                bufPrintf(out, "    if (!v%zu || (uint64_t)v%zu > (SIZE_MAX - sizeof(Chunk) - _Alignof(max_align_t)) / sizeof(%s)",
                          n, n, item);
                mcEmitTrap(out, path, mirLine(o, i->uid), "invalid allocation count");
            }
            bufPrintf(out, "    %s v%zu = %s%s, (size_t)v%zu * sizeof(%s), %s); ",
                      type, i->uid, allocate, arena, n, item, site);
            /* Counted storage has always used byte-zero initialization.
             * Only a reuse cell can bypass arena_new on acquisition. */
            if (i->data.reuse)
                bufPrintf(out, "memset(v%zu, 0, (size_t)v%zu * sizeof(%s));\n", i->uid, n, item);
            else bufPrintf(out, "(void)v%zu;\n", i->uid);
            return true;
        }
        if (!i->inputs.len) {
            const MirType *ref = mirType(m, i->typeId);
            if (!arena || ref->kind != MT_REF || !ref->writable) return false;
            const char *item = types[ref->element];
            if (!item) return false;
            if (mirValueObligations(m, ref->element).effective & MIR_VALUE_RELEASE) {
                if (i->data.reuse) return false;
                bufPrintf(out, "    Owned%zu *cell%zu = arena_new(%s, sizeof *cell%zu, %s);\n",
                          ref->element, i->uid, arena, i->uid, site);
                bufPrintf(out, "    link_live(&(%s)->live, &cell%zu->link, finish%zu);\n",
                          arena, i->uid, ref->element);
                bufPrintf(out, "    %s v%zu = &cell%zu->value;\n", type, i->uid, i->uid);
                return true;
            }
            if (!joint && !i->data.reuse && !i->data.payload && byteZeroRecord(m, ref->element)) {
                bufPrintf(out, "    %s v%zu = arena_new(%s, sizeof(%s), %s); (void)v%zu;\n",
                          type, i->uid, arena, item, site, i->uid);
                return true;
            }
            bufPrintf(out, "    %s v%zu = %s%s, sizeof(%s), %s); *v%zu = (%s){0};\n",
                      type, i->uid, allocate, arena, item, site, i->uid, item);
            const MirRecord *activation = mirRecord(m, ref->element);
            if (activation && activation->activation) {
                const MirDecl *step = mirDecl(m, activation->activation-1);
                if (!step || step->resumes != i->data.payload || i->data.reuse) return false;
                bufPrintf(out, "    attach%zu(%s, v%zu, %s);\n", step->bodyId, arena, i->uid, site);
            }
            return true;
        }
        const MirType *view = mirType(m, i->typeId);
        const char *item = view->kind == MT_BYTES ? "uint8_t" : types[view->element];
        bool slots = mirSlotPayload(m, view->element) != 0;
        size_t n = mcInput(i, 0)->uid;
        if (!arena || !item) return false;
        bufPrintf(out, "    uint64_t n%zu = (uint64_t)v%zu;\n", i->uid, n);
        if (checked) {
            bufPrintf(out, "    if (n%zu > INT64_MAX || n%zu > (SIZE_MAX - sizeof(Chunk) - _Alignof(max_align_t)) / sizeof(%s)",
                      i->uid, i->uid, item);
            mcEmitTrap(out, path, mirLine(o, i->uid), "invalid array length");
        }
        if (gcOp == MIR_GC_ARRAY) {
            if (!roots) return false;
            emitManagedBlock(out, m, gc, i, item, arena, roots, path, o, checked, false);
            bufPrintf(out, "    %s v%zu = {.data = base%zu, .len = (int64_t)n%zu, .gc_base = base%zu};\n",
                      type, i->uid, i->uid, i->uid, i->uid);
        } else if (gc->entryArrays) {
            emitBlockSize(out, i, item, 0, path, o, checked, false);
            bufPrintf(out, "    %s v%zu = {.data = arena_numeric(%s, bytes%zu, %s), .len = (int64_t)n%zu};\n",
                      type, i->uid, arena, i->uid, site, i->uid);
        } else bufPrintf(out, "    %s v%zu = {.data = %s%s, (size_t)n%zu * sizeof(%s), %s), .len = (int64_t)n%zu};\n",
                  type, i->uid, allocate, arena, i->uid, item, site, i->uid);
        if (tracked[view->element] && access->epoch[i->uid]) {
            if (joint) bufPrintf(out, "    v%zu.epoch = j_epoch(v%zu.data);\n", i->uid, i->uid);
            else bufPrintf(out, "    v%zu.epoch = arena_new(%s, sizeof(uint64_t), %s); *v%zu.epoch = 0;\n",
                      i->uid, arena, site, i->uid);
        }
        if (slots) {
            bufPrintf(out, "    v%zu.owner = %s;\n", i->uid, arena);
            /* Keep payload stride independent of the cleanup policy.
             * Leave inactive links and dormant payload storage untouched. */
            if (checked) {
                bufPrintf(out, "    if (n%zu > (SIZE_MAX - sizeof(Chunk) - _Alignof(max_align_t)) / sizeof(Slot%zu)",
                          i->uid, view->element);
                mcEmitTrap(out, path, mirLine(o, i->uid), "invalid array length");
            }
            bufPrintf(out, "    v%zu.cells = arena_new(%s, (size_t)n%zu * sizeof(Slot%zu), %s);\n",
                      i->uid, arena, i->uid, view->element, site);
            bufPrintf(out, "    v%zu.active = arena_new(%s, (size_t)n%zu, %s);\n", i->uid, arena, i->uid, site);
            return true;
        }
        /* Reuse cells may already contain a value. */
        if (!i->data.reuse && (view->kind == MT_BYTES || mcIntegerType(mirType(m, view->element)) ||
                               (gcOp != MIR_GC_ARRAY && byteZeroRecord(m, view->element)))) return true;
        /* C Annex F gives +0.0 the all-zero object representation in
         * both binary formats. Ask the target preprocessor, never the
         * compiler host. Other targets keep the typed loop. */
        const MirType *element = mirType(m, view->element);
        bool ieee = !i->data.reuse && gcOp != MIR_GC_ARRAY && mcFloatType(element) && !element->nominal;
        if (ieee) bufPuts(out, "#if !defined(__STDC_IEC_559__) || (__STDC_IEC_559__ != 1)\n");
        bufPrintf(out, "    for (int64_t k = 0; k < v%zu.len; ++k) v%zu.data[k] = (%s){0};\n",
                  i->uid, i->uid, item);
        if (ieee) bufPuts(out, "#endif\n");
        return true;
    }
    const char *loc = NULL;
    if (i->place.kind != MP_NONE) {
        if (i->place.kind == MP_FIELD && !strcmp(i->place.key, "data")) {
            const MirType *base = mirType(m, i->place.base->typeId);
            if (base->kind == MT_REF) base = mirType(m, base->element);
            if (mirIsView(base) && access->required[base->element]) return false;
        }
        loc = mcLvalue(out, m, locals, i, o, path, plan);
        if (!loc) return false;
        /* A block-local record literal stores its fields in the fresh SSA
         * temporary itself. Joint tracing rescans live stack roots before
         * sweep. Publishing the value through a pointer, array or global
         * still needs its own barrier. */
        if (gc->jointTypes && i->opcode == MIR_STORE && i->place.kind != MP_LOCAL &&
            i->value->opcode != MIR_NULL && gc->jointTypes[i->typeId] &&
            !(i->place.kind == MP_FIELD && i->place.base->opcode == MIR_AGGREGATE &&
              mirType(m, i->place.base->typeId)->kind == MT_RECORD))
            bufPrintf(out, "    j_write(%zu, &v%zu);\n", i->typeId, i->value->uid);
        if (checked && i->place.kind == MP_INDEX && i->opcode != MIR_STORE &&
            !plan[i->id].fieldWrite) {
            const MirType *base = mirType(m, i->place.base->typeId);
            if (base->kind == MT_REF) base = mirType(m, base->element);
            if (mirIsView(base) && access->required[base->element])
                mcCheckElement(out, m, base->element, loc, path, mirLine(o, i->uid));
        }
        if (plan[i->id].direct) {
            /* lvalue has already emitted this projection's bounds check. */
            plan[i->id].location = loc;
            return true;
        }
        if (i->place.kind == MP_INDEX) {
            const MirType *base = mirType(m, i->place.base->typeId);
            if (i->opcode == MIR_STORE && mirIsView(base) && gc->jointSlots && gc->jointSlots[base->element]) {
                size_t x = i->place.base->uid;
                bufPrintf(out, "    j_slots_set(v%zu.slots, &%s, 1);\n", x, loc);
            }
            if (checked && mirIsView(base) && mirManagedElement(m, base->element) && access->external) {
                bufPrintf(out, "    if (v%zu.slots && !slot_live(v%zu.slots, &%s)",
                          i->place.base->uid, i->place.base->uid, loc);
                mcEmitTrap(out, path, mirLine(o, i->uid), "unoccupied element");
            }
            if (mirIsView(base) && mirSlotPayload(m, base->element)) {
                size_t x = i->place.base->uid, y = i->place.subscript->uid;
                const char *active = arenaPrintf(m->arena, "v%zu.active[v%zu]", x, y);
                const char *cell = arenaPrintf(m->arena, "v%zu.cells[v%zu]", x, y);
                if (i->opcode == MIR_ADDR) return false;
                if (i->opcode == MIR_STORE) {
                    if (i->value->typeId != base->element) return false;
                    bufPrintf(out, "    if (v%zu.owner) {\n", x);
                    bufPrintf(out, "        if (%s) unlink_live(&%s.link);\n", active, cell);
                    bufPrintf(out, "        %s = v%zu.tag != 0;\n", active, i->value->uid);
                    bufPrintf(out, "        if (%s) { %s.value = &%s; link_live(&v%zu.owner->live, &%s.link, retire%zu); }\n",
                              active, cell, loc, x, cell, base->element);
                    bufPrintf(out, "    }\n    %s = v%zu;\n", loc, i->value->uid);
                    return true;
                }
                bufPrintf(out, "    %s v%zu = !v%zu.owner || %s ? %s : (%s){0}; (void)v%zu;\n",
                          type, i->uid, x, active, loc, type, i->uid);
                return true;
            }
        }
        if (i->opcode == MIR_STORE) {
            MirTypeId dst = i->typeId;
            const Local *binding = i->place.kind == MP_LOCAL ?
                vecAt(locals, mcSlot(locals, i)) : NULL;
            if (binding) dst = binding->typeId;
            if (!mirAssignable(m, dst, i->value)) return false;
            bool counted = gc->tier == MIR_GC_EVENT && gc->layouts[dst].width;
            if (counted)
                bufPrintf(out, "    void *old%zu = (void *)%s; if (v%zu) extc_rc_inc((void *)v%zu);\n",
                          i->uid, loc, i->value->uid, i->value->uid);
            if (gc->tier == MIR_GC_SWEEP && !i->declaration && i->place.kind == MP_LOCAL && i->value->opcode == MIR_NULL &&
                mirType(m, dst)->kind == MT_REF && gc->layouts[dst].width && !mcGcModel())
                bufPrintf(out, "    gc_root_detach(%s);\n", loc);
            /* A deferred stack position may be overwritten through a
             * projection while its old value is still live in a register.
             * Direct scalar bindings in this activation were seeded eagerly.
             * A certified lexical edge is never a saved stack location:
             * neither its old nor new target belongs to a T2 slab. */
            if (gc->tier == MIR_GC_SWEEP && (gc->calls || gc->lazyRoots) &&
                gcOp != MIR_GC_BARRIER && gc->layouts[dst].width && !mcGcModel() &&
                (!gc->points || !gc->points[i->uid].localBound) &&
                (i->place.kind == MP_INDEX || i->place.kind == MP_FIELD ||
                 (binding && binding->initial != i &&
                  ((gc->lazyRoots && gc->layouts[dst].width > MIR_GC_EAGER_WIDTH) || binding->indirect)))) {
                const MirTraceLayout *layout = &gc->layouts[dst];
                bufPuts(out, "    if (extc_rc_wb) {\n");
                for (size_t k = 0; k < layout->count; ++k) {
                    const MirTracePath *path = &layout->paths[k];
                    mcTraceLoop(out, path);
                    bufPuts(out, "        extc_rc_shade((void *)");
                    if (path->option) {
                        bufPrintf(out, "(%s", loc);
                        mcTraceSuffix(out, path, false);
                        bufPuts(out, ".tag == 1 ? ");
                    }
                    bufPuts(out, loc);
                    mcTraceSuffix(out, path, false);
                    if (path->option) bufPuts(out, ".data.v1.f0 : NULL)");
                    bufPuts(out, ");\n");
                }
                bufPuts(out, "    }\n");
            }
            if (!counted && gcOp == MIR_GC_BARRIER) mcEmitBarriers(out, m, gc, i, loc);
            if (!i->declaration && access->inlineStorage && access->inlineStorage[dst]) {
                const char *next = arenaPrintf(m->arena, "next%zu", i->uid);
                bufPrintf(out, "    %s %s = v%zu;\n", types[dst], next, i->value->uid);
                renewInline(out, m, access->inlineStorage, dst, loc, next, checked, path, mirLine(o, i->uid));
                bufPrintf(out, "    %s = %s;", loc, next);
            } else if (!(binding && binding->initial == i && i->value->opcode == MIR_AGGREGATE &&
                         !i->value->inputs.len)) {
                /* The retained block already zeroed every field on acquisition. */
                if (plan[i->value->id].zeroLocal)
                    bufPrintf(out, "    memset(&(%s), 0, sizeof(%s));", loc, loc);
                else bufPrintf(out, "    %s = v%zu;", loc, i->value->uid);
            }
            if (mirSnapshotStore(m, i))
                mcSnapshotBytes(out, m, i->place.globalId, loc, tracked, path, mirLine(o, i->uid));
            if (counted) bufPrintf(out, " if (old%zu) extc_rc_dec(old%zu);", i->uid, i->uid);
            if (i->place.kind == MP_LOCAL) {
                size_t slot = mcSlot(locals, i);
                bufPrintf(out, " (void)%s;", loc);
                if (((Local *)vecAt(locals, slot))->guarded) bufPrintf(out, " live%zu = true;", slot);
            }
            bufPutc(out, '\n');
            return true;
        }
    }
    if (checked && i->opcode == MIR_PAYLOAD && !(plan[i->id].proven & MIR_PROVEN_PAYLOAD)) {
        MirInst *subject = mcInput(i, 0);
        size_t tag = mirVariantIndex(mirEnum(m, subject->typeId), i->name);
        bufPrintf(out, "    if (v%zu.tag != %zuU", subject->uid, tag);
        mcEmitTrap(out, path, mirLine(o, i->uid), "inactive enum payload");
    }
    if (checked && !mcArithmeticChecks(out, m, i, o, path, plan[i->id].proven)) return false;
    if (plan[i->id].zeroLocal) return true; /* Initialized by the following declaration. */
    bool returns = strcmp(type, "void") != 0;
    if (plan[i->id].borrow) {
        bufPrintf(out, "    const %s *v%zu = &(%s); (void)v%zu;\n", type, i->uid, loc, i->uid);
        return true;
    }
    if (plan[i->id].constant && mirType(m, i->typeId)->writable)
        type = arenaPrintf(m->arena, "const %s", type);
    const MirBoundary *boundary = access->external && call ? mirForeign(m, i) : NULL;
    if (boundary && boundary->ends) bufPrintf(out, "    lease_end(v%zu);\n", mcInput(i, 0)->uid);
    if (plan[i->id].arrayCall)
        bufPrintf(out, "    %s v%zu; ", type, i->uid);
    else if (returns) bufPrintf(out, "    %s v%zu = ", type, i->uid);
    else if (i->opcode != MIR_CALL) return false;
    if (!mcExpression(out, m, i, type, loc, arena, NULL, plan)) return false;
    if (returns) bufPrintf(out, "; (void)v%zu", i->uid);
    bufPuts(out, ";\n");
    if (boundary && boundary->ownedResult) bufPrintf(out, "    lease_begin(v%zu);\n", i->uid);
    if (call) retireReceiver(out, m, access, i, call, checked, path, mirLine(o, i->uid));
    return true;
}

/** @brief Check before reading data or length, including operands frozen before a call. */
void mcGuardOperand(Buf *out, MirModule *m, const MirValidity *v, MirInst *arg,
                         const char *path, int line) {
    if (!arg || arg->opcode == MIR_STRING) return;
    const MirType *t = mirType(m, arg->typeId);
    if (!mirIsView(t) || !v->tracked[t->element]) return;
    bufPrintf(out, "    if (v%zu.epoch && *v%zu.epoch != v%zu.stamp", arg->uid, arg->uid, arg->uid);
    mcEmitTrap(out, path, line, "invalidated view");
}
