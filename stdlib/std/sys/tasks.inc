/* Trusted native executor. The host chooses fragments at compile time.
 * State, tracing and resource hooks are absent when not required. */
PART(console, "#define TASK_FLUSH() extc_cout_flush()\n")
PART(!console, "#define TASK_FLUSH() ((void)0)\n")
PART(always,
    "#include <setjmp.h>\n"
    "#include <stdatomic.h>\n"
    "typedef struct Task Task;\n"
    "typedef struct Nursery Nursery;\n"
    "typedef struct { Live link; Arena owned; } TaskMemory;\n"
    "struct Nursery { Nursery *parent, *outer; Task *first, *last; atomic_bool failed, stopping; };\n"
    "struct Task {\n")
PART(polling, "    atomic_bool stopped;\n")
PART(isolated, "    JHeap heap; Arena roots; size_t result_type;\n")
PART(sharedHeap, "    JHeap *heap;\n")
PART(results, "    JHold *result;\n")
PART(state, "    ExtcState *activation;\n")
PART(pool, "    ExtcBufPool *pool;\n")
PART(leases, "    LeaseTable *registry;\n")
PART(always,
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
    "    if (t->started) {\n")
DRIVER("        ", "_join(&t->thread);\n")
PART(always,
    "        atomic_fetch_sub_explicit(&pending_threads, 1, memory_order_relaxed);\n"
    "    }\n"
    "    t->joined = true;\n")
PART(isolated,
    "    if (t->ready) {\n"
    "        j_adopt(&t->heap);\n"
    "        if (t->result_type) j_watch(&t->roots, t->out, 1, 0, t->result_type, false);\n"
    "    }\n")
PART(sharedHeap,
    "    if (t->ready) {\n")
PART(mixed, "        if (t->heap != j_heap()) j_adopt(t->heap);\n")
PART(results, "        if (t->result) j_result_hold(t->result, t->out);\n")
PART(mixed, "        if (t->heap == j_heap()) j_parallel_end();\n")
PART(sharedHeap && !mixed, "        j_parallel_end();\n")
PART(sharedHeap, "    }\n")
PART(always,
    "}\n"
    "static inline void nursery_open(Nursery *n) {\n"
    "    n->first = n->last = NULL;\n")
PART(isolated || mixed, "    j_receipt();\n")
PART(always,
    "    atomic_init(&n->failed, false);\n"
    "    atomic_init(&n->stopping, false);\n"
    "    n->parent = active_nursery;\n")
PART(always,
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
    "        if (t->ready && !t->claimed && t->release) t->release(t->out);\n")
PART(isolated, "        if (t->memory && !t->failed) task_release_memory(&t->memory->link);\n")
PART(mixed, "        if (t->memory && (!t->failed || t->heap == j_heap())) task_release_memory(&t->memory->link);\n")
PART(!isolated && !mixed, "        if (t->memory) task_release_memory(&t->memory->link);\n")
/* Never resume tracing across a failed or unstarted worker's abandoned
 * captures. Keep its reservation until cleanup has consumed them. */
PART(results, "        if (t->ready && t->result) j_result_drop(t->result);\n")
PART(mixed, "        if (!t->ready && t->heap == j_heap()) j_parallel_end();\n")
PART(sharedHeap && !mixed, "        if (!t->ready) j_parallel_end();\n")
PART(isolated, "        j_leave(&t->roots);\n")
PART(always,
    "        extc_disown(t);\n"
    "    }\n"
    "    n->last = NULL;\n")
PART(always,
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
    "    Task *t = data;\n")
PART(isolated, "    j_current = &t->heap;\n")
PART(sharedHeap, "    j_current = t->heap;\n")
PART(raw, "    extc_terminal_worker = true;\n")
PART(state, "    extc_current = t->activation;\n")
PART(pool, "    extc_pool = t->pool;\n")
PART(leases, "    leases = t->registry;\n")
PART(always,
    "    extc_storage = t->storage;\n    active_task = t;\n"
    "    task_top = EXTC_MIR_STACK_TOP(data);\n"
    "#ifdef EXTC_CUSTOM_THREAD_STACK\n"
    "    size_t available = t->thread.stack_size - t->thread.stack_size / 4;\n"
    "    if (available < stack_budget) stack_budget = available;\n"
    "#endif\n"
    "    if (!setjmp(task_failure)) {\n"
    "        t->run(t);\n"
    "        t->ready = true;\n"
    "    } else {\n"
    "        t->failed = true;\n"
    "    }\n"
    "    TASK_FLUSH();\n")
PART(raw, "    extc_terminal_restore();\n")
PART(always,
    "    active_task = NULL;\n")
PART(polling, "    atomic_store_explicit(&t->stopped, true, memory_order_release);\n")
PART(always,
    "    return NULL;\n"
    "}\n"
    "static inline void task_start(Nursery *n, Task *t, Arena *dest, const char *file, int line) {\n"
    "    t->storage = extc_storage;\n    t->owner = n;\n")
PART(sharedHeap && !mixed, "    t->heap = j_heap();\n    j_parallel_begin();\n")
PART(mixed,
    "    if (!t->heap) {\n"
    "        t->heap = j_heap();\n"
    "        j_parallel_begin();\n"
    "    }\n")
PART(state, "    t->activation = extc_current;\n")
PART(pool, "    t->pool = extc_pool;\n")
PART(leases, "    t->registry = leases;\n")
PART(always,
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
    "    }\n")
PART(polling, "    atomic_init(&t->stopped, false);\n")
DRIVER("    int rc = ", "_start(&t->thread, task_entry, t);\n")
PART(always,
    "    if (rc) {\n"
    "        atomic_fetch_sub_explicit(&pending_threads, 1, memory_order_relaxed);\n"
    "        trap_text(file, line, \"could not start task\");\n"
    "    }\n"
    "    t->started = true;\n"
    "}\n")
PART(always,
    "EXTC_ARENA_OPTIONAL static inline void *task_value(Task *t, bool once, const char *file, int line) {\n"
    "    if (!t) trap_text(file, line, \"empty task handle\");\n")
PART(isolated || mixed, "    j_receipt();\n")
PART(always,
    "    task_wait(t);\n"
    "    if (t->failed) task_abort();\n"
    "    if (once && t->claimed) trap_text(file, line, \"task result already received\");\n"
    "    t->claimed = true;\n"
    "    if (t->memory) {\n"
    "        link_live(&t->destination->live, &t->memory->link, task_release_memory);\n"
    "        t->memory = NULL;\n"
    "    }\n"
    "    return t->out;\n"
    "}\n")
PART(polling,
    "static inline bool task_poll(Task *t, const char *file, int line) {\n"
    "    if (!t) trap_text(file, line, \"empty task handle\");\n"
    "    if (!t->joined && !atomic_load_explicit(&t->stopped, memory_order_acquire)) return false;\n")
PART(polling && (isolated || mixed), "    j_receipt();\n")
PART(polling,
    "    task_wait(t);\n"
    "    if (t->failed) task_abort();\n"
    "    return true;\n"
    "}\n")
PART(always, "#undef TASK_FLUSH\n")
