#include "emit_internal.h"

/** @brief Validate the entire physical interval before starting any worker. */
void mcParallelRuntime(Buf *out) {
    bufPuts(out,
        "typedef struct { int64_t lo, hi, stride, first, after, count; } ParRange;\n"
        "static inline ParRange par_range_unchecked(int64_t lo, int64_t hi, int64_t stride,\n"
        "        int64_t first, int64_t after, int64_t threads) {\n"
        "    if (hi <= lo || after <= first) return (ParRange){0};\n"
        "    if (threads == -1) {\n"
        "        const char *env = getenv(\"EXTC_PAR_THREADS\");\n"
        "        threads = env && *env ? strtoll(env, NULL, 10) : extc_cpu_count();\n"
        "    }\n"
        "    if (threads < 1) threads = 1;\n"
        "    if (threads > 256) threads = 256;\n"
        "    if (threads > hi-lo) threads = hi-lo;\n"
        "    return (ParRange){lo, hi, stride, first, after, threads};\n"
        "}\n"
        "EXTC_ARENA_OPTIONAL static inline ParRange par_range(int64_t lo, int64_t hi, int64_t stride,\n"
        "        int64_t first, int64_t after, int64_t length, int64_t threads, const char *file, int line) {\n"
        "    if (hi <= lo || after <= first) return (ParRange){0};\n"
        "    if (lo < 0 || first < 0 || stride < after-first || length < after ||\n"
        "        hi-1 > (length-after)/stride) trap_text(file, line, \"parallel output range out of bounds\");\n"
        "    return par_range_unchecked(lo, hi, stride, first, after, threads);\n"
        "}\n"
        "static inline int64_t par_boundary(ParRange p, int64_t k) {\n"
        "    int64_t n = p.hi-p.lo, rem = n%p.count;\n"
        "    return p.lo + k*(n/p.count) + (k < rem ? k : rem);\n"
        "}\n"
        "EXTC_ARENA_OPTIONAL static inline bool par_overlap(ParRange p, const void *out, size_t width,\n"
        "                               const void *src, int64_t len, size_t element) {\n"
        "    if (!p.count || !len) return false;\n"
        "    uint64_t start = p.lo*p.stride+p.first, end = (p.hi-1)*p.stride+p.after;\n"
        "    uintptr_t a = (uintptr_t)out, b = (uintptr_t)src;\n"
        "    if (end > (UINTPTR_MAX-a)/width || (uint64_t)len > (UINTPTR_MAX-b)/element) return true;\n"
        "    return a+start*width < b+len*element && b < a+end*width;\n"
        "}\n");
}

/** @brief Schedule an ordinary typed worker with a private output subview.
 * The verifier guarantees one writable capture and, for rows, three dimensions
 * immediately before it. All operand expressions have already run. */
void mcParallelOperation(Buf *out, MirModule *m, MirInst *i, MirAnalyses *a, bool checked, const char *path, int line) {
    const MirCallSite *site = mirCallSite(m, i);
    const MirDecl *d = mirDecl(m, site->declId);
    const MirTypeId *ids = (const MirTypeId *)d->parameterTypes.data;
    size_t dst = 3, n = i->inputs.len;
    while (!mirType(m, ids[dst])->writable) dst++;
    size_t v = mcInput(i, dst)->uid;
    bufPrintf(out, "    int32_t v%zu = 0; (void)v%zu;\n"
                   "    { ParRange p = par_range%s(v%zu, v%zu, ",
              i->uid, i->uid, checked ? "" : "_unchecked", mcInput(i, 1)->uid, mcInput(i, 2)->uid);
    if (site->partition == MIR_ROWS)
        bufPrintf(out, "v%zu, v%zu, v%zu, ", mcInput(i,n-4)->uid, mcInput(i,n-3)->uid, mcInput(i,n-2)->uid);
    else bufPuts(out, "1, 0, 1, ");
    if (checked) {
        bufPrintf(out, "v%zu.len, v%zu, ", v, mcInput(i, 0)->uid);
        mirCString(out, path);
        bufPrintf(out, ", %d);\n", line);
    } else bufPrintf(out, "v%zu);\n", mcInput(i, 0)->uid);
    for (size_t k = 3; checked && k < n; k++) {
        if (k == dst || !mirIsView(mirType(m, ids[k]))) continue;
        size_t r = mcInput(i, k)->uid;
        bufPrintf(out, "      if (par_overlap(p, v%zu.data, sizeof *v%zu.data, "
                       "v%zu.data, v%zu.len, sizeof *v%zu.data)", v, v, r, r, r);
        mcEmitTrap(out, path, line, "parallel input overlaps output");
    }
    if (mirAbiLayout(a, d->id)->home != SIZE_MAX) bufPuts(out, "      Arena scratch = {0};\n");
    bufPrintf(out, "      Nursery jobs; nursery_open(&jobs);\n"
                   "      for (int64_t k = 0; k < p.count; k++) {\n"
                   "        Work%zu *w = extc_record(sizeof *w, true, ", i->callId);
    mirCString(out, path);
    bufPrintf(out, ", %d);\n", line);
    bufPuts(out, "        w->arg0 = k; w->arg1 = par_boundary(p,k); w->arg2 = par_boundary(p,k+1);\n");
    for (size_t k = 3; k < n; k++)
        bufPrintf(out, "        w->arg%zu = v%zu;\n", k, mcInput(i,k)->uid);
    bufPrintf(out, "        int64_t start = w->arg1*p.stride+p.first;\n"
                   "        w->arg%zu.data += start; w->arg%zu.len = (w->arg2-1)*p.stride+p.after-start;\n"
                   "        w->task.run = work%zu; task_start(&jobs, &w->task, %s, ",
              dst, dst, i->callId, mirAbiLayout(a, d->id)->home == SIZE_MAX ? "NULL" : "&scratch");
    mirCString(out, path);
    bufPrintf(out, ", %d);\n      }\n"
                   "      for (Task *t = jobs.first; t; t = t->next) {\n"
                   "        task_wait(t); if (t->ready && !v%zu) v%zu = ((Work%zu *)t)->out;\n"
                   "      }\n      if (!nursery_close(&jobs, false)) task_abort(); }\n",
              line, i->uid, i->uid, i->callId);
}
