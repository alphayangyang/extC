#ifndef EXTC_MIR_PASSES_H
#define EXTC_MIR_PASSES_H
#include "analysis.h"

typedef enum { MIR_UNCHANGED, MIR_CHANGED, MIR_PASS_ERROR } MirPassResult;
typedef struct {
    const char *name;
    /* Query analyses before the first edit. A mutating pass must return
     * MIR_CHANGED. On failure the pipeline discards the module. */
    MirPassResult (*run)(MirModule *, MirAnalyses *);
} MirPass;

/** @brief Run the verified production pipeline used by emission and GC plan reports. */
const char *mirOptimize(MirAnalyses *a);
/** @brief Return NULL on success, otherwise the name of the failing pass. */
const char *mirRunPasses(MirAnalyses *a, const MirPass *passes, size_t count);
/** @brief Fold exact signed constant arithmetic while retaining instruction identity. */
MirPassResult mirFoldIntegers(MirModule *m, MirAnalyses *a);
#endif
