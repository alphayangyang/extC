/**
 * @file constfold.c
 * @brief The constant evaluator: integer literals, names, arithmetic, and conversions.
 *
 * Two rules make this file different from a C constant folder:
 *
 *   * a literal adapts **by value** to the other operand (`u8(x) + 1` adds a `u8`);
 *   * there is no integer promotion, so the result wraps at its own width -- the same value the
 *     generated C produces under `-fwrapv` and the same value the checker promised.
 *
 * Every branch here mirrors a rule that already exists elsewhere: the arithmetic order is the
 * checker's, the wrapping is codegen's, and the trap messages are runtime text. A second answer
 * would make a length differ from the value the program computes.
 */
#include "constfold.h"

#include <stdio.h>
#include <string.h>

/** @brief One evaluated operand: its value, and whether it is still a bare literal. */
typedef struct {
    CxFoldValue v;
    bool        isLit; /**< The node was an `EX_INT`; a literal adapts to the other side. */
} CxVal;

static CxFold cxEval(const CxFoldEnv *env, Expr *e, CxVal *out);

/**
 * @brief Spell a builtin integer type.
 *
 * @param bits      Width.
 * @param isSigned  Signedness.
 * @return          A static string, or `?` for a width this file never produces.
 */
const char *cxIntTypeSpelling(int bits, bool isSigned) {
    switch (bits) {
        case 8:  return isSigned ? "i8"  : "u8";
        case 16: return isSigned ? "i16" : "u16";
        case 32: return isSigned ? "i32" : "u32";
        case 64: return isSigned ? "i64" : "u64";
        default: return "?";
    }
}

/**
 * @brief Build a type-only value.
 *
 * @param bits      Width.
 * @param isSigned  Signedness.
 * @return          The value with `v == 0` and the name filled in.
 */
static CxFoldValue cxTy(int bits, bool isSigned) {
    CxFoldValue t;
    t.v = 0;
    t.bits = bits;
    t.isSigned = isSigned;
    t.name = cxIntTypeSpelling(bits, isSigned);
    return t;
}

/**
 * @brief Default type of an integer literal: `i32`, else `i64`, else `u64`.
 *
 * @param ival  The literal as written.
 * @return      Its own type.
 */
static CxFoldValue cxLiteralType(long long ival) {
    if ((unsigned long long)ival > 9223372036854775807ULL) {
        CxFoldValue t = cxTy(64, false);
        t.v = (uint64_t)ival;
        return t;
    }
    if (ival < -2147483648LL || ival > 2147483647LL) {
        CxFoldValue t = cxTy(64, true);
        t.v = (uint64_t)ival;
        return t;
    }
    CxFoldValue t = cxTy(32, true);
    t.v = (uint64_t)ival;
    return t;
}

/**
 * @brief The inclusive range of an integer type, as the checker spells it.
 *
 * @param bits      Width.
 * @param isSigned  Signedness.
 * @param lo        Receives the signed lower bound (0 for unsigned).
 * @param hi        Receives the unsigned upper bound.
 */
static void cxIntRange(int bits, bool isSigned, long long *lo, unsigned long long *hi) {
    if (bits == 64) {
        *lo = isSigned ? (-9223372036854775807LL - 1) : 0;
        *hi = isSigned ? 9223372036854775807ULL : 18446744073709551615ULL;
        return;
    }
    if (isSigned) {
        *lo = -(1LL << (bits - 1));
        *hi = (1ULL << (bits - 1)) - 1;
        return;
    }
    *lo = 0;
    *hi = (1ULL << bits) - 1;
}

/**
 * @brief Build a failure result.
 *
 * @param status  What kind of failure.
 * @param line    Source line.
 * @param why     One short sentence; the caller owns the string.
 * @param help    A longer explanation, or NULL.
 * @return        The result.
 */
static CxFold cxFail(CxFoldStatus status, int line, const char *why, const char *help) {
    CxFold r;
    r.status = status;
    r.value = cxTy(32, true);
    r.why = why;
    r.help = help;
    r.line = line;
    return r;
}

/**
 * @brief Build a success result.
 *
 * @param line  Source line.
 * @param v     The value.
 * @return      The result.
 */
static CxFold cxOk(int line, CxFoldValue v) {
    CxFold r;
    r.status = CXF_OK;
    r.value = v;
    r.why = NULL;
    r.help = NULL;
    r.line = line;
    return r;
}

/**
 * @brief Build a type failure whose text is formatted in the caller's arena.
 *
 * @param env   Environment; its arena owns the text.
 * @param line  Source line.
 * @param fmt   Format string.
 * @param ...   Format arguments.
 * @return      The result.
 */
static CxFold cxTypeFail(const CxFoldEnv *env, int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    const char *why = "the arithmetic is ill-typed";
    if (n >= 0 && env && env->arena) {
        char *buf = (char *)arenaAlloc(env->arena, (size_t)n + 1);
        vsnprintf(buf, (size_t)n + 1, fmt, ap);
        why = buf;
    }
    va_end(ap);
    return cxFail(CXF_TYPE, line, why, NULL);
}

/**
 * @brief Split an integer type name into width and signedness.
 *
 * @param name      Type spelling.
 * @param bits      Receives the width.
 * @param isSigned  Receives signedness.
 * @return          `true` when the name is a builtin integer type.
 */
bool cxIntTypeName(const char *name, int *bits, bool *isSigned) {
    static const char *N[] = { "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", NULL };
    static const int   B[] = { 8, 16, 32, 64, 8, 16, 32, 64 };
    if (!name) return false;
    for (size_t i = 0; N[i]; i++) {
        if (strcmp(N[i], name) != 0) continue;
        if (bits) *bits = B[i];
        if (isSigned) *isSigned = (i < 4);
        return true;
    }
    return false;
}

/**
 * @brief Force a bit pattern to a type: truncate and sign-extend.
 *
 * @param v         Raw value.
 * @param bits      Target width.
 * @param isSigned  Target signedness.
 * @return          `v` normalized to the type.
 */
uint64_t cxNormalizeValue(uint64_t v, int bits, bool isSigned) {
    if (bits >= 64) return v;
    uint64_t mask = (1ULL << bits) - 1;
    v &= mask;
    if (isSigned) {
        uint64_t signBit = 1ULL << (bits - 1);
        if (v & signBit) v |= ~mask;   /* sign-extend the top bit */
    }
    return v;
}

/**
 * @brief Tell whether a value converts to a target type losslessly.
 *
 * @param from      Source type.
 * @param bits      Target width.
 * @param isSigned  Target signedness.
 * @return          `true` when the conversion is implicit.
 */
bool cxCanWidenTo(const CxFoldValue *from, int bits, bool isSigned) {
    if (!from) return false;
    if (from->bits == bits && from->isSigned == isSigned) return true;
    if (from->isSigned == isSigned) return from->bits <= bits;
    if (!from->isSigned && isSigned) return from->bits < bits;
    return false;   /* signed -> unsigned is never lossless */
}

/**
 * @brief Tell whether an integer literal fits a type by value.
 *
 * @param value     The literal's value, as written.
 * @param bits      Target width.
 * @param isSigned  Target signedness.
 * @return          `true` when the value is in range.
 */
bool cxLiteralFitsInt(uint64_t value, int bits, bool isSigned) {
    return value <= (UINT64_MAX >> (64 - bits + isSigned));
}

/**
 * @brief Tell whether an operator is one of `+ - * / % & | ^`.
 *
 * @param op  Spelling.
 * @return    `true` for the operators folded here.
 */
static bool cxIsPlainOp(const char *op) {
    return strcmp(op, "+") == 0 || strcmp(op, "-") == 0 || strcmp(op, "*") == 0 ||
           strcmp(op, "/") == 0 || strcmp(op, "%") == 0 || strcmp(op, "&") == 0 ||
           strcmp(op, "|") == 0 || strcmp(op, "^") == 0;
}

/**
 * @brief Tell whether an operator is a shift.
 *
 * @param op  Spelling.
 * @return    `true` for `<<` and `>>`.
 */
static bool cxIsShiftOp(const char *op) { return strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0; }

/**
 * @brief Detect overflow of `a + b` in `long long`, computing `r` only when it is safe.
 *
 * @param a      Left value.
 * @param b      Right value.
 * @param r      Receives the sum when there is no overflow.
 * @return       `true` when the sum does not fit `long long`.
 */
static bool cxAddOver(long long a, long long b, long long *r) {
    if (b > 0 && a > 9223372036854775807LL - b) return true;
    if (b < 0 && a < (-9223372036854775807LL - 1) - b) return true;
    *r = a + b;
    return false;
}

/**
 * @brief Detect overflow of `a - b` in `long long`.
 *
 * @param a      Left value.
 * @param b      Right value.
 * @param r      Receives the difference when there is no overflow.
 * @return       `true` when the difference does not fit `long long`.
 */
static bool cxSubOver(long long a, long long b, long long *r) {
    if (b < 0 && a > 9223372036854775807LL + b) return true;
    if (b > 0 && a < (-9223372036854775807LL - 1) + b) return true;
    *r = a - b;
    return false;
}

/**
 * @brief Detect overflow of `a * b` in `long long`.
 *
 * @param a      Left value.
 * @param b      Right value.
 * @param r      Receives the product when there is no overflow.
 * @return       `true` when the product does not fit `long long`.
 */
static bool cxMulOver(long long a, long long b, long long *r) {
    if (a == 0 || b == 0) { *r = 0; return false; }
    if (a > 0 && b > 0 && a > 9223372036854775807LL / b) return true;
    if (a > 0 && b < 0 && b < (-9223372036854775807LL - 1) / a) return true;
    if (a < 0 && b > 0 && a < (-9223372036854775807LL - 1) / b) return true;
    if (a < 0 && b < 0 && a < 9223372036854775807LL / b) return true;
    *r = a * b;
    return false;
}

/**
 * @brief Report the two-literal overflow the checker reports, in the same order.
 *
 * Two integer **literals** and `+ - *` are folded by C's own constant folding, which gcc rejects
 * under `-Werror` when the intermediate value does not fit. The checker reports that at the source
 * line; this copy keeps the parser from producing a length the checker would have rejected.
 *
 * @param e  The `EX_BIN` node.
 * @return   A failure result, or `CXF_OK` when nothing is wrong.
 */
static CxFold cxCheckLiteralOverflow(Expr *e) {
    const char *op = e->u.bin.op;
    if (strcmp(op, "+") != 0 && strcmp(op, "-") != 0 && strcmp(op, "*") != 0)
        return cxOk(e->line, cxTy(32, true));
    if (e->u.bin.left->kind != EX_INT || e->u.bin.right->kind != EX_INT)
        return cxOk(e->line, cxTy(32, true));
    CxFoldValue lt = cxLiteralType(e->u.bin.left->u.ival);
    CxFoldValue rt = cxLiteralType(e->u.bin.right->u.ival);
    if (lt.bits != rt.bits || lt.isSigned != rt.isSigned) return cxOk(e->line, cxTy(32, true));

    long long lo;
    unsigned long long hi;
    cxIntRange(lt.bits, lt.isSigned, &lo, &hi);
    long long a = e->u.bin.left->u.ival;
    long long b = e->u.bin.right->u.ival;
    long long r = 0;
    bool over = false;
    if (op[0] == '+') over = cxAddOver(a, b, &r);
    else if (op[0] == '-') over = cxSubOver(a, b, &r);
    else over = cxMulOver(a, b, &r);
    if (!over && (r < lo ||
                  (r >= 0 && hi <= 9223372036854775807ULL && (unsigned long long)r > hi)))
        over = true;
    if (!over) return cxOk(e->line, cxTy(32, true));

    CxFold fail = cxFail(CXF_TYPE, e->line, "the constant overflows its type",
                         "a constant that does not fit its type is reported here, not left to the C"
                         " compiler: it folds the expression and rejects the overflow");
    fail.value = lt;
    return fail;
}

/**
 * @brief Resolve the result type of a non-shift integer operator, following the checker's order.
 *
 * The order is the rule: a literal side adapts to the other side, then equal types, then the
 * widening direction, and only then is there no answer. Because the two-literal case is already a
 * literal-to-literal adaptation, `1 + 2` is `i32` here exactly as it is in the checker.
 *
 * @param env  Environment, for diagnostic strings.
 * @param e    The `EX_BIN` node; the operator is only used for the message.
 * @param l    Left operand.
 * @param r    Right operand.
 * @param out  Receives the common type.
 * @return     `CXF_OK`, or `CXF_TYPE` with `why` filled in.
 */
static CxFold cxCommonType(const CxFoldEnv *env, Expr *e, const CxVal *l, const CxVal *r,
                           CxFoldValue *out) {
    if (l->isLit) {
        if (!cxLiteralFitsInt(l->v.v, r->v.bits, r->v.isSigned))
            return cxTypeFail(env, e->line, "literal does not fit in `%s`", r->v.name);
        *out = r->v;
        return cxOk(e->line, r->v);
    }
    if (r->isLit) {
        if (!cxLiteralFitsInt(r->v.v, l->v.bits, l->v.isSigned))
            return cxTypeFail(env, e->line, "literal does not fit in `%s`", l->v.name);
        *out = l->v;
        return cxOk(e->line, l->v);
    }
    if (l->v.bits == r->v.bits && l->v.isSigned == r->v.isSigned) {
        *out = l->v;
        return cxOk(e->line, l->v);
    }
    if (cxCanWidenTo(&l->v, r->v.bits, r->v.isSigned)) {
        *out = r->v;
        return cxOk(e->line, r->v);
    }
    if (cxCanWidenTo(&r->v, l->v.bits, l->v.isSigned)) {
        *out = l->v;
        return cxOk(e->line, l->v);
    }
    return cxTypeFail(env, e->line, "`%s` and `%s` have no common type for `%s`",
                      l->v.name, r->v.name, e->u.bin.op);
}

/**
 * @brief Fold one `EX_BIN` node.
 *
 * @param env  Environment.
 * @param e    The node.
 * @param out  Receives the value.
 * @return     The result.
 */
static CxFold cxBin(const CxFoldEnv *env, Expr *e, CxVal *out) {
    const char *op = e->u.bin.op;
    if (!cxIsPlainOp(op) && !cxIsShiftOp(op))
        return cxFail(CXF_NOT_CONST, e->line,
                      arenaPrintf(env->arena,
                                  "operator `%s` is not evaluated before the program runs", op),
                      NULL);

    CxVal l, r;
    CxFold f = cxEval(env, e->u.bin.left, &l);
    if (f.status != CXF_OK) return f;
    f = cxEval(env, e->u.bin.right, &r);
    if (f.status != CXF_OK) return f;

    /* Two literals and `+ - *`: the checker rejects the overflow before any operand adaptation. */
    if (op[0] == '+' || op[0] == '-' || op[0] == '*') {
        CxFold over = cxCheckLiteralOverflow(e);
        if (over.status != CXF_OK) return over;
    }

    CxFoldValue ty;
    if (cxIsShiftOp(op)) {
        /* The count's bound is the **left operand's** width, and a literal count out of range is
         * reported before the common type is resolved -- the checker's order. */
        if (e->u.bin.right->kind == EX_INT) {
            long long cnt = e->u.bin.right->u.ival;
            if (cnt < 0 || cnt >= l.v.bits)
                return cxTypeFail(env, e->line, "shift count %lld does not fit in `%s` (width %d)",
                                  cnt, l.v.name, l.v.bits);
        }
        CxFold ct = cxCommonType(env, e, &l, &r, &ty);
        if (ct.status != CXF_OK) return ct;
        long long cnt = (e->u.bin.right->kind == EX_INT) ? e->u.bin.right->u.ival
                                                         : (long long)r.v.v;
        if (cnt < 0 || cnt >= l.v.bits)
            return cxFail(CXF_TRAP, e->line, "shift count out of range", NULL);
        uint64_t raw;
        if (op[0] == '<') {
            raw = l.v.v << (uint64_t)cnt;
        } else if (l.v.isSigned) {
            raw = (uint64_t)((int64_t)l.v.v >> (uint64_t)cnt);
        } else {
            raw = l.v.v >> (uint64_t)cnt;
        }
        out->v = ty;
        out->v.v = cxNormalizeValue(raw, ty.bits, ty.isSigned);
        out->isLit = false;
        return cxOk(e->line, out->v);
    }

    CxFold ct = cxCommonType(env, e, &l, &r, &ty);
    if (ct.status != CXF_OK) return ct;

    if (op[0] == '/' || op[0] == '%') {
        uint64_t q;
        if (l.v.isSigned) {
            int64_t a = (int64_t)l.v.v;
            int64_t b = (int64_t)r.v.v;
            if (b == 0) return cxFail(CXF_TRAP, e->line, "division by zero", NULL);
            if (a == (-9223372036854775807LL - 1) && b == -1)
                return cxFail(CXF_TRAP, e->line, "integer overflow in division", NULL);
            q = (uint64_t)(op[0] == '/' ? a / b : a % b);
        } else {
            uint64_t a = l.v.v;
            uint64_t b = r.v.v;
            if (b == 0) return cxFail(CXF_TRAP, e->line, "division by zero", NULL);
            q = (op[0] == '/' ? a / b : a % b);
        }
        /* The left operand chooses the carrier. MIR truncates exactly once,
         * to the result type, which may be wider than the left operand. */
        out->v = ty;
        out->v.v = cxNormalizeValue(q, ty.bits, ty.isSigned);
        out->isLit = false;
        return cxOk(e->line, out->v);
    }

    uint64_t raw;
    switch (op[0]) {
        case '+': raw = l.v.v + r.v.v; break;
        case '-': raw = l.v.v - r.v.v; break;
        case '*': raw = l.v.v * r.v.v; break;
        case '&': raw = l.v.v & r.v.v; break;
        case '|': raw = l.v.v | r.v.v; break;
        case '^': raw = l.v.v ^ r.v.v; break;
        default:
            return cxFail(CXF_NOT_CONST, e->line, "the operator is not folded here", NULL);
    }
    out->v = ty;
    out->v.v = cxNormalizeValue(raw, ty.bits, ty.isSigned);
    out->isLit = false;
    return cxOk(e->line, out->v);
}

/**
 * @brief Fold an integer conversion (`i64(x)`).
 *
 * A widening conversion re-types the value; a narrowing one keeps the runtime check and reports a
 * trap instead of a silently truncated length.
 *
 * @param env  Environment.
 * @param e    The `EX_CONV` node.
 * @param out  Receives the value.
 * @return     The result.
 */
static CxFold cxConv(const CxFoldEnv *env, Expr *e, CxVal *out) {
    int bits = 0;
    bool isSigned = false;
    Type *base = e->u.conv.type ? e->u.conv.type->scalarBase : NULL;
    if (!cxIntTypeName(base ? base->name : e->u.conv.typeName, &bits, &isSigned))
        return cxFail(CXF_NOT_CONST, e->line, "the conversion is not to an integer type", NULL);
    CxVal in;
    CxFold f = cxEval(env, e->u.conv.operand, &in);
    if (f.status != CXF_OK) return f;
    out->v = cxTy(bits, isSigned);
    out->isLit = false;
    if (base || cxCanWidenTo(&in.v, bits, isSigned)) {
        out->v.v = cxNormalizeValue(in.v.v, bits, isSigned);
        return cxOk(e->line, out->v);
    }
    if (isSigned) {
        int64_t v = (int64_t)in.v.v;
        long long lo;
        unsigned long long hi;
        cxIntRange(bits, true, &lo, &hi);
        if (bits < 64 && (v < lo || v > (int64_t)hi))
            return cxFail(CXF_TRAP, e->line, "value does not fit in the target type", NULL);
    } else {
        uint64_t v = in.v.v;
        long long lo;
        unsigned long long hi;
        cxIntRange(bits, false, &lo, &hi);
        if (bits < 64 && v > hi)
            return cxFail(CXF_TRAP, e->line, "value does not fit in the target type", NULL);
    }
    out->v.v = cxNormalizeValue(in.v.v, bits, isSigned);
    return cxOk(e->line, out->v);
}

/**
 * @brief Evaluate one expression into a value or a reason.
 *
 * @param env  Environment.
 * @param e    The node.
 * @param out  Receives the value when the call succeeds.
 * @return     The result.
 */
static CxFold cxEval(const CxFoldEnv *env, Expr *e, CxVal *out) {
    if (!e) return cxFail(CXF_NOT_CONST, 0, "there is no expression here", NULL);
    switch (e->kind) {
        case EX_INT:
            out->v = cxLiteralType(e->u.ival);
            out->isLit = true;
            return cxOk(e->line, out->v);
        case EX_IDENT: {
            CxFoldValue v;
            const char *why = NULL;
            if (!env || !env->lookup || !env->lookup(env->ctx, e, &v, &why))
                return cxFail(CXF_NOT_CONST, e->line,
                              why ? why : "the name is not a compile-time constant", NULL);
            out->v = v;
            out->isLit = false;
            return cxOk(e->line, v);
        }
        case EX_UN: {
            CxVal in;
            CxFold f = cxEval(env, e->u.un.operand, &in);
            if (f.status != CXF_OK) return f;
            uint64_t raw;
            if (strcmp(e->u.un.op, "-") == 0) raw = (uint64_t)0 - in.v.v;
            else if (!strcmp(e->u.un.op, "+")) raw = in.v.v;
            else if (strcmp(e->u.un.op, "~") == 0) raw = ~in.v.v;
            else
                return cxFail(CXF_NOT_CONST, e->line,
                              "this operator is not applied before the program runs", NULL);
            out->v = in.v;
            out->v.v = cxNormalizeValue(raw, in.v.bits, in.v.isSigned);
            out->isLit = false;
            return cxOk(e->line, out->v);
        }
        case EX_BIN: return cxBin(env, e, out);
        case EX_CONV: return cxConv(env, e, out);
        case EX_FLOAT:
            return cxFail(CXF_NOT_CONST, e->line,
                          "a floating-point value is not an integer constant", NULL);
        default:
            return cxFail(CXF_NOT_CONST, e->line,
                          "this expression is not made only of integer constants", NULL);
    }
}

/**
 * @brief Evaluate an integer constant expression.
 *
 * @param env  Name resolution and the arena for diagnostic strings.
 * @param e    The expression; must not be NULL.
 * @return     The value, or the reason there is none.
 */
CxFold cxFoldExpr(const CxFoldEnv *env, Expr *e) {
    CxVal v;
    CxFold r = cxEval(env, e, &v);
    if (r.status == CXF_OK) r.value = v.v;
    if (r.line == 0 && e) r.line = e->line;
    return r;
}

/** @brief Check literal fit or lossless widening before publishing a typed word for an array bound. */
bool cxDeclaredWord(const GlobalDef *g, const Type *ann, CxFold f, CxFoldValue *out) {
    if (!g || !g->isConst || g->mut || !g->init || f.status != CXF_OK) return false;
    if (!ann) {
        *out = f.value;
        return true;
    }
    int bits;
    bool sign;
    if ((ann->kind != TY_UNRESOLVED && ann->kind != TY_BUILTIN) ||
        !cxIntTypeName(ann->name, &bits, &sign)) return false;
    Expr *init = g->init;
    if (init->kind == EX_INT) {
        if (!cxLiteralFitsInt(init->u.ival, bits, sign)) return false;
    } else if (sign && init->kind == EX_UN && !strcmp(init->u.un.op, "-") &&
               init->u.un.operand->kind == EX_INT) {
        if ((uint64_t)init->u.un.operand->u.ival > (UINT64_C(1) << (bits - 1))) return false;
    } else if (!cxCanWidenTo(&f.value, bits, sign)) return false;
    *out = cxTy(bits, sign);
    out->v = cxNormalizeValue(f.value.v, bits, sign);
    return true;
}

/** @brief Follow normal comparison conversions, including a literal that fits
 * the opposite operand. Compare the full word without converting via float. */
static bool cxIntegerTest(const CxFoldEnv *env, Expr *e, bool *out) {
    Expr *x = e->u.bin.left, *y = e->u.bin.right;
    CxFold l = cxFoldExpr(env, x), r = cxFoldExpr(env, y);
    if (l.status != CXF_OK || r.status != CXF_OK) return false;
    CxFoldValue a = l.value, b = r.value;
    if (!cxCanWidenTo(&a, b.bits, b.isSigned) && !cxCanWidenTo(&b, a.bits, a.isSigned) &&
        !(x->kind == EX_INT && cxLiteralFitsInt(x->u.ival, b.bits, b.isSigned)) &&
        !(y->kind == EX_INT && cxLiteralFitsInt(y->u.ival, a.bits, a.isSigned))) return false;
    bool negA = a.isSigned && (int64_t)a.v < 0;
    bool negB = b.isSigned && (int64_t)b.v < 0;
    bool lt = negA != negB ? negA : a.v < b.v;
    bool eq = negA == negB && a.v == b.v;
    const char *op = e->u.bin.op;
    if (!strcmp(op, "==")) *out = eq;
    else if (!strcmp(op, "!=")) *out = !eq;
    else if (!strcmp(op, "<")) *out = lt;
    else if (!strcmp(op, "<=")) *out = lt || eq;
    else if (!strcmp(op, ">")) *out = !lt && !eq;
    else if (!strcmp(op, ">=")) *out = !lt;
    else return false;
    return true;
}

/** @brief Both operands of a static argument must themselves be constants.
 * Erasing a boolean expression must never erase an unchecked run-time call. */
bool cxFoldBoolean(const CxFoldEnv *env, CxFlagLookup name, Expr *e, bool *out) {
    if (!e) return false;
    if (e->kind == EX_BOOL) {
        *out = e->u.bval;
        return true;
    }
    if (e->kind == EX_IDENT && !e->typeArg) return name(env->ctx, e, out);
    if (e->kind == EX_UN && !strcmp(e->u.un.op, "!")) {
        if (!cxFoldBoolean(env, name, e->u.un.operand, out)) return false;
        *out = !*out;
        return true;
    }
    if (e->kind != EX_BIN) return false;
    const char *op = e->u.bin.op;
    bool both = !strcmp(op, "&&"), either = !strcmp(op, "||");
    bool equal = !strcmp(op, "==") || !strcmp(op, "!=");
    bool x, y;
    if ((both || either || equal) && cxFoldBoolean(env, name, e->u.bin.left, &x)) {
        if (!cxFoldBoolean(env, name, e->u.bin.right, &y)) return false;
        if (both) *out = x && y;
        else if (either) *out = x || y;
        else *out = (x == y) == !strcmp(op, "==");
        return true;
    }
    if (!equal && strcmp(op, "<") && strcmp(op, ">") && strcmp(op, "<=") && strcmp(op, ">="))
        return false;
    return cxIntegerTest(env, e, out);
}

/** @brief Integer subtrees use the same evaluator as fixed array lengths. */
const char *cxStaticNumber(const CxFoldEnv *env, Expr *e, long double *out) {
    if (!e) return "missing constant";
    if (e->kind == EX_BOOL) {
        *out = e->u.bval;
        return NULL;
    }
    Type *scalar = e->type && e->type->scalarBase ? e->type->scalarBase : e->type;
    const char *type = scalar && scalar->kind == TY_BUILTIN ? scalar->name : NULL;
    if (e->kind == EX_INT || cxIntTypeName(type, NULL, NULL)) {
        CxFold f = cxFoldExpr(env, e);
        if (f.status != CXF_OK) return f.why ? f.why : "unsupported integer constant";
        *out = f.value.isSigned ? (long double)(int64_t)f.value.v : (long double)f.value.v;
        return NULL;
    }
    if (e->kind == EX_FLOAT) *out = e->u.fval;
    else if (e->kind == EX_CONV || e->kind == EX_UN) {
        bool cast = e->kind == EX_CONV;
        const char *error = cxStaticNumber(env, cast ? e->u.conv.operand : e->u.un.operand, out);
        if (error) return error;
        if (!cast) {
            if (!strcmp(e->u.un.op, "-")) *out = -*out;
            else if (!strcmp(e->u.un.op, "!")) *out = !*out;
            else if (strcmp(e->u.un.op, "+")) return "unsupported unary operator";
        }
    } else if (e->kind == EX_BIN) {
        const char *op = e->u.bin.op;
        long double x, y;
        const char *error = cxStaticNumber(env, e->u.bin.left, &x);
        if (error) return error;
        if ((!strcmp(op, "&&") && !x) || (!strcmp(op, "||") && x)) {
            *out = !!x;
            return NULL;
        }
        error = cxStaticNumber(env, e->u.bin.right, &y);
        if (error) return error;
        if (!strcmp(op, "&&") || !strcmp(op, "||")) *out = !!y;
        else if (!strcmp(op, "==")) *out = x == y;
        else if (!strcmp(op, "!=")) *out = x != y;
        else if (!strcmp(op, "<")) *out = x < y;
        else if (!strcmp(op, ">")) *out = x > y;
        else if (!strcmp(op, "<=")) *out = x <= y;
        else if (!strcmp(op, ">=")) *out = x >= y;
        else if (!strcmp(op, "+")) *out = x + y;
        else if (!strcmp(op, "-")) *out = x - y;
        else if (!strcmp(op, "*")) *out = x * y;
        else if (!strcmp(op, "/") && y) *out = x / y;
        else return "unsupported scalar constant operation";
    } else return "expected a static scalar expression";
    if (type && !strcmp(type, "f32")) *out = (float)*out;
    else if (type && !strcmp(type, "f64")) *out = (double)*out;
    return NULL;
}
