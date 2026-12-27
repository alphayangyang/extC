#ifndef EXTC_CHECKED_MIR_H
#define EXTC_CHECKED_MIR_H
#include "ast.h"
#include "types.h"
#include "mir.h"
#include "origins.h"

/** @brief Lower a concrete shape without manufacturing a user expression. */
MirTypeId mirQueryType(TypeTable *tt, Ctx *ctx, MirModule *m, Type *t);
/** @brief Intern a concrete type in a query module for compile-time capability checks. */
CapabilityAnswer mirQueryCapability(TypeTable *tt, Ctx *ctx, void **cache, Type *t, const char *key);
/** @brief Normalize a checked static initializer without running user code. */
typedef const MirDecl *(*MirStaticTarget)(void *context, Expr *init);
const char *mirFoldStatic(MirModule *m, MirTypeId id, Expr *init, MirConstant *out,
                          MirStaticTarget target, void *context);
/** @brief Assemble a separate native program for all checked build-time calls. */
bool mirLowerRunner(Arena *arena, TypeTable *tt, Module *m, Ctx *ctx, MirModule *unit, MirOrigins *origins);
/** @brief Lower a checked module with optional placement comparison data. */
bool mirLower(Arena *arena, TypeTable *tt, Module *m, const char *path, MirModule *unit, MirOrigins *origins, bool comparePlan);
#endif
