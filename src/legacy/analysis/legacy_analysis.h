#ifndef EXTC_LEGACY_ANALYSIS_H
#define EXTC_LEGACY_ANALYSIS_H
#include "types.h"

/** @brief Accumulate parameter escape facts for a checked function. */
void legacyCollectEscapes(struct Checker *c, FuncDef *f, bool unionMode);
/** @brief Extend checked allocation lifetimes for escaping stores and results. */
void legacyStrengthenLifetimes(struct Checker *c, Vec *functions);
/** @brief Finalize Legacy Arena choices after checking the module. */
void legacyFinishPlacement(struct Checker *c, Module *m);
#endif
