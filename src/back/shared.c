/**
 * @file shared.c
 * @brief Text of the `shared<T>` / `snapshot<T>` runtime, emitted into every unit that names one.
 */
#include "shared.h"

/**
 * @brief Append the snapshot runtime to the preamble of the generated unit.
 *
 * The text names `extc_die` (the trap choke point) and no arena: a snapshot owns malloc'd
 * storage, so the unreferenced-definition pass keeps exactly the primitives such a program
 * mentions.
 *
 * @param out  Buffer for the preamble.
 */
void sharedEmitRuntime(Buf *out) {
    bufPuts(out, "/* ---- shared snapshots: `shared<T>` / `snapshot<T>` [thread] ---- */\n");
    bufPuts(out, "#include <pthread.h>\n");
    bufPuts(out, "#include <string.h>\n");
    bufPuts(out, "\n");
    bufPuts(out, "typedef struct ExtcSnap {\n");
    bufPuts(out, "    int64_t refs;   /* readers + the cell's own reference */\n");
    bufPuts(out, "    int64_t len;\n");
    bufPuts(out, "    int64_t esz;\n");
    bufPuts(out, "    void   *data;\n");
    bufPuts(out, "} ExtcSnap;\n");
    bufPuts(out, "\n");
    bufPuts(out, "typedef struct ExtcCell {\n");
    bufPuts(out, "    pthread_mutex_t mu;\n");
    bufPuts(out, "    ExtcSnap       *cur;\n");
    bufPuts(out, "    int64_t         esz;\n");
    bufPuts(out, "    int64_t         gen;\n");
    bufPuts(out, "} ExtcCell;\n");
    bufPuts(out, "\n");
    bufPuts(out, "static void extc_snap_oom(void) {\n");
    bufPuts(out, "    fprintf(stderr, \"trap: out of memory in a snapshot\\n\");\n");
    bufPuts(out, "    extc_die(1);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "/* Every cell the program made, so that the ones still holding a snapshot give it back at\n");
    bufPuts(out, " * exit: a cell lives as long as the program does, and so does the snapshot it currently\n");
    bufPuts(out, " * holds. Readers' snapshots are theirs to release; one that is never released is a leak the\n");
    bufPuts(out, " * leak check can see, which is the intended behaviour. */\n");
    bufPuts(out, "static pthread_mutex_t extc_cellAllMu = PTHREAD_MUTEX_INITIALIZER;\n");
    bufPuts(out, "static ExtcCell **extc_cellAll = NULL;\n");
    bufPuts(out, "static int64_t extc_cellAllN = 0;\n");
    bufPuts(out, "static int64_t extc_cellAllCap = 0;\n");
    bufPuts(out, "\n");
    bufPuts(out, "static void extc_snap_release(ExtcSnap *s);\n");
    bufPuts(out, "\n");
    bufPuts(out, "static void extc_cell_freeAll(void) {\n");
    bufPuts(out, "    for (int64_t i = 0; i < extc_cellAllN; i++) {\n");
    bufPuts(out, "        ExtcCell *c = extc_cellAll[i];\n");
    bufPuts(out, "        extc_snap_release(c->cur);\n");
    bufPuts(out, "        pthread_mutex_destroy(&c->mu);\n");
    bufPuts(out, "        free(c);\n");
    bufPuts(out, "    }\n");
    bufPuts(out, "    free(extc_cellAll);\n");
    bufPuts(out, "    extc_cellAll = NULL;\n");
    bufPuts(out, "    extc_cellAllN = 0;\n");
    bufPuts(out, "    extc_cellAllCap = 0;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "/* Registering takes the registry lock; the out-of-memory path leaves it before trapping, for\n");
    bufPuts(out, " * the same reason the channel runtime does (a trap inside a task leaves through `longjmp`). */\n");
    bufPuts(out, "static void extc_cell_register(ExtcCell *c) {\n");
    bufPuts(out, "    pthread_mutex_lock(&extc_cellAllMu);\n");
    bufPuts(out, "    if (extc_cellAllN == extc_cellAllCap) {\n");
    bufPuts(out, "        int64_t cap = extc_cellAllCap ? extc_cellAllCap * 2 : 8;\n");
    bufPuts(out, "        ExtcCell **grown = (ExtcCell **)realloc(extc_cellAll, (size_t)(cap * (int64_t)sizeof *grown));\n");
    bufPuts(out, "        if (!grown) { pthread_mutex_unlock(&extc_cellAllMu); extc_snap_oom(); return; }\n");
    bufPuts(out, "        extc_cellAll = grown;\n");
    bufPuts(out, "        extc_cellAllCap = cap;\n");
    bufPuts(out, "    }\n");
    bufPuts(out, "    if (extc_cellAllN == 0) atexit(extc_cell_freeAll);\n");
    bufPuts(out, "    extc_cellAll[extc_cellAllN++] = c;\n");
    bufPuts(out, "    pthread_mutex_unlock(&extc_cellAllMu);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "static ExtcSnap *extc_snap_new(int64_t esz, int64_t len) {\n");
    bufPuts(out, "    ExtcSnap *s = (ExtcSnap *)calloc(1, sizeof *s);\n");
    bufPuts(out, "    if (!s) { extc_snap_oom(); return NULL; }\n");
    bufPuts(out, "    s->refs = 1;\n");
    bufPuts(out, "    s->len = len;\n");
    bufPuts(out, "    s->esz = esz;\n");
    bufPuts(out, "    if (len > 0 && esz > 0) {\n");
    bufPuts(out, "        s->data = malloc((size_t)(len * esz));\n");
    bufPuts(out, "        if (!s->data) { free(s); extc_snap_oom(); return NULL; }\n");
    bufPuts(out, "    }\n");
    bufPuts(out, "    return s;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "static void extc_snap_retain(ExtcSnap *s) {\n");
    bufPuts(out, "    if (s) (void)__atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "static void extc_snap_release(ExtcSnap *s) {\n");
    bufPuts(out, "    if (!s) return;\n");
    bufPuts(out, "    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) > 0) return;\n");
    bufPuts(out, "    free(s->data);\n");
    bufPuts(out, "    free(s);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static ExtcCell *extc_cell_new(int64_t esz) {\n");
    bufPuts(out, "    ExtcCell *c = (ExtcCell *)calloc(1, sizeof *c);\n");
    bufPuts(out, "    if (!c) { extc_snap_oom(); return NULL; }\n");
    bufPuts(out, "    pthread_mutex_init(&c->mu, NULL);\n");
    bufPuts(out, "    c->esz = esz;\n");
    bufPuts(out, "    c->cur = extc_snap_new(esz, 0);   /* an empty snapshot: `snapshot()` is total */\n");
    bufPuts(out, "    c->gen = 0;\n");
    bufPuts(out, "    extc_cell_register(c);\n");
    bufPuts(out, "    return c;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static void extc_cell_publish(ExtcCell *c, const void *src, int64_t n) {\n");
    bufPuts(out, "    ExtcSnap *s = extc_snap_new(c->esz, n);\n");
    bufPuts(out, "    if (n > 0) memcpy(s->data, src, (size_t)(n * c->esz));\n");
    bufPuts(out, "    pthread_mutex_lock(&c->mu);\n");
    bufPuts(out, "    ExtcSnap *old = c->cur;\n");
    bufPuts(out, "    c->cur = s;\n");
    bufPuts(out, "    c->gen = c->gen + 1;\n");
    bufPuts(out, "    pthread_mutex_unlock(&c->mu);\n");
    bufPuts(out, "    extc_snap_release(old);           /* readers still holding it keep it alive */\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static ExtcSnap *extc_cell_snapshot(ExtcCell *c) {\n");
    bufPuts(out, "    pthread_mutex_lock(&c->mu);\n");
    bufPuts(out, "    ExtcSnap *s = c->cur;\n");
    bufPuts(out, "    extc_snap_retain(s);\n");
    bufPuts(out, "    pthread_mutex_unlock(&c->mu);\n");
    bufPuts(out, "    return s;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static int64_t extc_cell_gen(ExtcCell *c) {\n");
    bufPuts(out, "    pthread_mutex_lock(&c->mu);\n");
    bufPuts(out, "    int64_t g = c->gen;\n");
    bufPuts(out, "    pthread_mutex_unlock(&c->mu);\n");
    bufPuts(out, "    return g;\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static int64_t extc_snap_len(ExtcSnap *s) { return s ? s->len : 0; }\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static void *extc_snap_at(ExtcSnap *s, int64_t i) {\n");
    bufPuts(out, "    if (!s || i < 0 || i >= s->len) {\n");
    bufPuts(out, "        fprintf(stderr, \"trap: snapshot index %lld out of range (length %lld)\\n\",\n");
    bufPuts(out, "                (long long)i, (long long)(s ? s->len : 0));\n");
    bufPuts(out, "        extc_die(1);\n");
    bufPuts(out, "    }\n");
    bufPuts(out, "    return (char *)s->data + (size_t)(i * s->esz);\n");
    bufPuts(out, "}\n");
    bufPuts(out, "\n");
    bufPuts(out, "__attribute__((unused)) static void extc_snap_drop(ExtcSnap *s) { extc_snap_release(s); }\n");
}
