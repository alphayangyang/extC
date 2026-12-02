/**
 * @file threads.c
 * @brief The task runtime behind nursery { }, spawn f(..) and task<T>::join.
 *
 * A task is one thread plus one arena plus one return buffer, and that is the whole design: the
 * checker has already proved that nothing mutable is shared, so the runtime never has to
 * synchronize data -- it only has to decide where memory lives. Three pieces do that:
 *
 *  - spawn moves the arguments into a malloc block the new thread adopts, so the caller's stack
 *    is never read by another thread, and the task's own allocation goes into its arena.
 *  - join hands the task's block chain to the caller's arena in O(1) (the two chains meet at
 *    their tails), so a value the task allocated keeps living exactly as long as the caller's
 *    frame -- one release frees it, and no per-object reference count takes part.
 *  - A trap does not end the process. The shared trap path calls extc_die; the hook installed
 *    here turns that into a longjmp back to the task's landing pad, and the nursery reports the
 *    failure by exiting once every task has been joined. Whoever trapped printed the message, so
 *    exactly one report reaches the user.
 *
 * Everything the checker can decide -- a mutable borrow crossing a thread, a module variable, a
 * task handle outliving its nursery -- is a compile error, not a runtime check. What is left for
 * the runtime to enforce is the resource bound (too many live tasks) and the trap.
 */

#include "threads.h"


/**
 * @brief Append the task runtime to the unit.
 *
 * The text names extc_arena, extc_die and extc_cout_flush, so the primitives it depends on are
 * kept by the mention count even when no other part of the program names them.
 *
 * @param a        Allocator for the text.
 * @param out      The unit text (the preamble: ahead of every body).
 * @param needCout   Whether a task flushes the buffered console output before its thread ends.
 * @param stackFloor Whether the unit recurses: a task then records where its own stack ends, so
 *                   the probe emitted in a recursive function can tell when that stack is about
 *                   to run out.
 */
void threadEmitRuntime(Arena *a, Buf *out, int needCout, int stackFloor) {
    (void)a;
    bufPuts(out,
        "/* ---- tasks: nursery { } and spawn f(..) [thread] ----\n"
        " *\n"
        " * A task is a thread, an arena and a return buffer. The parent never looks inside the\n"
        " * arena while the task runs: spawn moved the arguments into a block the task adopts,\n"
        " * and join hands the arena's block chain to the parent's arena, so a value the task\n"
        " * allocated keeps living where the parent can read it, and one release of the parent\n"
        " * frame frees it. No per-object reference count takes part.\n"
        " *\n"
        " * A trap in a task must not end the process: the shared trap path calls extc_die and\n"
        " * prints first, and the hook installed here turns that call into a longjmp back to the\n"
        " * task's landing pad. The nursery remembers the failure and exits once every task has\n"
        " * been joined, so the report reaches the user exactly once.\n"
        " */\n"
        "#include <pthread.h>\n"
        "#include <setjmp.h>\n"
        "\n"
        "#ifndef EXTC_THR_MAX\n"
        "#define EXTC_THR_MAX 256\n"
        "#endif\n"
        "#ifndef EXTC_THR_STACK\n"
        "#define EXTC_THR_STACK (512 * 1024)\n"
        "#endif\n"
        "\n"
        "/* The per-thread tables a task may have filled (places, `dyn` slots, coroutine frames)\n"
        " * live in the thread-local state of the runtime that owns them, and are emitted only when\n"
        " * the program uses that runtime. Declared weak so this text compiles without them; a\n"
        " * missing definition reads as a null pointer, which is exactly 'that runtime is not\n"
        " * here'. */\n"
        "#if defined(__GNUC__)\n"
        "extern void extc_place_threadFree(void) __attribute__((weak));\n"
        "extern void extc_dyn_threadFree(void) __attribute__((weak));\n"
        "extern void extc_task_threadFree(void) __attribute__((weak));\n"
        "#endif\n"
        "\n");
    bufPuts(out,
        "typedef struct ExtcThread {\n"
        "    pthread_t th;\n"
        "    void *(*fn)(void *);\n"
        "    void *arg;             /* the argument block spawn allocated; the task owns it */\n"
        "    void *ret;             /* return buffer, retsz bytes, or NULL when the task returns nothing */\n"
        "    int64_t retsz;\n"
        "    int started;           /* 0 when pthread_create failed and the body ran inline */\n"
        "    int inlined;           /* the body ran on its caller's thread: do not free that thread's tables */\n"
        "    int joined;\n"
        "    int trapped;\n"
        "    jmp_buf jb;            /* the landing pad of a trap inside the task */\n"
        "    extc_arena arena;      /* the memory the task allocates escapes through join */\n"
        "} ExtcThread;\n"
        "\n"
        "/* One nursery per nursery block: the tasks started in it, in spawn order, so the\n"
        " * implicit join at the end of the block runs in the order they were started. */\n"
        "typedef struct ExtcNursery {\n"
        "    ExtcThread **tasks;\n"
        "    int64_t n, cap;\n"
        "    int64_t trapped;\n"
        "} ExtcNursery;\n"
        "\n"
        "static _Thread_local ExtcThread *extc_thrSelf = NULL;\n"
        "static int64_t extc_thrLive = 0;\n"
        "\n"
        "/* The trap hook: extc_die calls it once and it leaves the thread with a longjmp. */\n"
        "static void extc_thrDieTask(void) { longjmp(extc_thrSelf->jb, 1); }\n"
        "\n"
        "/* Hand every block of src to dst in O(1): the two chains meet at their tails, so nothing\n"
        " * happens per allocation -- which is what makes a task's memory as cheap as the caller's\n"
        " * own. The spare block is adopted when dst has none: it is a block already paid for, and\n"
        " * releasing an arena keeps one block back by design. A chain that is empty still donates\n"
        " * its spare, so the task's last block is not dropped on the floor. */\n"
        "static void extc_thrArenaMerge(extc_arena *dst, extc_arena *src) {\n"
        "    if (!src->top) {\n"
        "        if (src->spare) { if (!dst->spare) dst->spare = src->spare; else free(src->spare); src->spare = NULL; }\n"
        "        return;\n"
        "    }\n"
        "    extc_ablock *tail = src->top;\n"
        "    while (tail->prev) tail = tail->prev;\n"
        "    tail->prev = dst->top;\n"
        "    dst->top = src->top;\n"
        "    src->top = NULL;\n"
        "    if (src->spare) { if (!dst->spare) dst->spare = src->spare; else free(src->spare); src->spare = NULL; }\n"
        "}\n"
        "\n");
    bufPuts(out,
        "/* The thread entry: owns the arena, installs the trap hook, and turns a trap back into\n"
        " * data instead of letting it kill the process. The hook and the TLS pointer are put back\n"
        " * on the way out, so an inline task (a thread that could not be started) leaves its\n"
        " * caller's state exactly as it found it. */\n"
        "static void *extc_thrMain(void *p) {\n"
        "    ExtcThread *t = (ExtcThread *)p;\n"
        "    ExtcThread *savedSelf = extc_thrSelf;\n"
        "    void (*savedDie)(void) = extc_thrDie;\n"
        "    extc_thrSelf = t;\n"
        "    extc_arena_init(&t->arena);\n");
    if (stackFloor)
        bufPuts(out,
        "    /* A task runs on the stack this program asked pthread for, but the static TLS block sits\n"
        "     * at the top of that same stack, so the usable end has to be asked for rather than\n"
        "     * computed from the size: see extc_stack_floor_here. An inline task borrowed its\n"
        "     * caller's stack, and the caller's floor stays in place for it. */\n"
        "    if (!t->inlined) extc_stack_floor_here();\n");
    bufPuts(out,
        "    if (setjmp(t->jb) == 0) {\n"
        "        extc_thrDie = extc_thrDieTask;\n"
        "        t->fn(t->arg);\n"
        "    } else {\n"
        "        t->trapped = 1;\n"
        "    }\n"
        "    extc_thrDie = savedDie;\n"
        "    extc_thrSelf = savedSelf;\n"
        "    /* A thread that really was a thread gives back the tables it filled. An inline task\n"
        "     * must not: those tables belong to the thread it borrowed. */\n"
        "    if (!t->inlined) {\n"
        "        if (extc_place_threadFree) extc_place_threadFree();\n"
        "        if (extc_dyn_threadFree) extc_dyn_threadFree();\n"
        "        if (extc_task_threadFree) extc_task_threadFree();\n"
        "    }\n");
    if (needCout)
        bufPuts(out,
        "    /* A task's share of the buffered console output goes out before its thread ends:\n"
        "     * the buffer is thread-local, so nobody else would ever flush it. */\n"
        "    extc_cout_flush();\n");
    bufPuts(out,
        "    return NULL;\n"
        "}\n"
        "\n"
        "/* Start a task. The live-task bound keeps a runaway loop from turning into an out-of-threads\n"
        " * failure somewhere inside pthread: the count is taken before the thread exists, so the\n"
        " * message names the rule the program broke. A thread that cannot be started is not an\n"
        " * error: the body runs in the caller's turn, which keeps the program correct on a machine\n"
        " * that is out of threads (the pool of par makes the same choice for the same reason). */\n"
        "static ExtcThread *extc_thr_spawn(void *(*fn)(void *), void *arg, int64_t retsz) {\n"
        "    int64_t live = __atomic_add_fetch(&extc_thrLive, 1, __ATOMIC_RELAXED);\n"
        "    if (live > EXTC_THR_MAX) {\n"
        "        (void)__atomic_sub_fetch(&extc_thrLive, 1, __ATOMIC_RELAXED);\n"
        "        fprintf(stderr, \"trap: too many live tasks (the limit is %d)\\n\", EXTC_THR_MAX);\n"
        "        extc_die(1);\n"
        "    }\n"
        "    ExtcThread *t = (ExtcThread *)calloc(1, sizeof *t);\n"
        "    if (!t) { fprintf(stderr, \"trap: out of memory starting a task\\n\"); extc_die(1); }\n"
        "    if (retsz > 0) {\n"
        "        t->ret = calloc(1, (size_t)retsz);\n"
        "        if (!t->ret) { fprintf(stderr, \"trap: out of memory starting a task\\n\"); extc_die(1); }\n"
        "    }\n"
        "    t->retsz = retsz;\n"
        "    t->fn = fn;\n"
        "    t->arg = arg;\n"
        "    pthread_attr_t at;\n"
        "    if (pthread_attr_init(&at) == 0) {\n"
        "        (void)pthread_attr_setstacksize(&at, EXTC_THR_STACK);\n"
        "        pthread_t th;\n"
        "        if (pthread_create(&th, &at, extc_thrMain, t) == 0) { t->th = th; t->started = 1; }\n"
        "        (void)pthread_attr_destroy(&at);\n"
        "    }\n"
        "    if (!t->started) { t->inlined = 1; (void)extc_thrMain(t); }\n"
        "    return t;\n"
        "}\n"
        "\n"
        "/* Join a task and hand its memory to the caller's arena. Idempotent: the second call\n"
        " * returns the same buffer, because a task handle may be joined more than once (the\n"
        " * implicit join at the end of the nursery skips it) and nothing is freed here. The\n"
        " * buffer and the task itself are freed when the nursery closes. */\n"
        "static void *extc_thr_join(ExtcThread *t, extc_arena *home) {\n"
        "    if (!t) return NULL;\n"
        "    if (!t->joined) {\n"
        "        if (t->started) (void)pthread_join(t->th, NULL);\n"
        "        t->joined = 1;\n"
        "        extc_thrArenaMerge(home, &t->arena);\n"
        "        (void)__atomic_sub_fetch(&extc_thrLive, 1, __ATOMIC_RELAXED);\n"
        "    }\n"
        "    return t->ret;\n"
        "}\n"
        "\n"
        "static void extc_nursery_open(ExtcNursery *n) {\n"
        "    n->tasks = NULL;\n"
        "    n->n = 0;\n"
        "    n->cap = 0;\n"
        "    n->trapped = 0;\n"
        "}\n"
        "\n"
        "static void extc_nursery_add(ExtcNursery *n, ExtcThread *t) {\n"
        "    if (n->n == n->cap) {\n"
        "        int64_t cap = n->cap ? n->cap * 2 : 4;\n"
        "        ExtcThread **q = (ExtcThread **)realloc(n->tasks, (size_t)cap * sizeof *q);\n"
        "        if (!q) { fprintf(stderr, \"trap: out of memory in a nursery\\n\"); extc_die(1); }\n"
        "        n->tasks = q;\n"
        "        n->cap = cap;\n"
        "    }\n"
        "    n->tasks[n->n++] = t;\n"
        "}\n"
        "\n"
        "/* Leave a nursery: join whatever the body did not join, in spawn order, then release the\n"
        " * handles. A task that trapped already printed its report; the exit here is what makes the\n"
        " * program fail instead of continuing with a half-finished nursery. The whole block is\n"
        " * joined before that, so no thread outlives the arena it writes into. */\n"
        "static void extc_nursery_close(ExtcNursery *n, extc_arena *home) {\n"
        "    for (int64_t i = 0; i < n->n; i++) {\n"
        "        ExtcThread *t = n->tasks[i];\n"
        "        (void)extc_thr_join(t, home);\n"
        "        if (t->trapped) n->trapped = 1;\n"
        "        free(t->arg);\n"
        "        free(t->ret);\n"
        "        free(t);\n"
        "    }\n"
        "    free(n->tasks);\n"
        "    n->tasks = NULL;\n"
        "    n->n = n->cap = 0;\n"
        "    if (n->trapped) {\n"
        "        fflush(stdout);\n"
        "        extc_die(1);\n"
        "    }\n"
        "}\n");
}
