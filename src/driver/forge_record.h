#ifndef EXTC_FORGE_RECORD_H
#define EXTC_FORGE_RECORD_H
#include "base.h"
#include <stdbool.h>
#include <stddef.h>

/** @brief Start an isolated command-line build plan. */
bool forgeBegin(const char *path);
/** @brief Commit a complete record only after a successful compilation. */
bool forgeEnd(bool success);
/** @brief Whether to hand target compilation to the incremental driver. */
bool forgePlanning(void);
/** @brief Observe the same dependency events without changing build mode. */
void forgeMirror(Buf *manifest);
/** @brief Restore validated input events to an open query manifest. */
void forgeReplayInputs(const Buf *manifest);
/** @brief Record one NUL-delimited pair. Paths and arguments may contain whitespace. */
void forgeEvent(const char *kind, const char *value);
/** @brief Fingerprint the actual input bytes before parsing mutates them. */
void forgeSource(const char *path, const char *text, size_t size);
/** @brief Capture the exact native argv and names selected by the production driver. */
int forgeNative(char **argv, const char *source, const char *output);
#endif
