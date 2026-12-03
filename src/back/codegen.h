/**
 * @file codegen.h
 * @brief C code generation: turn a checked module into C source text.
 *
 * The pass infers no types of its own -- every decision it needs has already
 * been recorded on the tree by the checker.
 */
#ifndef EXTC_CODEGEN_H
#define EXTC_CODEGEN_H

#include "ast.h"
#include "base.h"
#include "types.h"

/**
 * @brief Translate a checked module into C source and append it to `out`.
 *
 * @param ctx       Diagnostic context; it also holds the path used by `#line`.
 * @param arena     Arena that backs everything the generator allocates.
 * @param tt        Type table; it also holds the generic instances whose
 *                  monomorphized code is emitted here.
 * @param m         The checked module.
 * @param lineMap   Emit `#line` directives so C compiler diagnostics point back
 *                  at the `.extc` line the code came from.
 * @param out       Buffer the C text is appended to.
 * @return          `false` when generation recorded an error in `ctx`.
 */
bool generateC(Ctx *ctx, Arena *arena, TypeTable *tt, Module *m, bool lineMap, Buf *out);

/**
@brief Append every `inline_c` body and file-level C block as length-prefixed records.

Used by `--dump-c-bodies`, which `tools/check_inline_c.py` reads. The format is documented
next to the implementation; the signatures are generated here because only the generator
knows how a type is spelled in C.

@param ctx    Diagnostic context.
@param arena  Arena for the generator state.
@param tt     Type table.
@param m      The checked module.
@param out    Receives the records.
*/
void dumpCBodies(Ctx *ctx, Arena *arena, TypeTable *tt, Module *m, Buf *out);

#endif /* EXTC_CODEGEN_H */
