/** @file check_capabilities.c
 * @brief Closed operation signatures and MIR transfer capabilities.
 * No algebraic law or effect property follows from the existence of a call.
 */
#include "check_internal.h"
#include "primitive.h"
#include "plan.h"
#include <string.h>

typedef struct { const char *key, *op; } Operation;
static const Operation unary[] = {
    {"pos", "+"}, {"neg", "-"}, {"bitNot", "~"}, {"not", "!"}
};

/** @brief Each nominal layer must publish the operation. Only identity
 * preserves an arbitrary predicate without a separate closure proof. */
bool ckUnarySupported(Type *t, const char *op) {
    unsigned bit = primitiveUnaryBit(op);
    if (!bit || !t || t->kind != TY_BUILTIN) return false;
    while (t->scalarBase) {
        if (!(t->unaryOps & bit) || (t->edef->predicate && *op != '+')) return false;
        t = t->scalarParent;
    }
    if (*op == '!') return ttIs(t, "bool");
    if (*op == '~') return ttIsInteger(t);
    return ttIsNumeric(t);
}

/** @brief Consume prefix-only declarations. Plus and minus additionally
 * use the checked binary forwarding path. */
bool ckForwardUnary(Checker *c, FuncDef *m, Type *t) {
    unsigned bit = primitiveUnaryBit(m->name);
    if (!bit) return false;
    bool only = *m->name == '~' || *m->name == '!';
    if (!t->scalarBase || t->edef->modName != m->modName) {
        if (only) ctxErrorAt(m->ctx ? m->ctx : c->ctx, m->line, m->nameSpan, NULL,
                             "derive unary operators in the defining module of a scalar derived type");
        return only;
    }
    if (only && (t->unaryOps & bit))
        ctxErrorAt(m->ctx ? m->ctx : c->ctx, m->line, m->nameSpan, NULL,
                   "duplicate unary operator %s", m->name);
    t->unaryOps |= bit;
    return only;
}

static const Operation binary[] = {
    {"add", "+"}, {"sub", "-"}, {"mul", "*"}, {"div", "/"}, {"rem", "%"},
    {"eq", "=="}, {"ne", "!="}, {"lt", "<"}, {"le", "<="}, {"gt", ">"}, {"ge", ">="},
    {"bitAnd", "&"}, {"bitOr", "|"}, {"bitXor", "^"}, {"shl", "<<"}, {"shr", ">>"}
};

/** @brief A type procedure may ask for a capability before the normal signature
 * pass. Resolve the same candidate types in the declaration's scope without
 * altering the function, or inspecting its body. */
static CapabilityAnswer method(TypeTable *tt, Ctx *ctx, Type *type, const char *op) {
    StructDef *owner = operatorOwner(type);
    if (!owner) return CAP_NO;
    FuncDef *found = findOp(tt, type, op, type, NULL);
    if (!found) {
        for (size_t i = 0; i < owner->methods.len; ++i) {
            FuncDef *m = *(FuncDef **)vecAt(&owner->methods, i);
            if (strcmp(m->name, op) || m->params.len != 2) continue;
            Type *arg = (*(Param **)vecAt(&m->params, 1))->type;
            if (arg && arg->kind != TY_UNRESOLVED && !arg->applicationLine) continue;
            Type *rhs = ttQueryMember(tt, ctx, type, arg, m->line);
            if (!rhs || ttIsError(rhs)) return CAP_UNRESOLVED;
            if (ttEquals(ttBase(rhs), type)) { found = m; break; }
        }
    }
    if (!found || found->isPrivate || found->params.len != 2) return CAP_NO;
    Type *ret = ttQueryMember(tt, ctx, type, found->ret, found->line);
    if (!ret || ttIsError(ret)) return CAP_UNRESOLVED;
    return (isCmpOp(op) ? ttIs(ret, "bool") : ttEquals(ret, type)) ? CAP_YES : CAP_NO;
}

/** @brief Test the native and declared operations on two operands of the same type. */
static CapabilityAnswer binaryAnswer(TypeTable *tt, Ctx *ctx, Type *t, const char *op) {
    if (t->kind == TY_REF || t->kind == TY_ANY || t->kind == TY_DYN) return CAP_NO;
    if (isEqualityOp(op) && (cmpIsNative(t) || typeSupportsDerivedEquality(tt, t))) return CAP_YES;
    if (isBitOp(op)) {
        if (ttIsInteger(t)) return CAP_YES;
        if (!operatorOwner(t)) return CAP_NO;
    }
    if (ttIsNumeric(t)) return strcmp(op, "%") || ttIsInteger(t) ? CAP_YES : CAP_NO;
    CapabilityAnswer answer = method(tt, ctx, t, op);
    if (answer == CAP_NO && !strcmp(op, "!=")) return method(tt, ctx, t, "==");
    return answer;
}

/** @brief Can a sequence of live T values be shifted with a typed block
 * copy and the vacated bytes discarded?  This is stricter than copying a
 * single value: no stale references, positional metadata, protocol hooks
 * or nominal invariants may remain. Only opt in known representations.
 * Resolve fields in their defining scope after generic substitution. */
static bool plainCopyTree(TypeTable *tt, Ctx *ctx, Type *t, Vec *done, unsigned depth) {
    if (!t || t->forming || depth >= 32) return false;
    if (t->kind == TY_BUILTIN) return !t->scalarBase;
    if (t->kind == TY_ARRAY) return t->asize > 0 && plainCopyTree(tt, ctx, t->inner, done, depth + 1);
    if (t->kind != TY_STRUCT && t->kind != TY_GENERIC) return false;

    StructDef *sd = t->sdef;
    if (!sd || sd->reserved || sd->derived || sd->noCopy || sd->legacyValueCopy || sd->sharesStorage ||
        sd->buffer || sd->owning || sd->copyMethod || sd->cloneMethod ||
        sd->emptyMethod || sd->takeMethod || sd->swapMethod || sd->releaseMethod ||
        !sd->fields.len || ttIsViewType(t) || anLamSig(sd)) return false;
    for (size_t i = 0; i < done->len; ++i)
        if (*(Type **)vecAt(done, i) == t) return true;
    for (size_t i = 0; i < sd->methods.len; ++i)
        if ((*(FuncDef **)vecAt(&sd->methods, i))->checkedInvalidation) return false;
    for (size_t i = 0; i < sd->fields.len; ++i) {
        FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
        Type *field = ttQueryMember(tt, ctx, t, fd->type, fd->line);
        if (!plainCopyTree(tt, ctx, field, done, depth + 1)) return false;
    }
    *(Type **)vecPush(done) = t;
    return true;
}

/** @brief Answer operator queries locally and forward transfer queries to the active backend. */
CapabilityAnswer ckTypeCapability(TypeTable *tt, Ctx *ctx, void **cache, Type *type, const char *key) {
    if (!type || ttIsError(type) || ttHasParam(type) || type->forming) return CAP_UNRESOLVED;
    for (size_t j = 0; j < sizeof unary / sizeof *unary; ++j)
        if (!strcmp(key, unary[j].key)) return ckUnarySupported(type, unary[j].op) ? CAP_YES : CAP_NO;
    for (size_t j = 0; j < sizeof binary / sizeof *binary; ++j)
        if (!strcmp(key, binary[j].key)) return binaryAnswer(tt, ctx, type, binary[j].op);
    if (!strcmp(key, "order")) {
        const char *ops[] = {"<", "<=", ">", ">="};
        for (size_t i = 0; i < 4; ++i) {
            CapabilityAnswer a = binaryAnswer(tt, ctx, type, ops[i]);
            if (a != CAP_YES) return a;
        }
        return CAP_YES;
    }
    if (!strcmp(key, "plainCopy")) {
        Vec done;
        vecInit(&done, tt->arena, sizeof(Type *));
        if (!plainCopyTree(tt, ctx, type, &done, 0)) return CAP_NO;
        if (!tt->queryCapability) return CAP_YES;
    }
    return tt->queryCapability ? tt->queryCapability(tt, ctx, cache, type, key) : CAP_UNRESOLVED;
}

/** @brief Enforce the operator's declaring module even when an expression was specialized elsewhere. */
void ckOperatorAccess(Checker *c, FuncDef *caller, FuncDef *m, Expr *e) {
    if (!m->isPrivate) return;
    const char *scope = ttExpressionModule(e, caller ? caller->modName : c->tt->curModName);
    if (m->modName != scope)
        ckError(c, e->line, NULL, "operator %s is private to its declaring module", m->name);
}
