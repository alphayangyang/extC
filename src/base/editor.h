#ifndef EXT_C_EDITOR_INTERNAL
#define EXT_C_EDITOR_INTERNAL
#include "base.h"
#include "../../include/extc_editor.h"

/** @brief Convert an identifier span, including a qualified spelling's last segment. */
ExtcLocation editorLocation(Ctx *c, SourceSpan span, const char *name);
/** @brief Project a source span onto an editor range. */
ExtcLocation editorExtent(Ctx *c, SourceSpan span);
#endif
