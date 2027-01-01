#ifndef EXTC_DRIVER_EDITOR_MIR_H
#define EXTC_DRIVER_EDITOR_MIR_H
#include "analysis.h"

/** @brief Describe a verified source delivery using editor terminology. */
const char *mirEditorDelivery(const MirTransfer *transfer);
/** @brief Accept the CLI observer only and leave ordinary editor callbacks untouched. */
bool forgeObserveMir(Ctx *c, MirModule *module, MirOrigins *origins, MirAnalyses *a);

/** @brief Publish source-level hints from verified MIR for an editor request. */
void mirEditorReport(Ctx *, MirModule *, MirOrigins *, MirAnalyses *);
#endif
