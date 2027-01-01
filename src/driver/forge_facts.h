#ifndef EXTC_FORGE_FACTS_H
#define EXTC_FORGE_FACTS_H
#include "base.h"
struct ExtcRequest;

/** @brief Private worker for a single checked semantic query snapshot. */
int forgeFacts(int argc, char **argv);

/** @brief Run the compiler directly for unsaved and uncached requests. */
int extcAnalyzeNative(const struct ExtcRequest *r, int count, char **contracts);
/** @brief Check a request with only the bundled prelude. */
int extcAnalyzeCurrent(const struct ExtcRequest *request);
/** @brief Collect editor facts during a compatible production check. */
const struct ExtcRequest *forgeCollect(Arena *a, const char *path, const char *src, Vec *dirs);
/** @brief Publish only after a successful build, even if checking succeeded earlier. */
void forgeCollectFinish(bool success);
/** @brief Mark all source hints complete. */
void forgeEditorComplete(void);
/** @brief Prevent reuse when this check observes a native tool or type selector. */
void forgeFactsUncached(const struct ExtcRequest *request);
/** @brief Associate an explicitly published name with its declaring file. */
void forgeReexport(Ctx *ctx, SourceSpan span, const char *name, const char *file);
#endif
