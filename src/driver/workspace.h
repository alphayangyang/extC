/**
 * @file workspace.h
 * @brief In-memory sources for one editor query. Disk-only builds pass a null pointer.
 */
#ifndef EXTC_WORKSPACE_H
#define EXTC_WORKSPACE_H

#include "ast.h"
#include "../../include/extc_editor.h"

typedef struct EditorInputs EditorInputs;

/** @brief Read path and source pairs from stdin. Reject incomplete or duplicate buffers. */
EditorInputs *editorRead(Arena *a);
/** @brief Copy in-memory input for a single native analysis. */
EditorInputs *editorBuffers(Arena *a, const ExtcRequest *request);

/** @brief Return the contents of an open file, or NULL when the loader should read from disk. */
char *editorSource(EditorInputs *inputs, const char *path, size_t *length);

/** @brief Track every searched module path, including candidates missing on disk. */
void editorCandidate(EditorInputs *inputs, const char *path);

/** @brief Write the dependency record for invalidating checks when a buffer changes. */
void editorReport(EditorInputs *inputs, Module *root, Ctx *ctx);
/** @brief Keep visible imported names when module loading stops early. */
void editorPartialImports(Module *root, Ctx *ctx);

/** @brief Emit only the current file's declarations for a standalone outline request. */
void editorOutline(Module *m, Ctx *ctx);

#endif
