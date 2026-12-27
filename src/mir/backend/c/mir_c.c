#include "emit_internal.h"
#include "platform_info.h"

/* The MIR backend has no access to the AST, Plan or classic C emitter.
 * Numeric names isolate source identifiers from the target's namespace. */
#include "console_import.h"
#include "std_console.inc"
#include "rt_exit.inc"
#include "rt_owned.inc"
#include "rt_plate_scope.inc"
#include "rt_thread.inc"
#include "rt_winsock.inc"
#include "rt_wait.inc"
#include "rt_events.inc"
#include "rt_sockets.inc"
/** @brief Emit a verified static data tree. Never evaluate a source expression here. */
void mcStaticData(Buf *out, MirModule *m, const char **types, MirTypeId id, const MirConstant *v) {
    const MirRecord *record = mirRecord(m, id);
    const MirEnum *en = mirEnum(m, id);
    switch (v->kind) {
    case MC_ZERO:
        bufPuts(out, record || (en && !en->tagOnly) || mirType(m, id)->kind == MT_ARRAY ? "{0}" : "0");
        return;
    case MC_FUNCTION: bufPrintf(out, "&extc_target%zu", v->function - 1); return;
    case MC_BITS: bufPrintf(out, "(%s)%lluULL", types[id], (unsigned long long)v->bits); return;
    case MC_REAL: mcEmitRealLiteral(out, v->real); return;
    case MC_STRING:
        bufPuts(out, "{.data=(uint8_t *)");
        mcByteLiteral(out, v->string);
        bufPuts(out, ",.len=sizeof(");
        mcByteLiteral(out, v->string);
        bufPuts(out, ")-1}");
        return;
    case MC_VARIANT:
        if (en->tagOnly) {
            bufPrintf(out, "%zu", v->tag);
            return;
        }
        bufPrintf(out, "{.tag=%zu", v->tag);
        if (v->childCount) bufPrintf(out, ",.data.v%zu={", v->tag);
        break;
    case MC_FIELDS: case MC_ARRAY:
        if (!v->childCount) {
            bufPuts(out, "{0}");
            return;
        }
        bufPuts(out, record ? "{" : "{.data={");
        break;
    }
    for (size_t k = 0; k < v->childCount; k++) {
        if (k) bufPuts(out, ",");
        if (record) bufPrintf(out, ".m%zu=", k);
        else if (en) bufPrintf(out, ".f%zu=", k);
        MirTypeId field = record ? record->fields[k].type :
                          en ? en->variants[v->tag].payloadTypes[k] : mirType(m, id)->element;
        mcStaticData(out, m, types, field, &v->children[k]);
    }
    bufPuts(out, !record && v->childCount ? "}}" : "}");
}


/** @brief Each command has a complete activation and its own hidden ABI. */
static const char *commandWrapper(Buf *out, MirModule *m, MirAnalyses *a, const char **types,
                                  MirBody *entry, bool buildValues) {
    MirTypeId argvType = 0;
    if (entry->params.len > 1) return "too many entry parameters";
    if (entry->params.len) {
        argvType = ((MirParam *)entry->params.data)->typeId;
        const MirType *list = mirType(m, argvType);
        const MirType *item = list ? mirType(m, list->element) : NULL;
        if (!list || !item || list->kind != MT_VIEW || item->kind != MT_BYTES || list->writable || item->writable)
            return "expected read-only command line arguments";
    }
    const char *ret = types[entry->decl->returnType];
    if (!ret || (strcmp(ret, "int32_t") && strcmp(ret, "void"))) return "expected entry returning i32 or void";
    const MirAbiLayout *layout = mirAbiLayout(a, entry->decl->id);
    bool home = layout->home != SIZE_MAX;
    if (layout->blocked || layout->firstParam != (size_t)home) return "invalid native entry ABI";
    bool returns = !mirControl(a, entry->id)->neverReturns;
    bool result = returns && strcmp(ret, "void") != 0;
    bufPrintf(out, "static int32_t command%zu(int argc, const char *const *argv, int skip) { "
                   "(void)argc; (void)argv; (void)skip; ", entry->id);
    if (buildValues && !m->runnerSlots) bufPuts(out, "build_values(); ");
    if (home) bufPuts(out, "Arena root = {0}; ");
    if (argvType) {
        bufPuts(out, "Bytes *items = extc_owned(argc ? (size_t)argc : 1, sizeof *items, true); "
                     "if (!items) return EXIT_FAILURE; "
                     "for (int j = 0; j < argc; j++) items[j] = (Bytes){"
                     ".data = (uint8_t *)argv[j ? j+skip : 0], .len = (int64_t)strlen(argv[j ? j+skip : 0])}; ");
        bufPrintf(out, "%s args = {.data = items, .len = argc}; ", types[argvType]);
    }
    bufPrintf(out, "%sf%zu(%s%s); ", result ? "int result = " : "", entry->id, home ? "&root" : "",
              argvType ? (mirAbiIndirect(layout, 0) ? (home ? ", &args" : "&args") :
                                                      (home ? ", args" : "args")) : "");
    if (!returns) {
        bufPuts(out, "}\n");
        return NULL;
    }
    if (m->runnerSlots) bufPuts(out, "build_values(); ");
    for (size_t k = m->globals.len; k; k--) {
        const MirGlobal *g = vecAt(&m->globals, k - 1);
        if (!g->cleanup) continue;
        const MirDecl *release = mirDecl(m, g->cleanup - 1);
        bufPrintf(out, "f%zu(&g%zu); ", release->bodyId, k - 1);
    }
    if (home) bufPuts(out, "arena_drop(&root); ");
    if (argvType) bufPuts(out, "extc_disown(items); ");
    bufPrintf(out, "return %s; }\n", result ? "result" : "0");
    return NULL;
}

/** @brief Dispatch before evaluating globals or running any user code. */
static void dispatchCommands(Buf *out, MirModule *m, MirBody *entry) {
    bufPuts(out, "static void usage(const char *prog) {\n"
                 "    printf(\"usage: %s [-m <module>] [args...]\\n       %s --help\\n\", prog, prog);\n");
    bufPuts(out, entry ? "    puts(\"\\nWithout -m it runs the program's own entry.\");\n" :
                         "    puts(\"\\nPass -m to pick one of the compiled-in modules.\");\n");
    bufPuts(out, "    puts(\"\\nmodules:\");\n");
    for (size_t j = 0; j < m->bodies.len; j++) {
        const MirDecl *d = ((MirBody *)vecAt(&m->bodies, j))->decl;
        if (d->command)
            bufPrintf(out, "    printf(\"  -m %%-16s %%s\\n\", \"%s\", \"%s\");\n", d->command, d->description);
    }
    bufPuts(out, "}\nstatic int32_t dispatch(int argc, const char *const *argv) {\n"
                 "    const char *prog = argc ? argv[0] : \"\";\n"
                 "    if (argc > 1 && (!strcmp(argv[1], \"--help\") || !strcmp(argv[1], \"-h\"))) { usage(prog); return 0; }\n"
                 "    if (argc > 1 && !strcmp(argv[1], \"-m\")) {\n"
                 "        if (argc < 3) { fprintf(stderr, \"%s: -m needs a module name\\n\", prog); usage(prog); return 2; }\n"
                 "        const char *name = argv[2];\n");
    for (size_t j = 0; j < m->bodies.len; j++) {
        const MirDecl *d = ((MirBody *)vecAt(&m->bodies, j))->decl;
        if (d->command) bufPrintf(out, "        if (!strcmp(name, \"%s\")) return command%zu(argc-2, argv, 2);\n", d->command, j);
    }
    bufPuts(out, "        fprintf(stderr, \"%s: unknown module '%s'\\n\", prog, name); usage(prog); return 2;\n    }\n");
    if (entry) bufPrintf(out, "    return command%zu(argc, argv, 0);\n", entry->id);
    else bufPuts(out, "    usage(prog); return 2;\n");
    bufPuts(out, "}\n");
}

/** @brief Emit one checked program and record its required link inputs. */
const char *mirEmitC(MirModule *m, MirOrigins *o, MirAnalyses *a, Buf *out, MirCProduct *product) {
    MirBody *entry = NULL;
    bool library = false, commands = false;
    bool platform = m->prologues.len != 0, floatBits = false;
    for (size_t k = 0; k < m->declarations.len && !(platform && floatBits); k++) {
        const MirDecl *d = mirDecl(m, k);
        const MirBoundary *c = d->boundary;
        platform |= c && (c->library || c->body);
        floatBits |= d->primitive == PRIM_FLOAT_BITS;
    }
    if (platform) bufPuts(out, "#ifndef _GNU_SOURCE\n#define _GNU_SOURCE 1\n#endif\n");
    bufPuts(out, "#include <stdint.h>\n#include <stdbool.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n");
    if (floatBits)
        bufPuts(out, "#include <float.h>\n"
                     "_Static_assert(FLT_RADIX == 2 && FLT_MANT_DIG == 24 && DBL_MANT_DIG == 53 && "
                     "FLT_MAX_EXP == 128 && DBL_MAX_EXP == 1024 && "
                     "FLT_MIN_EXP == -125 && DBL_MIN_EXP == -1021, \"binary32/64 required\");\n");
    if (m->prologues.len)
        bufPuts(out, "#if defined(__GNUC__) || defined(__clang__)\n"
                     "#define __extc_c_unused __attribute__((unused))\n"
                     "#else\n#define __extc_c_unused\n#endif\n");
    for (size_t k = 0; k < m->prologues.len; k++) {
        MirCText *p = vecAt(&m->prologues, k);
        if (!product->source.omitLines)
            mcCSourceLine(out, productSourcePath(m->arena, product->source.rules, p->path), p->line);
        bufPuts(out, p->text);
        bufPutc(out, '\n');
        if (!product->source.omitLines) bufPuts(out, "#line 1 \"<generated>\"\n");
    }
    /* A declaration-only unit has no body to analyze. Keep file-level C. */
    if (product->allowNoEntry && !m->bodies.len) {
        bufPuts(out, "typedef int extc_empty_translation_unit;\n");
        return NULL;
    }
    bool runtime = false, reuse = false;
    unsigned outputs = 0;
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirStorage *storage = mirStorage(a, j);
        reuse |= mirFacts(a, j)->reusable != NULL;
        /* Include only calls that survive control-flow pruning. */
        outputs |= mirControl(a, j)->outputMask;
        commands |= fn->decl->command != NULL;
        for (size_t k = 0; k < storage->scopeCount; k++)
            runtime |= storage->scopes[k] != MIR_STORAGE_OMIT;
        if (fn->decl->boundary && fn->decl->boundary->exported) library = true;
        if (!fn->dependency && !strcmp(fn->decl->name, "main")) entry = fn;
    }
    if (!entry && !library && !commands && !product->allowNoEntry)
        return "expected main() or main(args: slice<slice<u8>>)";
    const MirReclamation *gc = mirReclamation(a);
    bool viewRoots = gc->tier == MIR_GC_SWEEP && gc->views;
    if (gc->externalOption && mcGcModel()) return "external GC slots require the shared collector";
    if (gc->tier == MIR_GC_SWEEP && gc->repeats && !viewRoots && mcGcModel())
        return "counted GC blocks require the shared collector";
    if (viewRoots && mcGcModel()) return "dynamic GC views require the shared collector";
    if (gc->tier == MIR_GC_SWEEP && gc->wide && mcGcModel()) return "wide GC arrays require the shared collector";
    const bool *tracked = mirValidity(a, entry ? entry->id : 0)->tracked;
    for (size_t j = 1; j < m->types.len; j++) {
        if (mirType(m, j)->kind != MT_BYTES) continue;
        bufPrintf(out, "typedef struct { uint8_t *data; int64_t len; %s%s} Bytes;\n",
                  mcStampFields(tracked[mirType(m, j)->element]), viewRoots ? "void *gc_base; " : "");
        break;
    }
    bool console = outputs & ((1u << MIR_IO_PRINT) | (1u << MIR_IO_LINE) |
                              (1u << MIR_IO_BYTES) | (1u << MIR_IO_OUT));
    bool flush = outputs & ((1u << MIR_IO_FLUSH) | (1u << MIR_IO_FLUSH_ALL) | (1u << MIR_IO_ERR));
    bool consoleFloat = false;
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirBoundary *c = mirDecl(m, j)->boundary;
        if (!mcConsoleImport(c)) continue;
        if (!strcmp(c->symbol, "extc_cout_flush")) flush = true;
        else console = true;
        consoleFloat |= !strcmp(c->symbol, "extc_cout_f64");
    }
    if (console) {
        if (consoleFloat) bufPuts(out, "#define EXTC_COUT_F64 1\n");
        bufPutn(out, (const char *)extc_std_console, extc_std_console_len);
        if (consoleFloat) bufPuts(out, "#undef EXTC_COUT_F64\n");
    }
    bool parallel = false;
    for (size_t k = 0; k < m->calls.len; k++)
        parallel |= ((MirCallSite *)vecAt(&m->calls, k))->partition != MIR_SERIAL;
    bool threads = parallel, recursion = false;
    for (size_t k = 0; k < m->bodies.len; k++) {
        MirBody *fn = vecAt(&m->bodies, k);
        recursion |= !fn->decl->unchecked && mirInlineAdvice(a, k)->recursive;
        for (size_t n = 0; n < fn->groups.len; n++)
            threads |= ((MirGroup *)vecAt(&fn->groups, n))->kind == MIR_GROUP_NURSERY;
    }
    bufPutn(out, (const char *)extc_rt_exit, extc_rt_exit_len);
    bufPuts(out, "#if defined(__GNUC__) || defined(__clang__)\n"
                 "#define EXTC_MIR_LOCAL static __attribute__((unused))\n"
                 "#define EXTC_MIR_INLINE EXTC_MIR_LOCAL inline __attribute__((always_inline))\n"
                 "#define EXTC_MIR_SEPARATE EXTC_MIR_LOCAL __attribute__((noinline))\n"
                 "#else\n#define EXTC_MIR_LOCAL static\n#define EXTC_MIR_INLINE static inline\n"
                 "#define EXTC_MIR_SEPARATE static\n#endif\n");
    /* With no stdout writer the private buffer is always empty. Preserve
     * the callable provider and the independent flush-all and stderr effects. */
    if (flush && !console) bufPuts(out, "EXTC_MIR_LOCAL inline void extc_cout_flush(void) {}\n");
    mcTrapRuntime(out, console, threads);
    MirRuntime rt = {.threads = threads, .stackProbe = recursion, .leases = mirValidity(a, entry ? entry->id : 0)->external};
    mirEmitRuntime(m, out, &rt);
    if (rt.leases) mirEmitLeases(out);
    bool slots = threads, frames = false, channels = false, shared = false;
    for (size_t j = 1; j < m->types.len; j++) {
        const MirType *view = mirType(m, j);
        if (mirIsView(view) && mirSlotPayload(m, view->element)) slots = true;
        if (mirHandleElement(m, j, MIR_ROLE_CHANNEL)) slots = channels = true;
        if (mirHandleElement(m, j, MIR_ROLE_SHARED) || mirHandleElement(m, j, MIR_ROLE_SNAPSHOT))
            slots = shared = true;
    }
    for (size_t j = 0; j < m->bodies.len; j++) {
        const MirDecl *decl = ((MirBody *)vecAt(&m->bodies, j))->decl;
        if (decl->completeRelease || decl->resumes) slots = true;
        if (decl->resumes) frames = true;
    }
    bool weak = false;
    bool *weakTypes = arenaAllocZero(m->arena, (1 + m->types.len) * sizeof *weakTypes);
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirDecl *d = mirDecl(m, j);
        if (d->primitive < PRIM_WEAK_ADDR || d->primitive > PRIM_WEAK_GEN) continue;
        MirTypeId id = *(const MirTypeId *)mirInstance(m, j)->arguments.data;
        if (mirShape(m, id) != MIR_PLAIN || (mirValueObligations(m, id).effective & MIR_VALUE_RESOURCE))
            return arenaPrintf(m->arena, "%s: weak target must have a self-contained, non-resource layout", d->name);
        weakTypes[id] = weak = true;
    }
    bool wake = false;
    if (!weak || channels) {
        for (size_t j = 0; j < m->bodies.len; j++) {
            MirBody *fn = vecAt(&m->bodies, j);
            for (size_t k = 0; k < fn->blocks.len; k++) {
                MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
                for (size_t n = 0; n < b->code.len; n++) {
                    MirInst *i = *(MirInst **)vecAt(&b->code, n);
                    if (i->opcode == MIR_ALLOC && i->data.upgrade) weak = true;
                    if (i->opcode == MIR_SYNC && i->data.sync == MIR_DESCRIPTOR) wake = true;
                }
            }
        }
    }
    bool stats = mirDynamicStats(m);
    bool owned = runtime || slots || weak || rt.plate || stats || rt.events;
    for (size_t j = 0; m->runnerSlots && !owned && j < m->globals.len; ++j) {
        const MirGlobal *g = vecAt(&m->globals, j);
        owned = g->buildSlot && mirPackedVariable(m, g->typeId);
    }
    for (size_t j = 0; !owned && j < m->calls.len; j++)
        owned = ((MirCallSite *)vecAt(&m->calls, j))->deferScope != 0;
    for (size_t j = 0; !owned && j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        owned = (fn == entry || fn->decl->command) && fn->params.len;
    }
    if (owned) {
        if (gc->tier == MIR_GC_SWEEP && gc->multi && !mcGcModel() && !threads && !rt.events)
            bufPuts(out, "#define EXTC_MIR_HANDLE_CACHE 1\n");
        if (gc->tier == MIR_GC_SWEEP && gc->retainRoots && !mcGcModel() && !threads && !rt.events)
            bufPuts(out, "#define EXTC_MIR_ROOT_CACHE 1\n");
        if (rt.events) bufPuts(out, "#define EXTC_STORAGE_EVENTS\n");
        if (threads || rt.events) bufPuts(out, "#define EXTC_STORAGE_THREADS\n");
        bufPutn(out, (const char *)extc_rt_owned, extc_rt_owned_len);
        /* Job and defer records have no recoverable allocation result. */
        bufPuts(out,
            "EXTC_MIR_LOCAL inline void *extc_record(size_t size, bool zero, const char *file, int line) {\n"
            "    void *p = extc_owned(1, size, zero);\n"
            "    if (!p) trap_text(file, line, \"out of memory\");\n"
            "    return p;\n"
            "}\n");
    }
    product->threads = threads || channels || shared;
    product->winsock = wake || rt.events;
    if (product->winsock) bufPutn(out, (const char *)extc_rt_winsock, extc_rt_winsock_len);
    if (rt.wait) bufPutn(out, (const char *)extc_rt_wait, extc_rt_wait_len);
    if (rt.events) {
        bufPutn(out, (const char *)extc_rt_events, extc_rt_events_len);
        bufPutn(out, (const char *)extc_rt_sockets, extc_rt_sockets_len);
    }
    rt.owned = owned;
    rt.frames = frames;
    if (rt.plate) bufPutn(out, (const char *)extc_rt_plate_scope, extc_rt_plate_scope_len);
    if (stats) bufPuts(out,
        "static _Atomic(int64_t) extc_library_payloads;\n"
        "#define extc_live_payloads (*(extc_storage ? &extc_storage->payloads : &extc_library_payloads))\n"
        "int64_t extc_dyn_liveSlots(void) { return extc_live_payloads; }\n");
    if (runtime || slots || weak) mcArenaRuntime(out, slots, weak, stats, frames, gc);
    if (reuse) mcReuseRuntime(out);
    const char **types = arenaAllocZero(m->arena, (m->types.len + 1) * sizeof *types);
    bool *seen = arenaAllocZero(m->arena, (m->types.len + 1) * sizeof *seen);
    mirDeclareAggregates(out, m, false);
    for (size_t id = 1; id < m->types.len; id++) mcEmitType(out, m, id, types, seen, tracked, viewRoots);
    if (gc->ops) mcEmitCollector(out, m, gc, types);
    const char *importError = mcCImports(out, m, types, rt.events, product->source);
    if (importError) return importError;
    const char *jsonError = mirEmitJson(m, out, types);
    if (jsonError) return jsonError;
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirInlineAdvice *advice = mirInlineAdvice(a, j);
        if (advice->recursive && fn->decl->inlinePolicy == MIR_INLINE_ALWAYS)
            return arenaPrintf(m->arena, "%s: recursive @inline body", fn->decl->name);
        if (!mcSignature(out, types, fn, mirAbiLayout(a, fn->decl->id), mirControl(a, j)->neverReturns,
                         advice, gc->spareCall))
            return arenaPrintf(m->arena, "%s: unsupported signature", fn->decl->name);
        bufPuts(out, ";\n");
        if (mcInlineArray(m, a, fn)) {
            mcArraySignature(out, types, fn);
            bufPuts(out, ";\n");
        }
    }
    const char *adapterError = mcCAdapters(out, m, types, a, console);
    if (adapterError) return adapterError;
    bool state = false;
    const char *dataError = mcProgramData(out, m, types, entry || commands, &state);
    if (dataError) return dataError;
    bool buildValues = false;
    const char *problem = mirEmitBuildValues(m, out, types, state, &buildValues, product);
    if (problem) return problem;
    for (size_t j = 0; j < m->bodies.len; j++) {
        const MirDecl *d = ((MirBody *)vecAt(&m->bodies, j))->decl;
        if (!d->completeRelease) continue;
        MirTypeId item = mirInstance(m, d->id)->receiver;
        if (!types[item] || mirAbiLayout(a, d->id)->firstParam) return "invalid cleanup ABI";
        bufPrintf(out, "typedef struct { Live link; %s value; } Owned%zu;\n", types[item], item);
        bufPrintf(out, "EXTC_MIR_LOCAL inline void drop_element%zu(void *s) { f%zu(s); }\n", item, j);
        bufPrintf(out, "EXTC_MIR_LOCAL inline void finish%zu(Live *s) { f%zu(&((Owned%zu *)s)->value); }\n",
                  item, j, item);
    }
    /* The release target is the same concrete protocol used by overwrite
     * lowering. Unused slot types need no callback. */
    for (size_t j = 1; slots && j < m->types.len; j++) {
        const MirType *view = mirType(m, j);
        if (!mirIsView(view) || !view->writable || !types[j]) continue;
        MirTypeId payload = mirSlotPayload(m, view->element);
        if (!payload) continue;
        for (size_t k = 0; k < m->bodies.len; k++) {
            MirBody *fn = vecAt(&m->bodies, k);
            if (!fn->decl->completeRelease || fn->params.len != 1) continue;
            const MirType *arg = mirType(m, ((MirParam *)fn->params.data)->typeId);
            if (!arg || arg->kind != MT_REF || arg->element != payload) continue;
            if (mirAbiLayout(a, fn->decl->id)->firstParam) return "invalid slot release ABI";
            bufPrintf(out, "static inline void retire%zu(Live *s) { f%zu(&((Slot%zu *)s)->value->data.v1.f0); }\n",
                      view->element, k, view->element);
            bufPrintf(out, "static inline void drop_choice%zu(void *s) { %s *p = s; if (p->tag) f%zu(&p->data.v1.f0); }\n",
                      view->element, types[view->element], k);
            break;
        }
    }
    bool **queues = arenaAllocZero(m->arena, m->bodies.len * sizeof *queues);
    bool pending = false;
    bool *wrappers = arenaAllocZero(m->arena, (m->bodies.len + 1) * sizeof *wrappers);
    for (size_t j = 0; j < m->calls.len; j++) {
        const MirCallSite *site = vecAt(&m->calls, j);
        if (!site->deferScope) continue;
        const MirDecl *d = mirDecl(m, site->declId);
        if (!d || !d->releaseHook || d->bodyId >= m->bodies.len || d->parameterTypes.len != 1 ||
            mirAbiLayout(a, d->id)->firstParam) return "invalid deferred release";
        size_t caller = site->caller;
        size_t scopes = mirStorage(a, caller)->scopeCount;
        if (site->deferScope >= scopes) return "invalid cleanup scope";
        if (!queues[caller]) queues[caller] = arenaAllocZero(m->arena, scopes * sizeof(bool));
        queues[caller][site->deferScope] = true;
        size_t n = d->bodyId;
        if (wrappers[n]) continue;
        wrappers[n] = true;
        if (!pending) bufPuts(out, "struct Pending { struct Pending *next; void (*run)(struct Pending *); };\n");
        pending = true;
        const MirType *ref = mirType(m, *(MirTypeId *)d->parameterTypes.data);
        if (!ref || ref->kind != MT_REF || mirShape(m, ref->element) == MIR_OPAQUE) return "invalid deferred value";
        bufPrintf(out, "struct Saved%zu { struct Pending header; %s value; };\n", n, types[ref->element]);
        bufPrintf(out, "static void run%zu(struct Pending *p) { f%zu(&((struct Saved%zu *)p)->value); }\n", n, n, n);
    }
    if (threads || channels || shared) bufPutn(out, (const char *)extc_rt_thread, extc_rt_thread_len);
    /* Workers use their own stack budget. Serial recursion also needs a
     * probe, without bringing in the threading runtime. ASan can move
     * address-taken locals to a fake stack. Take the origin and each
     * probe from the same stack, in their own frames, even at -O0. */
    if (threads || recursion) bufPuts(out,
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "#define EXTC_MIR_FRAME() __builtin_frame_address(0)\n"
        "#define EXTC_MIR_STACK_TOP(local) ((uintptr_t)EXTC_MIR_FRAME())\n"
        "#else\n"
        "#define EXTC_MIR_STACK_TOP(local) ((uintptr_t)&(local))\n"
        "#endif\n"
        "static _Thread_local uintptr_t task_top;\n"
        "static _Thread_local uintptr_t stack_budget = 6u * 1024 * 1024;\n"
        "static inline uintptr_t task_stack_used(const void *frame) {\n"
        "    uintptr_t here = (uintptr_t)frame;\n"
        "    return here > task_top ? here-task_top : task_top-here;\n"
        "}\n"
        /* A frame pointer can precede the space reserved for locals. On
         * deep paths, sample a separate leaf after that reservation. The
         * halfway point only selects the probe, never the trap threshold. */
        "#ifdef EXTC_MIR_FRAME\n"
        "static __attribute__((noinline, cold)) bool task_stack_after_locals(void) {\n"
        "    return task_stack_used(EXTC_MIR_FRAME()) > stack_budget;\n"
        "}\n"
        "#endif\n"
        "static inline bool task_stack_full(const void *local) {\n"
        "    uintptr_t used = task_stack_used(local);\n"
        "#ifdef EXTC_MIR_FRAME\n"
        "    if (task_top && used > stack_budget / 2)\n"
        "        return used > stack_budget || task_stack_after_locals();\n"
        "    return false;\n"
        "#else\n"
        "    return task_top && used > stack_budget;\n"
        "#endif\n"
        "}\n");
    if (recursion) bufPuts(out,
        "#if defined(__unix__) || defined(__APPLE__)\n"
        "#include <sys/resource.h>\n"
        "#endif\n"
        "static uintptr_t entry_stack_budget(void) {\n"
        "#if defined(__unix__) || defined(__APPLE__)\n"
        "    struct rlimit limit;\n"
        "    if (!getrlimit(RLIMIT_STACK, &limit)) {\n"
        "        if (limit.rlim_cur == RLIM_INFINITY) return UINTPTR_MAX;\n"
        "        return limit.rlim_cur - (limit.rlim_cur < 262144 ? limit.rlim_cur/4 : 65536);\n"
        "    }\n"
        "#endif\n"
        "    return 768u * 1024;\n"
        "}\n");
    if (threads) mcThreadRuntime(out, console, state, &rt);
    if (parallel) mcParallelRuntime(out);
    if (channels) mcChannelRuntime(out, threads, wake);
    if (shared) mcSharedRuntime(out);
    const char *groupError = mcEmitGroups(out, m, types, a);
    if (groupError) return groupError;
    const char *frameError = mcEmitFrames(out, m, types, a, queues);
    if (frameError) return frameError;
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirStorage *storage = mirStorage(a, j);
        reuse |= mirFacts(a, j)->reusable != NULL;
        mcSignature(out, types, fn, mirAbiLayout(a, fn->decl->id), mirControl(a, j)->neverReturns,
                  mirInlineAdvice(a, j), gc->spareCall);
        const char *file = *(const char **)vecAt(&o->files, fn->id);
        const char *path = productSourcePath(m->arena, product->source.rules, file);
        const char *error = mcBody(out, m, types, fn, o, storage, a, queues[j], slots, weakTypes, threads, path);
        if (error) return error;
    }
    const char *exportError = mcCExports(out, m, types, a, console, state);
    if (exportError) return exportError;
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        if (fn != entry && !fn->decl->command) continue;
        const char *error = commandWrapper(out, m, a, types, fn, buildValues);
        if (error) return error;
    }
    if (commands) dispatchCommands(out, m, entry);
    if (entry || commands) {
        bufPuts(out, targetPlatformC);
        mcProgramEntry(out, entry, commands, console, state, &rt, gc->tier == MIR_GC_EVENT || (gc->tier == MIR_GC_SWEEP && !mcGcModel()));
    }
    return NULL;
}
