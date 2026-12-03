/**
 * @file channels.c
 * @brief Text of the `chan<T>` runtime, emitted into every unit that creates or names a channel.
 */
#include "channels.h"

/**
 * @brief Append the channel runtime to the preamble of the generated unit.
 *
 * The text names `extc_die` (the trap choke point) and no arena: a message is malloc'd and freed
 * by the receive, so the unreferenced-definition pass keeps exactly the primitives a channel
 * program mentions.
 *
 * @param out  Buffer for the preamble.
 */
void channelEmitRuntime(Buf *out) {
    bufPuts(out, "/* ---- channels: `chan<T>` [thread] ---- */\n");
    bufPuts(out, "#include <pthread.h>\n");
    /* `<sys/eventfd.h>` declares `eventfd_read`/`eventfd_write`, so the runtime needs no
     * `<unistd.h>`. That matters: a program that `use`s `std::sys::io` declares `read` and
     * `write` itself (with `uint8_t *`), and glibc's `unistd.h` declares them with `void *`;
     * both declarations in one translation unit do not compile. eventfd_t is the same
     * 8-byte counter either way. */
    bufPuts(out, "#include <sys/eventfd.h>\n");
    bufPuts(out, "#include <errno.h>\n");
    bufPuts(out, "#include <string.h>\n");
    bufPuts(out, "\n");
    bufPuts(out, "typedef struct ExtcChan {\n");
    bufPuts(out, "    pthread_mutex_t mu;\n");
    bufPuts(out, "    pthread_cond_t  notEmpty;\n");
    bufPuts(out, "    pthread_cond_t  notFull;\n");
    bufPuts(out, "    int64_t elemsz;\n");
    bufPuts(out, "    int64_t cap;\n");
    bufPuts(out, "    int64_t n;\n");
    bufPuts(out, "    int64_t head;\n");
    bufPuts(out, "    int64_t slotCap;\n");
    bufPuts(out, "    void  **slots;\n");
    bufPuts(out, "    int     closed;\n");
    bufPuts(out, "    int     evSet;\n");
    bufPuts(out, "    int     efd;\n");
    bufPuts(out, "} ExtcChan;\n");
    bufPuts(out, "\n");
    bufPuts(out, "/* A channel out of memory traps the same way every other allocation does; the caller has\n");
    bufPuts(out, " * unlocked by then, because `extc_die` inside a task leaves through `longjmp` and a held\n");
    bufPuts(out, " * mutex would never be released. */\n");
    bufPuts(out, "__attribute__((unused)) static void extc_chan_oom(void) {\n");
    bufPuts(out, "    fprintf(stderr, \"trap: out of memory in a channel\\n\");\n");
    bufPuts(out, "    extc_die(1);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "/* The eventfd counter must read as the queue being non-empty: that is the level-triggered\n");
    bufPuts(out, " * contract epoll wants. `evSet` records, under the mutex, whether the counter is currently\n");
    bufPuts(out, " * raised: the first `send` that sees the queue go non-empty raises it, and the `take` that\n");
    bufPuts(out, " * empties the queue lowers it. Both the raise and the drain happen **while the mutex is\n");
    bufPuts(out, " * held**, so no sender can slip a new count in between the decision and the eventfd call --\n");
    bufPuts(out, " * that interleaving would erase a wakeup and strand a non-empty queue behind a silent fd. */\n");
    bufPuts(out, "__attribute__((unused)) static void extc_chan_evAdd(ExtcChan *c) {\n");
    bufPuts(out, "    eventfd_t one = 1;\n");
    bufPuts(out, "    if (c->efd < 0) return;\n");
    bufPuts(out, "    (void)eventfd_write(c->efd, one);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static void extc_chan_evDrain(ExtcChan *c) {\n");
    bufPuts(out, "    eventfd_t v;\n");
    bufPuts(out, "    if (c->efd < 0) return;\n");
    bufPuts(out, "    while (eventfd_read(c->efd, &v) == 0) { }\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "/* A channel handle has no owner the compiler can name: it is copied into tasks and has to\n");
    bufPuts(out, " * outlive every one of them. v1 therefore gives it process lifetime, and this registry hands\n");
    bufPuts(out, " * the memory back at exit, so the program still ends with nothing outstanding. The lock is\n");
    bufPuts(out, " * here because a task may create a channel too. */\n");
    bufPuts(out, "static pthread_mutex_t extc_chanAllMu = PTHREAD_MUTEX_INITIALIZER;\n");
    bufPuts(out, "static ExtcChan **extc_chanAll = NULL;\n");
    bufPuts(out, "static int64_t extc_chanAllN = 0;\n");
    bufPuts(out, "static int64_t extc_chanAllCap = 0;\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static void extc_chan_freeAll(void) {\n");
    bufPuts(out, "    int64_t i, k;\n");
    bufPuts(out, "    for (i = 0; i < extc_chanAllN; i++) {\n");
    bufPuts(out, "        ExtcChan *c = extc_chanAll[i];\n");
    bufPuts(out, "        if (!c) continue;\n");
    bufPuts(out, "        for (k = 0; k < c->n; k++) free(c->slots[(c->head + k) % c->slotCap]);\n");
    bufPuts(out, "        free(c->slots);\n");
    bufPuts(out, "        pthread_cond_destroy(&c->notEmpty);\n");
    bufPuts(out, "        pthread_cond_destroy(&c->notFull);\n");
    bufPuts(out, "        pthread_mutex_destroy(&c->mu);\n");
    bufPuts(out, "        free(c);\n");
    bufPuts(out, "    }\n");
    bufPuts(out, "    free(extc_chanAll);\n");
    bufPuts(out, "    extc_chanAll = NULL;\n");
    bufPuts(out, "    extc_chanAllN = 0;\n");
    bufPuts(out, "    extc_chanAllCap = 0;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static void extc_chan_register(ExtcChan *c) {\n");
    bufPuts(out, "    pthread_mutex_lock(&extc_chanAllMu);\n");
    bufPuts(out, "    if (extc_chanAllN == extc_chanAllCap) {\n");
    bufPuts(out, "        int64_t ncap = extc_chanAllCap ? extc_chanAllCap * 2 : 8;\n");
    bufPuts(out, "        ExtcChan **ns = (ExtcChan **)realloc(extc_chanAll, (size_t)ncap * sizeof *ns);\n");
    bufPuts(out, "        if (!ns) { pthread_mutex_unlock(&extc_chanAllMu); extc_chan_oom(); }\n");
    bufPuts(out, "        extc_chanAll = ns;\n");
    bufPuts(out, "        extc_chanAllCap = ncap;\n");
    bufPuts(out, "    }\n");
    bufPuts(out, "    if (extc_chanAllN == 0) atexit(extc_chan_freeAll);\n");
    bufPuts(out, "    extc_chanAll[extc_chanAllN++] = c;\n");
    bufPuts(out, "    pthread_mutex_unlock(&extc_chanAllMu);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static ExtcChan *extc_chan_new(int64_t cap, int64_t elemsz) {\n");
    bufPuts(out, "    ExtcChan *c;\n");
    bufPuts(out, "    if (cap < 0) cap = 0;\n");
    bufPuts(out, "    c = (ExtcChan *)calloc(1, sizeof *c);\n");
    bufPuts(out, "    if (!c) extc_chan_oom();\n");
    bufPuts(out, "    c->elemsz = elemsz;\n");
    bufPuts(out, "    c->cap = cap;\n");
    bufPuts(out, "    c->slotCap = cap > 0 ? cap : 4;\n");
    bufPuts(out, "    c->slots = (void **)calloc((size_t)c->slotCap, sizeof *c->slots);\n");
    bufPuts(out, "    if (!c->slots) extc_chan_oom();\n");
    bufPuts(out, "    if (pthread_mutex_init(&c->mu, NULL) != 0) extc_chan_oom();\n");
    bufPuts(out, "    if (pthread_cond_init(&c->notEmpty, NULL) != 0) extc_chan_oom();\n");
    bufPuts(out, "    if (pthread_cond_init(&c->notFull, NULL) != 0) extc_chan_oom();\n");
    bufPuts(out, "    c->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);\n");
    bufPuts(out, "    extc_chan_register(c);\n");
    bufPuts(out, "    return c;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "/* Only an unbounded channel grows: a bounded one blocks the sender at `cap` instead. */\n");
    bufPuts(out, "__attribute__((unused)) static void extc_chan_grow(ExtcChan *c) {\n");
    bufPuts(out, "    int64_t i, ncap = c->slotCap * 2;\n");
    bufPuts(out, "    void **ns = (void **)calloc((size_t)ncap, sizeof *ns);\n");
    bufPuts(out, "    if (!ns) { pthread_mutex_unlock(&c->mu); extc_chan_oom(); }\n");
    bufPuts(out, "    for (i = 0; i < c->n; i++)\n");
    bufPuts(out, "        ns[i] = c->slots[(c->head + i) % c->slotCap];\n");
    bufPuts(out, "    free(c->slots);\n");
    bufPuts(out, "    c->slots = ns;\n");
    bufPuts(out, "    c->slotCap = ncap;\n");
    bufPuts(out, "    c->head = 0;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static int64_t extc_chan_send(ExtcChan *c, const void *val, int64_t elemsz) {\n");
    bufPuts(out, "    void *msg;\n");
    bufPuts(out, "    pthread_mutex_lock(&c->mu);\n");
    bufPuts(out, "    while (!c->closed && c->cap > 0 && c->n == c->cap)\n");
    bufPuts(out, "        pthread_cond_wait(&c->notFull, &c->mu);\n");
    bufPuts(out, "    if (c->closed) { pthread_mutex_unlock(&c->mu); return 0; }\n");
    bufPuts(out, "    msg = malloc((size_t)elemsz);\n");
    bufPuts(out, "    if (!msg) { pthread_mutex_unlock(&c->mu); extc_chan_oom(); }\n");
    bufPuts(out, "    memcpy(msg, val, (size_t)elemsz);\n");
    bufPuts(out, "    if (c->n == c->slotCap) extc_chan_grow(c);\n");
    bufPuts(out, "    c->slots[(c->head + c->n) % c->slotCap] = msg;\n");
    bufPuts(out, "    c->n++;\n");
    bufPuts(out, "    if (!c->evSet) { c->evSet = 1; extc_chan_evAdd(c); }\n");
    bufPuts(out, "    pthread_cond_signal(&c->notEmpty);\n");
    bufPuts(out, "    pthread_mutex_unlock(&c->mu);\n");
    bufPuts(out, "    return 1;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static int64_t extc_chan_take(ExtcChan *c, void *out, int block) {\n");
    bufPuts(out, "    void *msg;\n");
    bufPuts(out, "    pthread_mutex_lock(&c->mu);\n");
    bufPuts(out, "    while (block && c->n == 0 && !c->closed)\n");
    bufPuts(out, "        pthread_cond_wait(&c->notEmpty, &c->mu);\n");
    bufPuts(out, "    if (c->n == 0) {\n");
    bufPuts(out, "        /* The queue is empty here, so the counter is already lowered (the take that\n");
    bufPuts(out, "         * emptied it lowered it under the lock). Draining again from here would race a\n");
    bufPuts(out, "         * sender that is raising it right now. */\n");
    bufPuts(out, "        pthread_mutex_unlock(&c->mu);\n");
    bufPuts(out, "        return 0;\n");
    bufPuts(out, "    }\n");
    bufPuts(out, "    msg = c->slots[c->head];\n");
    bufPuts(out, "    c->head = (c->head + 1) % c->slotCap;\n");
    bufPuts(out, "    c->n--;\n");
    bufPuts(out, "    memcpy(out, msg, (size_t)c->elemsz);\n");
    bufPuts(out, "    if (c->n == 0 && c->evSet) { c->evSet = 0; extc_chan_evDrain(c); }\n");
    bufPuts(out, "    if (c->cap > 0) pthread_cond_signal(&c->notFull);\n");
    bufPuts(out, "    pthread_mutex_unlock(&c->mu);\n");
    bufPuts(out, "    free(msg);\n");
    bufPuts(out, "    return 1;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static void extc_chan_close(ExtcChan *c) {\n");
    bufPuts(out, "    pthread_mutex_lock(&c->mu);\n");
    bufPuts(out, "    c->closed = 1;\n");
    bufPuts(out, "    pthread_cond_broadcast(&c->notEmpty);\n");
    bufPuts(out, "    pthread_cond_broadcast(&c->notFull);\n");
    bufPuts(out, "    pthread_mutex_unlock(&c->mu);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static int64_t extc_chan_fd(ExtcChan *c) {\n");
    bufPuts(out, "    return (int64_t)c->efd;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
}
