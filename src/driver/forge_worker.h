#ifndef EXTC_FORGE_WORKER_H
#define EXTC_FORGE_WORKER_H
#include "ast.h"

/** @brief Run one resident compiler over a private pair of pipes. */
int forgeWorker(void);
/** @brief Obtain a process-private parse tree before module rewriting. */
bool forgeParsed(Ctx **ctx, Module *out, size_t *count);
#endif
