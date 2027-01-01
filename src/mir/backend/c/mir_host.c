#include "emit_internal.h"

/** @brief Render the trap classes propagated by control analysis. */
static void trapReasons(Buf *b, unsigned reasons) {
    static const char *const names[] = {"explicit", "bounds", "arithmetic", "access",
                                        "allocation", "contract", "unknown"};
    for (size_t bit = 0; bit < sizeof names / sizeof names[0]; ++bit)
        if (reasons & (1u << bit)) bufPrintf(b, " %s", names[bit]);
}

/** @brief Attribute an unavailable service to its requesting procedure. */
static const char *required(MirModule *m, const MirBody *fn, int line, const char *what) {
    return arenaPrintf(m->arena, "%s:%d: --freestanding requires %s", fn->decl->name, line, what);
}

/** @brief Describe an existing placement decision without replaying analysis. */
const char *mirCAllocationRoute(const MirReclamation *gc, const MirInst *i) {
    static const char *const routes[MIR_ROUTE_COUNT] = {
        [MIR_ROUTE_SCOPE] = "scope", [MIR_ROUTE_REUSE] = "reuse", [MIR_ROUTE_WEAK] = "weak",
        [MIR_ROUTE_CLEANUP] = "cleanup", [MIR_ROUTE_SYNC] = "sync", [MIR_ROUTE_TRACE] = "trace",
        [MIR_ROUTE_ANCHORED] = "anchored"
    };
    const char *route = gc->routes ? routes[gc->routes[i->uid]] : NULL;
    MirGcOp op = gc->ops ? gc->ops[i->uid] : MIR_GC_SKIP;
    if (!route) {
        if (gc->privateSlots && gc->privateSlots[i->uid]) route = "reuse";
        else if (mcLexicalGraph(gc, op, i->uid)) route = "scope";
        else if (op == MIR_GC_NEW || op == MIR_GC_ARRAY)
            route = gc->tier == MIR_GC_EVENT ? "event" : "closed";
        else if (i->data.upgrade) route = "weak";
        else route = i->data.reuse ? "reuse" : "scope";
    }
    return route;
}

/** @brief Print the same storage route and operands the semantic worker reads. */
static void describeSite(Buf *out, const MirReclamation *gc, const MirStorage *storage,
                         const MirInst *i) {
    bufPrintf(out, " id=%zu route=%s", i->uid, mirCAllocationRoute(gc, i));
    if (storage && !storage->blocked && storage->operands) {
        MirArenaOperands row = storage->operands[i->uid];
        for (size_t k = 0; k < row.count; ++k) {
            if (row.args[k].ownerSlot) bufPrintf(out, " owner=%zu", row.args[k].ownerSlot);
            else bufPrintf(out, " scope=S%zu", row.args[k].scope);
        }
    }
    bufPutc(out, '\n');
}

/** @brief Only the prelude search helper has an embedded freestanding implementation. */
static bool bareSearch(const MirBoundary *c) {
    return c && !c->body && !c->exported && c->library && !strcmp(c->library, "extc-mem") &&
           c->symbol && !strcmp(c->symbol, "extc_preludeFind");
}

/** @brief Check the selected target and optionally report its dependencies. */
const char *mcHostPlan(MirModule *m, MirAnalyses *a, MirOrigins *origins, Buf *report,
                       const MirRuntime *rt, MirBody *entry, bool commands, bool arena,
                       bool weak, bool sync, bool console) {
    bool bare = m->freestanding;
    const MirReclamation *gc = mirReclamation(a);
    bool closed = gc->tier == MIR_GC_EVENT || gc->tier == MIR_GC_SWEEP;
    bool state = false, args = false, indirect = false;
    unsigned traps = 0;
    for (size_t i = 0; i < m->globals.len; ++i)
        state |= mcInstanceGlobal(vecAt(&m->globals, i));
    if (bare && m->prologues.len) return "--freestanding cannot verify a file-level C preamble";
    if (bare && commands) return "--freestanding requires a single main or C exports, not command dispatch";
    if (report) bufPrintf(report, "host %s\nentry %s\n", bare ? "freestanding" : "hosted",
                          commands ? "commands" : entry ? (bare ? "extc_start" : "process") : "library");
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirControl *control = mirControl(a, j);
        if (fn == entry || fn->decl->command) args |= fn->params.len != 0;
        if (bare && fn == entry && fn->params.len)
            return required(m, fn, fn->declarationLine, "a parameterless main (no process argv)");
        if (bare && !fn->decl->unchecked && mirInlineAdvice(a, j)->recursive)
            return required(m, fn, fn->declarationLine, "a checked stack budget for recursion");
        traps |= control->mayTrap;
        if (report) {
            bufPrintf(report, "function %s:%d", fn->decl->name, fn->declarationLine);
            if (fn->decl->boundary && fn->decl->boundary->exported) bufPuts(report, " export");
            if (control->outputMask) bufPuts(report, " output");
            if (control->mayTrap) {
                bufPuts(report, " may-trap");
                trapReasons(report, control->mayTrap);
            }
            bufPutc(report, '\n');
        }
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            if (!control->blocks[k].reached) continue;
            MirBlock *block = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < block->code.len; ++n) {
                const MirInst *inst = *(MirInst **)vecAt(&block->code, n);
                if (inst->opcode == MIR_CALL) {
                    const MirCallSite *site = mirCallSite(m, inst);
                    if (report && rt->joint && site->partition)
                        bufPrintf(report, "task-heap %s:%d shared reason=partition\n",
                                  fn->decl->name, mirLine(origins, inst->uid));
                    if (report && rt->joint && site->group && !site->partition &&
                        mirGroup(fn, site->group) == MIR_GROUP_NURSERY) {
                        const MirJointGroup *g = &gc->jointGroups[j][site->group];
                        bufPrintf(report, "task-heap %s:%d group=S%zu %s", fn->decl->name,
                                  mirLine(origins, inst->uid), site->group, g->reason ? "shared" : "isolated");
                        if (g->reason) bufPrintf(report, " reason=%s at=L%d", g->reason, mirLine(origins, g->uid));
                        if (g->argument) bufPrintf(report, " argument=%zu", g->argument);
                        bufPutc(report, '\n');
                    }
                    if (bare && site->output)
                        return required(m, fn, mirLine(origins, inst->uid), "a console provider for output");
                    indirect |= site->kind == MIR_CALL_INDIRECT;
                    if (report && site->declId < m->declarations.len) {
                        const MirDecl *callee = mirDecl(m, site->declId);
                        bufPrintf(report, "%s %s:%d -> %s\n", site->deferScope ? "defer" : "call",
                                  fn->decl->name, mirLine(origins, inst->uid), callee->name);
                    }
                    if (report && site->kind == MIR_CALL_INDIRECT)
                        bufPrintf(report, "callback %s:%d\n", fn->decl->name, mirLine(origins, inst->uid));
                }
                if (report && inst->opcode == MIR_ALLOC) {
                    bufPrintf(report, "allocation %s:%d", fn->decl->name, mirLine(origins, inst->uid));
                    describeSite(report, gc, mirStorage(a, j), inst);
                }
                if (inst == control->blocks[k].stop) break;
            }
        }
    }
    for (size_t j = 0; j < m->declarations.len; ++j) {
        const MirBoundary *c = mirDecl(m, j)->boundary;
        if (!c || c->exported) continue;
        const char *label = c->library ? c->library : "inline";
        const char *name = c->symbol ? c->symbol : "?";
        if (report) bufPrintf(report, "import %s %s%s\n", label, name, c->body ? " inline-c" : "");
        if (bareSearch(c)) continue;
        if (bare && (c->body ? !c->machineLeaf : strcmp(label, "platform")))
            return arenaPrintf(m->arena, "--freestanding: %s:%d: missing host provider for %s/%s",
                               c->sourceFile ? c->sourceFile : "<input>", c->line, label, name);
    }
    if (bare && (rt->threads || sync)) return "--freestanding requires a thread or synchronization provider";
    if (bare && rt->leases) return "--freestanding requires an external storage lease provider";
    if (bare && rt->frames) return "--freestanding requires a coroutine provider";
    if (bare && closed) return "--freestanding requires a collector without hosted clock and page services";
    if (!report) return NULL;

    if (m->prologues.len) bufPuts(report, "opaque file-scope-c\n");
    bool instance = entry || commands;
    bool heap = rt->owned || rt->pool || rt->plate || rt->leases || rt->raw || (instance && state && !bare);
    bufPrintf(report, "state %s\narguments %s\n", !state ? "none" : !instance ? "static" :
              bare ? "activation" : "instance", args ? "argv" : "none");
    bufPrintf(report, "storage %s\narena %s\ngc %s\n", heap ? (bare ? "provider" : "host") : "none",
              arena ? "yes" : "none", rt->joint ? "joint" : !closed ? "none" :
              gc->tier == MIR_GC_EVENT ? "event" : "closed");
    bool canFail = traps || heap || rt->stackProbe || (bare && entry && state);
    bufPrintf(report, "failure %s\nrecovery %s\nstack-probe %s\n", canFail ?
              (bare ? "stop" : "host") : "none", instance && !bare ? "setjmp" : "none",
              rt->stackProbe || rt->threads ? "yes" : "none");
    bufPrintf(report, "console %s\nthreads %s\nweak %s\npages %s\nclock %s\nindirect %s\n",
              console ? "yes" : "none", rt->threads || sync ? "yes" : "none", weak ? "yes" : "none",
              closed || rt->plate || rt->pool ? "yes" : "none",
              closed || rt->clock ? "yes" : "none", indirect ? "yes" : "none");
    bufPrintf(report, "leases %s\nframes %s\nevents %s\nterminal %s\n", rt->leases ? "yes" : "none",
              rt->frames ? "yes" : "none", rt->events || rt->wait ? "yes" : "none", rt->raw ? "yes" : "none");
    return NULL;
}

/** @brief Supply compiler-only headers and a terminal target failure hook. */
void mcBarePreamble(Buf *out, MirModule *m) {
    bufPuts(out, "#define EXTC_FREESTANDING 1\n"
                 "#include <stdint.h>\n#include <stdbool.h>\n#include <stddef.h>\n"
                 "#if !defined(__GNUC__) && !defined(__clang__)\n"
                 "#error freestanding extC needs GCC or Clang builtins\n#endif\n"
                 "#define memcpy __builtin_memcpy\n#define memmove __builtin_memmove\n"
                 "#define memcmp __builtin_memcmp\n#define memset __builtin_memset\n"
                 "#ifdef EXTC_HOST_TRAP\n"
                 "extern _Noreturn void extc_host_trap(const char *, int, const uint8_t *, size_t);\n"
                 "#else\n"
                 "static inline _Noreturn void extc_host_trap(const char *file, int line, const uint8_t *msg, size_t len) {\n"
                 "    (void)file; (void)line; (void)msg; (void)len; __builtin_trap();\n}\n#endif\n"
                 "static inline _Noreturn void trap_text(const char *file, int line, const char *msg) {\n"
                 "    size_t n = 0; while (msg[n]) ++n;\n"
                 "    extc_host_trap(file, line, (const uint8_t *)msg, n);\n}\n");
    /* No libc or out-of-line helper required for a prelude byte search. */
    for (size_t j = 0; j < m->declarations.len; ++j) {
        const MirBoundary *c = mirDecl(m, j)->boundary;
        if (!bareSearch(c)) continue;
        bufPuts(out, "static inline int64_t extc_memFind(const uint8_t *h, int64_t m, const uint8_t *p, int64_t n) {\n"
                     "    if (!n) return 0;\n"
                     "    for (int64_t i = 0; i <= m - n; ++i) {\n"
                     "        int64_t k = 0; while (k < n && h[i+k] == p[k]) ++k;\n"
                     "        if (k == n) return i;\n"
                     "    }\n"
                     "    return -1;\n}\n");
        break;
    }
}

/** @brief Set up a serial invocation and release all its owned storage on exit. */
void mcBareEntry(Buf *out, MirBody *entry, bool state, const MirRuntime *rt) {
    bufPuts(out, "int32_t extc_start(void) {\n");
    /* Global arrays must not consume the target stack. Keep the serial
     * activation reserved through cleanup, including host callbacks. */
    if (state) bufPuts(out,
        "    static ExtcState data;\n"
        "    if (extc_current) trap_text(\"<extc_start>\", 1, \"reentrant extc_start\");\n"
        "    extc_current = &data;\n"
        "    memset(&data, 0, sizeof data);\n"
        "    extc_initialize(&data);\n");
    if (rt->owned) bufPuts(out,
        "    ExtcStorage storage = {.guard = ATOMIC_FLAG_INIT}, *outer = extc_storage;\n"
        "    extc_storage = &storage;\n");
    if (rt->joint) bufPuts(out,
        "    JHeap heap = {0}, *outer_heap = j_current; j_current = &heap;\n"
        "    JFrame *outer_stack = j_stack; j_stack = NULL;\n");
    bufPrintf(out, "    int32_t result = command%zu(0, NULL, 0);\n", entry->id);
    if (rt->joint) bufPuts(out, "    j_stack = outer_stack; j_current = outer_heap;\n");
    if (rt->owned) bufPuts(out, "    extc_discard(&storage); extc_storage = outer;\n");
    if (state) bufPuts(out, "    extc_current = NULL;\n");
    bufPuts(out, "    return result;\n}\n");
}
