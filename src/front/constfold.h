/**
 * @file constfold.h
 * @brief A constant evaluator for integer expressions, shared by the parser and later passes.
 *
 * The parser needs the value of a fixed array's length before any type exists, and a module-level
 * `const` may be initialized by an expression (`const N: i64 = 1 + 2`). This file is that one
 * evaluator: the caller supplies how a name is looked up and gets back either a value or a reason.
 *
 * It mirrors the checking rules rather than inventing a second set: literals adapt to the other
 * operand, there is no integer promotion, and a value wraps at its own width. The evaluator is
 * therefore also the future entry point for a `@comptime` argument, which is why it is a separate
 * file instead of a parser helper.
 */
#ifndef EXTC_CONSTFOLD_H
#define EXTC_CONSTFOLD_H

#include <stdbool.h>
#include <stdint.h>

#include "ast.h"
#include "base.h"

/**
 * @brief A compile-time integer: its value, its width, and its signedness.
 *
 * `v` is normalized to the type: the low `bits` bits are the value, sign-extended when
 * `isSigned`. Keeping the width next to the value is what lets the evaluator reproduce the
 * language's arithmetic (no promotion, wrap at the width) instead of C's.
 */
typedef struct {
    uint64_t    v;        /**< Bits, normalized to the type. */
    int         bits;     /**< 8, 16, 32, or 64. */
    bool        isSigned; /**< True for `i8`..`i64`. */
    const char *name;     /**< The type's spelling (`i32`), for diagnostics; may be NULL. */
} CxFoldValue;

/**
 * @brief What the evaluator may ask about a name.
 *
 * A callback, not a table: the parser looks names up in its own `const` list, and a later pass
 * can answer from a load-time table without this file knowing about either.
 */
typedef struct {
    /**
     * @brief Resolve one identifier to a compile-time value.
     *
     * @param ctx   Opaque caller state (the parser, a table).
     * @param name  Identifier node, including its source spelling and resolved identity.
     * @param out   Receives the value when the call returns `true`.
     * @param why   Receives a short reason when the name is known but not usable.
     * @return      `true` when `out` holds a value.
     */
    bool (*lookup)(void *ctx, const Expr *name, CxFoldValue *out, const char **why);
    void *ctx;          /**< Passed back to `lookup`. */
    Arena *arena;       /**< Owns the strings this file puts into diagnostics. */
} CxFoldEnv;

/** @brief Why a fold did not produce a value. */
typedef enum {
    CXF_OK,        /**< `value` is valid. */
    CXF_NOT_CONST, /**< The expression is not a constant expression; `why` says what stopped it. */
    CXF_TRAP,      /**< It is constant, but evaluating it would trap; `why` is the trap message. */
    CXF_TYPE       /**< The arithmetic is ill-typed; `why` explains (`literal does not fit`, ...). */
} CxFoldStatus;

/** @brief Result of one evaluation. */
typedef struct {
    CxFoldStatus status;
    CxFoldValue  value; /**< Valid only when `status == CXF_OK`. */
    const char  *why;   /**< One short sentence; NULL for `CXF_OK`. */
    const char  *help;  /**< An optional longer explanation; may be NULL. */
    int          line;  /**< Source line of the outermost expression. */
} CxFold;

/**
 * @brief Spell one of the eight integer types.
 *
 * @param bits      Width.
 * @param isSigned  Signedness.
 * @return          A static string (`i8`..`u64`), or `?` for a width this file never produces.
 */
const char *cxIntTypeSpelling(int bits, bool isSigned);

/**
 * @brief Split an integer type name into width and signedness.
 *
 * @param name      Type spelling as written (`i8`..`u64`).
 * @param bits      Receives the width.
 * @param isSigned  Receives signedness.
 * @return          `true` when the name is one of the eight integer types.
 */
bool cxIntTypeName(const char *name, int *bits, bool *isSigned);

/**
 * @brief Force a bit pattern to a type: truncate and sign-extend.
 *
 * @param v         Raw value.
 * @param bits      Target width.
 * @param isSigned  Target signedness.
 * @return          `v` normalized to the type.
 */
uint64_t cxNormalizeValue(uint64_t v, int bits, bool isSigned);

/**
 * @brief Tell whether `from` converts to the target type losslessly.
 *
 * The same rule the checker applies: the sign is kept and the width may only grow; an unsigned
 * value fits a wider signed type, a signed one never fits an unsigned type.
 *
 * @param from      Source type.
 * @param bits      Target width.
 * @param isSigned  Target signedness.
 * @return          `true` when the conversion is implicit.
 */
bool cxCanWidenTo(const CxFoldValue *from, int bits, bool isSigned);

/**
 * @brief Tell whether an integer literal fits a type by value.
 *
 * @param value     Unsigned magnitude of an EX_INT token. Minus is a separate operator.
 * @param bits      Target width.
 * @param isSigned  Target signedness.
 * @return          `true` when the value is in range.
 */
bool cxLiteralFitsInt(uint64_t value, int bits, bool isSigned);

/**
 * @brief Evaluate an integer constant expression.
 *
 * Supported leaves are integer literals and names the environment resolves; supported operators
 * are `+ - * / % & | ^ << >>`, unary `-` and `~`, and integer conversions. Anything else --
 * floats, calls, comparisons, field access -- comes back as `CXF_NOT_CONST`, because the caller
 * needs to know why rather than get a guess.
 *
 * @param env  Name resolution and the arena for diagnostic strings.
 * @param e    The expression; must not be NULL.
 * @return     The value, or the reason there is none.
 */
CxFold cxFoldExpr(const CxFoldEnv *env, Expr *e);

/** @brief Closed boolean arguments share the integer fold environment. */
typedef bool (*CxFlagLookup)(void *ctx, Expr *id, bool *out);
/** @brief Fold a closed expression without evaluating host procedures. */
bool cxFoldBoolean(const CxFoldEnv *env, CxFlagLookup name, Expr *e, bool *out);

/** @brief Apply the written builtin integer annotation before a named value is reused. */
bool cxDeclaredWord(const GlobalDef *g, const Type *ann, CxFold f, CxFoldValue *out);
/** @brief Evaluate a checked numeric or boolean initializer, returning NULL on success. */
const char *cxStaticNumber(const CxFoldEnv *env, Expr *e, long double *out);

#endif /* EXTC_CONSTFOLD_H */
