/** @file semantic_store.h
 * @brief Share editor facts and query evidence through disk snapshots.
 * A hit does not authorize skipping a build. Failures leave analysis available.
 */
#ifndef EXTC_SEMANTIC_STORE_H
#define EXTC_SEMANTIC_STORE_H

#include "base.h"
#include "../../include/extc_editor.h"

typedef struct SemanticStore SemanticStore;

/** @brief Enable sharing only for an absolute EXTC_SEMANTIC_DIR and saved buffers.
 * Keep the request and compiler version stable for this operation. NULL is a
 * disabled handle accepted by every function below. */
SemanticStore *semanticOpen(Arena *a, const ExtcRequest *r, const char *version);

/** @brief Validate the entire record before emitting any facts. On success append to
 * the two initialized outputs (either can be NULL). Leave both alone on miss. */
bool semanticReplay(SemanticStore *s, Buf *manifest, Buf *mir);

/** @brief Copy one callback's data, preserving absent and empty strings. */
void semanticAppend(SemanticStore *s, const ExtcFact *fact);

/** @brief Publish only after successful analysis. Reject changed inputs, partial
 * manifests and unsupported events. Disk failures do not affect compilation. */
bool semanticPublish(SemanticStore *s, const Buf *manifest, const Buf *mir);

#endif
