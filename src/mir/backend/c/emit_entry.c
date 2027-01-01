#include "emit_internal.h"
#include <stdlib.h>
#include "platform_info.h"

/* The native ABI remains private. Only this adapter handles host arguments,
 * activation storage and the platform-specific startup convention. */
#include "win_args.h"

/** @brief Only closed integer arrays have a self-contained C definition.
 * Never partition activation state, addresses, callbacks or resource hooks. */
static bool tableCandidate(MirModule *m, const MirGlobal *g) {
    const MirConstant *v = &g->initial;
    const MirType *t = mirType(m, g->typeId);
    if (mcInstanceGlobal(g) || v->kind != MC_ARRAY ||
        v->childCount < 512 || !t || t->kind != MT_ARRAY ||
        !mcIntegerType(mirType(m, t->element))) return false;
    for (size_t i = 0; i < v->childCount; ++i)
        if (v->children[i].kind != MC_BITS && v->children[i].kind != MC_ZERO) return false;
    return true;
}

/** @brief Append a self-contained unit without copying the initializer bytes.
 * Both the standalone and the combined file use the same array layout. */
void mcProgramTables(Buf *out, MirModule *m, const char **types, Vec *tables) {
    bool *declared = arenaAllocZero(m->arena, m->types.len * sizeof *declared);
    bufPuts(out, "\n#define __EXTC_UNIT_TYPES 1\n");
    size_t start = out->len;
    bufPuts(out, "#ifndef __EXTC_UNIT_TYPES\n#include <stdint.h>\n#endif\n");
    for (size_t i = 0; i < tables->len; ++i) {
        size_t j = *(size_t *)vecAt(tables, i);
        const MirGlobal *g = vecAt(&m->globals, j);
        if (!declared[g->typeId]) {
            bufPuts(out, "#ifndef __EXTC_UNIT_TYPES\n");
            mcArrayLayout(out, g->typeId, mirType(m, g->typeId), types);
            bufPuts(out, "#endif\n");
            declared[g->typeId] = true;
        }
        bufPrintf(out, "const %s g%zu __attribute__((visibility(\"hidden\"))) = ", types[g->typeId], j);
        mcStaticData(out, m, types, g->typeId, &g->initial);
        bufPuts(out, ";\n");
    }
    bufPrintf(out, "/* extc-tables-v1 %zu */\n", out->len - start);
}

/** @brief Emit per-invocation data and determine whether startup needs state. */
const char *mcProgramData(Buf *out, MirModule *m, const char **types, bool program, bool *state, Vec *tables) {
    for (size_t j = 0; j < m->globals.len; j++) {
        const MirGlobal *g = vecAt(&m->globals, j);
        const char *type = types[g->typeId];
        if (!type) return "unsupported static type";
        if (program && mcInstanceGlobal(g)) { *state = true; continue; }
        if (g->buildSlot) continue;
        if (tables && tableCandidate(m, g)) {
            *(size_t *)vecPush(tables) = j;
            bufPrintf(out, "extern const %s g%zu __attribute__((visibility(\"hidden\")));\n", type, j);
            continue;
        }
        bufPrintf(out, "EXTC_MIR_LOCAL %s%s g%zu = ", mcInstanceGlobal(g) ? "" : "const ", type, j);
        mcStaticData(out, m, types, g->typeId, &g->initial);
        bufPuts(out, ";\n");
    }
    if (!*state) return NULL;
    bufPuts(out, "typedef struct {\n");
    for (size_t j = 0; j < m->globals.len; ++j) {
        const MirGlobal *g = vecAt(&m->globals, j);
        if (mcInstanceGlobal(g)) bufPrintf(out, "    %s slot%zu;\n", types[g->typeId], j);
    }
    bufPrintf(out, "} ExtcState;\nstatic %sExtcState *extc_current;\n", m->freestanding ? "" : "_Thread_local ");
    bufPuts(out,
                 "static void extc_initialize(ExtcState *s) {\n    (void)s;\n");
    for (size_t j = 0; j < m->globals.len; ++j) {
        const MirGlobal *g = vecAt(&m->globals, j);
        if (!mcInstanceGlobal(g) || g->initial.kind == MC_ZERO) continue;
        bufPrintf(out, "    static const %s seed%zu = ", types[g->typeId], j);
        mcStaticData(out, m, types, g->typeId, &g->initial);
        bufPrintf(out, ";\n    s->slot%zu = seed%zu;\n", j, j);
    }
    bufPuts(out, "}\n");
    for (size_t j = 0; j < m->globals.len; ++j)
        if (mcInstanceGlobal(vecAt(&m->globals, j)))
            bufPrintf(out, "#define g%zu (extc_current->slot%zu)\n", j, j);
    return NULL;
}

/** @brief Generate the host entry adapter for the program. */
void mcProgramEntry(Buf *out, MirBody *entry, bool commands, bool console, bool state, const MirRuntime *rt, bool sharedGc) {
    bufPuts(out,
        "#ifndef EXTC_ENTRY_TYPES\n#define EXTC_ENTRY_TYPES\n"
        "typedef struct ExtcRuntime { void *activation; } ExtcRuntime;\n"
        "typedef struct ExtcArgs { int argc; const char *const *argv; } ExtcArgs;\n#endif\n"
        "static int32_t extc_invoke(jmp_buf *target, ExtcArgs args) {\n"
        "    if (setjmp(*target)) return 1;\n");
    if (commands) bufPuts(out, "    return dispatch(args.argc, args.argv);\n");
    else bufPrintf(out, "    return command%zu(args.argc, args.argv, 0);\n", entry->id);
    bufPuts(out, "}\n"
        "int32_t extc_program_main(ExtcRuntime *runtime, ExtcArgs args) {\n"
        "    if (!runtime || runtime->activation || args.argc < 0 || (args.argc && !args.argv)) return EXIT_FAILURE;\n"
        "    for (int i = 0; i < args.argc; ++i) if (!args.argv[i]) return EXIT_FAILURE;\n");
    if (state) bufPuts(out,
        "    ExtcState *previous = extc_current;\n"
        "    runtime->activation = extc_rt_calloc(1, sizeof(ExtcState));\n"
        "    if (!runtime->activation) return EXIT_FAILURE;\n"
        "    extc_current = runtime->activation;\n    extc_initialize(extc_current);\n");
    else bufPuts(out, "    runtime->activation = runtime;\n");
    if (rt->pool) bufPuts(out,
        "    ExtcBufPool instance = {0}, *outer = extc_pool;\n"
        "    extc_pool = &instance;\n");
    if (rt->leases) bufPuts(out,
        "    LeaseTable registry = {.lock = ATOMIC_FLAG_INIT}, *outer_leases = leases;\n"
        "    leases = &registry;\n");
    /* Keep mutable cleanup records in the caller of setjmp. */
    if (rt->owned) bufPuts(out,
        "    ExtcStorage storage = {.guard = ATOMIC_FLAG_INIT}, *saved_storage = extc_storage;\n"
        "    extc_storage = &storage;\n");
    if (rt->joint) {
        bufPuts(out, "    JHeap heap = {0}, *outer_heap = j_current; j_current = &heap; JFrame *prior = j_stack; j_stack = NULL;\n");
        if (!rt->isolated && (rt->threads || rt->events)) bufPuts(out, "    atomic_flag_clear(&heap.guard); atomic_init(&heap.parallel, 0);\n");
    }
    if (rt->threads) bufPuts(out,
        "    Task *saved_task = active_task; active_task = NULL;\n"
        "    Nursery *saved_group = active_nursery; active_nursery = NULL;\n");
    if (rt->stackProbe) bufPuts(out,
        "    uintptr_t old_top = task_top, old_budget = stack_budget;\n"
        "    task_top = EXTC_MIR_STACK_TOP(args); stack_budget = entry_stack_budget();\n");
    if (rt->frames) bufPuts(out, "    int64_t saved_frames = extc_active_frames; extc_active_frames = 0;\n");
    if (rt->raw) bufPuts(out, "    ExtcTerminal *saved_terminal = extc_terminal; extc_terminal = NULL;\n");
    if (sharedGc) bufPuts(out, "    gc_start();\n");
    bufPuts(out,
        "    jmp_buf target, *saved_boundary = extc_boundary;\n"
        "    extc_boundary = &target;\n"
        "    int32_t rc = extc_invoke(&target, args);\n"
        "    extc_boundary = saved_boundary;\n");
    if (console) bufPuts(out, "    extc_cout_flush();\n");
    if (rt->raw) bufPuts(out, "    extc_terminal_restore(); extc_terminal = saved_terminal;\n");
    if (rt->frames) bufPuts(out, "    extc_active_frames = saved_frames;\n");
    if (rt->threads) bufPuts(out, "    active_task = saved_task; active_nursery = saved_group;\n");
    if (rt->joint) bufPuts(out, "    j_stack = prior; j_current = outer_heap;\n");
    if (rt->owned) bufPuts(out, "    extc_discard(&storage); extc_storage = saved_storage;\n");
    if (rt->stackProbe) bufPuts(out, "    task_top = old_top; stack_budget = old_budget;\n");
    if (sharedGc) bufPuts(out, "    gc_shutdown();\n");
    if (rt->leases) bufPuts(out, "    leases = outer_leases;\n    lease_destroy(&registry);\n");
    if (rt->pool) bufPuts(out, "    extc_pool = outer;\n    extc_pool_destroy(&instance);\n");
    if (state) bufPuts(out, "    extc_current = previous;\n    extc_rt_free(runtime->activation);\n");
    bufPuts(out,
        "    runtime->activation = NULL;\n    return rc;\n}\n"
        "#ifndef EXTC_NO_MAIN\n"
        "static int extc_start(int argc, char **argv) {\n"
        "    ExtcRuntime runtime = {0};\n");
    if (console) bufPuts(out, "    atexit(extc_cout_flush);\n");
    bufPuts(out,
        "    return extc_program_main(&runtime, (ExtcArgs){argc, (const char *const *)argv});\n}\n"
        "#ifdef _WIN32\n#define WIN32_LEAN_AND_MEAN\n#define NOMINMAX\n"
        "#include <windows.h>\n#include <shellapi.h>\n"
        EXTC_TEXT(EXTC_WINDOWS_MAIN(extc_start)) "\n"
        "#else\nint main(int argc, char **argv) { return extc_start(argc, argv); }\n#endif\n#endif\n");
}
