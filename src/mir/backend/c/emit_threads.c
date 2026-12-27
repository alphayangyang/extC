#include "emit_internal.h"

/* Native task storage. A successful receive attaches the result Arena to
 * its selected parent without moving the storage or its outstanding leases. */

/** @brief Emit a bounded native-thread provider for nurseries and parallel loops. */
void mcThreadRuntime(Buf *out, bool console, bool state, const MirRuntime *rt) {
    bufPuts(out, console ? "#define TASK_FLUSH() extc_cout_flush()\n" : "#define TASK_FLUSH() ((void)0)\n");
    bufPuts(out,
        "#include <setjmp.h>\n"
        "#include <stdatomic.h>\n"
        "typedef struct Task Task;\n"
        "typedef struct Nursery Nursery;\n"
        "typedef struct { Live link; Arena owned; } TaskMemory;\n"
        "struct Nursery { Nursery *parent, *outer; Task *first, *last; atomic_bool failed, stopping; };\n"
        "struct Task {\n");
    if (state) bufPuts(out, "    ExtcState *activation;\n");
    if (rt->pool) bufPuts(out, "    ExtcBufPool *pool;\n");
    if (rt->leases) bufPuts(out, "    LeaseTable *registry;\n");
    bufPuts(out,
        "    ExtcStorage *storage;\n    Task *next;\n"
        "    ExtcThread thread;\n"
        "    Nursery *owner;\n"
        "    void (*run)(Task *), (*abandon)(Task *);\n"
        "    void *out;\n"
        "    void (*release)(void *);\n"
        "    TaskMemory *memory;\n"
        "    Arena *destination;\n"
        "    bool started, joined, failed, claimed, ready;\n"
        "};\n"
        "static _Atomic unsigned pending_threads;\n"
        "static _Thread_local Nursery *active_nursery;\n"
        "static _Thread_local Task *active_task;\n"
        "static _Thread_local jmp_buf task_failure;\n"
        "\n"
        "static inline void task_release_memory(Live *link) {\n"
        "    TaskMemory *hold = (TaskMemory *)link;\n"
        "    arena_drop(&hold->owned);\n"
        "    extc_disown(hold);\n"
        "}\n"
        "static inline void task_wait(Task *t) {\n"
        "    if (t->joined) return;\n"
        "    if (t->started) {\n"
        "        extc_thread_join(&t->thread);\n"
        "        atomic_fetch_sub_explicit(&pending_threads, 1, memory_order_relaxed);\n"
        "    }\n"
        "    t->joined = true;\n"
        "}\n"
        "static inline void nursery_open(Nursery *n) {\n"
        "    n->first = n->last = NULL;\n"
        "    atomic_init(&n->failed, false);\n"
        "    atomic_init(&n->stopping, false);\n"
        "    n->parent = active_nursery;\n");
    bufPuts(out,
        "    n->outer = n->parent ? n->parent : active_task ? active_task->owner : NULL;\n"
        "    active_nursery = n;\n"
        "}\n"
        "static bool nursery_close(Nursery *n, bool cancel) {\n"
        "    if (n != active_nursery) abort();\n"
        "    if (cancel) atomic_store(&n->stopping, true);\n"
        "    Task *finished = NULL;\n"
        "    while (n->first) {\n"
        "        Task *t = n->first;\n"
        "        n->first = t->next;\n"
        "        task_wait(t);\n"
        "        t->next = finished;\n"
        "        finished = t;\n"
        "    }\n"
        "    n->first = finished;\n"
        "    active_nursery = n->parent;\n"
        "    while (n->first) {\n"
        "        Task *t = n->first;\n"
        "        n->first = t->next;\n"
        "        if (!t->started && t->abandon) t->abandon(t);\n"
        "        if (t->ready && !t->claimed && t->release) t->release(t->out);\n"
        "        if (t->memory) task_release_memory(&t->memory->link);\n"
        "        extc_disown(t);\n"
        "    }\n"
        "    n->last = NULL;\n"
        "    return !atomic_load(&n->failed);\n"
        "}\n"
        "static _Noreturn void task_abort(void) {\n"
        "    if (active_task) atomic_store(&active_task->owner->failed, true);\n"
        "    while (active_nursery) (void)nursery_close(active_nursery, true);\n"
        "    if (active_task) longjmp(task_failure, 1);\n"
        "    extc_fail();\n"
        "}\n"
        "EXTC_ARENA_OPTIONAL static inline bool task_stopping(void) {\n"
        "    Nursery *n = active_nursery ? active_nursery : active_task ? active_task->owner : NULL;\n"
        "    for (; n; n = n->outer)\n"
        "        if (atomic_load(&n->failed) || atomic_load(&n->stopping)) return true;\n"
        "    return false;\n"
        "}\n"
        "static void *task_entry(void *data) {\n"
        "    Task *t = data;\n");
    if (rt->raw) bufPuts(out, "    extc_terminal_worker = true;\n");
    if (state) bufPuts(out, "    extc_current = t->activation;\n");
    if (rt->pool) bufPuts(out, "    extc_pool = t->pool;\n");
    if (rt->leases) bufPuts(out, "    leases = t->registry;\n");
    bufPuts(out,
        "    extc_storage = t->storage;\n    active_task = t;\n"
        "    task_top = EXTC_MIR_STACK_TOP(data);\n"
        "    if (!setjmp(task_failure)) {\n"
        "        t->run(t);\n"
        "        t->ready = true;\n"
        "    } else {\n"
        "        t->failed = true;\n"
        "    }\n"
        "    TASK_FLUSH();\n");
    if (rt->raw) bufPuts(out, "    extc_terminal_restore();\n");
    bufPuts(out,
        "    active_task = NULL;\n"
        "    return NULL;\n"
        "}\n"
        "static inline void task_start(Nursery *n, Task *t, Arena *dest, const char *file, int line) {\n"
        "    t->storage = extc_storage;\n    t->owner = n;\n");
    if (state) bufPuts(out, "    t->activation = extc_current;\n");
    if (rt->pool) bufPuts(out, "    t->pool = extc_pool;\n");
    if (rt->leases) bufPuts(out, "    t->registry = leases;\n");
    bufPuts(out,
        "    if (n->last) n->last->next = t; else n->first = t;\n"
        "    n->last = t;\n"
        "    if (dest) {\n"
        "        t->memory = extc_owned(1, sizeof *t->memory, true);\n"
        "        if (!t->memory) trap_text(file, line, \"out of memory\");\n"
        "        t->destination = dest;\n"
        "    }\n"
        "    if (atomic_fetch_add_explicit(&pending_threads, 1, memory_order_relaxed) >= 256) {\n"
        "        atomic_fetch_sub_explicit(&pending_threads, 1, memory_order_relaxed);\n"
        "        trap_text(file, line, \"too many live tasks (the limit is 256)\");\n"
        "    }\n"
        "    int rc = extc_thread_start(&t->thread, task_entry, t);\n"
        "    if (rc) {\n"
        "        atomic_fetch_sub_explicit(&pending_threads, 1, memory_order_relaxed);\n"
        "        trap_text(file, line, \"could not start task\");\n"
        "    }\n"
        "    t->started = true;\n"
        "}\n");
    bufPuts(out,
        "EXTC_ARENA_OPTIONAL static inline void *task_value(Task *t, bool once, const char *file, int line) {\n"
        "    if (!t) trap_text(file, line, \"empty task handle\");\n"
        "    task_wait(t);\n"
        "    if (t->failed) task_abort();\n"
        "    if (once && t->claimed) trap_text(file, line, \"task result already received\");\n"
        "    t->claimed = true;\n"
        "    if (t->memory) {\n"
        "        link_live(&t->destination->live, &t->memory->link, task_release_memory);\n"
        "        t->memory = NULL;\n"
        "    }\n"
        "    return t->out;\n"
        "}\n");
    bufPuts(out, "#undef TASK_FLUSH\n");
}
