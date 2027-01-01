/** @file semantic_image.h
 * @brief Local, pre-resolution declaration images for the standard library. */
#ifndef EXTC_SEMANTIC_IMAGE_H
#define EXTC_SEMANTIC_IMAGE_H
#include "ast.h"
#define SDK_AST_MAGIC "!extc-ast-v5\n"
/** @brief Encode an unbound standard module for host SDK publication. */
int sdkWrite(Ctx *ctx, Module *m);
/** @brief Verify and reconstruct a standard module in the importing arena. */
bool sdkRead(Ctx *ctx, Module *m);
#endif
