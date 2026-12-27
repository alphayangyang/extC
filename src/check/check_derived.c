/** @file check_derived.c
 * @brief Source-level evidence for nominal representation operations. */
#include "check_internal.h"
#include "plan.h"
#include <string.h>

/** @brief Check representation access and retain the original scope for replay after substitution. */
bool ckDerivedUse(Checker *c, Type *t, Expr *e, int line, DerivedUse use) {
    if (!c->tt->hasRestrictedValues && use != DERIVE_DISPLAY) return true;
    const char *scope = ttExpressionModule(e, c->curFunc ? c->curFunc->modName : c->tt->curModName);
    if (t && ttHasParam(t) && c->curFunc && funcTParams(c->curFunc) &&
        funcTParams(c->curFunc)->len) {
        RefCheck *rc = arenaAllocZero(c->arena, sizeof *rc);
        rc->isDerived = true;
        rc->derivedUse = use;
        rc->derivedScope = scope;
        rc->declType = t;
        rc->line = line;
        rc->func = c->curFunc;
        rc->ctx = c->ctx;
        *(RefCheck **)vecPush(&c->refChecks) = rc;
    }
    return ckConcreteUse(c, t, scope, line, use);
}

/** @brief Diagnose the first inaccessible or invalid component required by this operation. */
bool ckConcreteUse(Checker *c, Type *t, const char *scope, int line, DerivedUse use) {
    if (use == DERIVE_DISPLAY) {
        t = ttBase(t);
        if (c->ctx->mirTransfers && t && t->kind == TY_PARAM) return true;
        if (!isPrintable(t) || ttIs(t, "void")) {
            ckError(c, line, NULL, "cannot print a value of type `%s`", typeStr(c, t));
            return false;
        }
    }
    Type *bad = ttRestricted(c->tt, t, scope, use);
    if (!bad) return true;
    if (bad->edef && bad->valueDomain && ttOwnsRepresentation(bad->edef, scope)) {
        if (use == DERIVE_FOREIGN)
            ckError(c, line, "Pass the representation and validate it in a typed adapter.",
                    "raw storage cannot establish the constraint of '%s'", typeStr(c, bad));
        else
            ckError(c, line, "Supply a valid value or an explicit reset operation.",
                    "cannot zero-initialize '%s': zero is outside the value domain", typeStr(c, bad));
        return false;
    }
    const char *action = use == DERIVE_ZERO || use == DERIVE_STORAGE ? "implicitly zero-initialize" :
                         use == DERIVE_DISPLAY ? "automatically display" :
                         use == DERIVE_MATCH ? "match representation of" :
                         use == DERIVE_FOREIGN ? "expose to foreign code" :
                         (use == DERIVE_PACK || use == DERIVE_LITERAL) ? "construct" : "extract";
    ckError(c, line, "Use a public operation from the defining module.",
            "cannot %s `%s`: the representation is private", action, typeStr(c, bad));
    return false;
}

/** @brief A literal is an ordinary associated build-time call. Preserve the caller's
 * lexical scope and the original token so privacy, dependency recording,
 * effect checks and source locations agree with the explicit spelling. */
Type *ckParseLiteral(Checker *c, Type *target, Expr *site, Expr *token) {
    if (!token || (!target->scalarBase && !(target->sdef && target->sdef->derived))) return NULL;
    const Expr *number = exprNumberToken(token);
    if (!number && token->kind != EX_STR) return NULL;
    const char *name = number ? "numberLiteral" : "literal";
    StructDef *sd = operatorOwner(target);
    if (!sd) return NULL;
    for (size_t k = 0; k < sd->methods.len; ++k) {
        FuncDef *f = *(FuncDef **)vecAt(&sd->methods, k);
        if (!anIsAssoc(f) || strcmp(f->name, name)) continue;
        const char *owner = target->scalarBase ? target->edef->modName : target->sdef->modName;
        if (strcmp(owner ? owner : "", f->modName ? f->modName : "")) continue;
        bool fallible = f->ret && (isProtoType(f->ret, "option", 1) || isProtoType(f->ret, "result", 2));
        Type *product = fallible ? *(Type **)vecAt(&f->ret->targs, 0) : f->ret;
        if (!f->isComptime || f->params.len != 1 || !product || !ttEquals(product, target) ||
            !ttEquals((*(Param **)vecAt(&f->params, 0))->type, c->tSliceU8)) {
            ckError(c, site->line, "The parser must produce a checked value of its own type.",
                    "expected @comptime fn %s(s: slice<u8>) -> %s", name, typeStr(c, target));
            return ttError(c->tt);
        }
        if (number) {
            const char *raw = number->u.digits;
            if (number != token) raw = arenaPrintf(c->arena, "-%s", raw);
            token = exprAtUse(exprStrNew(c->arena, raw, token->line), token);
        }
        exprLiteralCall(c->arena, site, token, target, f, fallible);
        return checkExpr(c, site);
    }
    return NULL;
}

/** @brief Retain a checked projection so reference paths stay visible to MIR.
 * The representation slot is never a writable source-level place. */
Type *ckWrap(Checker *c, Type *target, Expr *site, Vec args, bool extract) {
    if (args.len != 1) {
        ckError(c, site->line, NULL, "expected one argument for '%s'", typeStr(c, target));
        return ttError(c->tt);
    }
    Expr *v = *(Expr **)vecAt(&args, 0);
    if (!extract) {
        Type *parsed = ckParseLiteral(c, target, site, v);
        if (parsed) return parsed;
    }
    if (!ckDerivedUse(c, target, site, site->line, extract ? DERIVE_UNPACK : DERIVE_PACK))
        return ttError(c->tt);
    exprRepresentation(c->arena, site, v, target, extract);
    return checkExpr(c, site);
}

/** @brief Verify an operator can be forwarded and construct its body from ordinary operations. */
bool ckForwardOperator(Checker *c, FuncDef *m, Type *type) {
    Ctx *ctx = m->ctx ? m->ctx : c->ctx;
    /* An explicit byte equality publishes one stable observation. The
     * pattern checker may use it without exposing the representation. */
    StructDef *sd = type->sdef;
    if (sd && sd->derived && sd->fields.len == 1 && !sd->typeParams.len &&
        isEqualityOp(m->name) && sd->modName == m->modName) {
        FieldDef *field = *(FieldDef **)vecAt(&sd->fields, 0);
        Type *t = ttResolve(c->tt, ctx, field->type, field->line, NULL);
        if (t && !t->mut && ttEquals(t, c->tSliceU8)) {
            astForwardOperator(c->arena, m, type, c->tBool, true);
            return true;
        }
    }
    if (!type->scalarParent || (!isArithOp(m->name) && !isCmpOp(m->name) && !isBitOp(m->name))) {
        ctxErrorAt(ctx, m->line, m->nameSpan, NULL,
                   "use requires a scalar derived type and an arithmetic, bitwise or comparison operator, or read-only bytes and equality");
        return false;
    }
    if (type->edef->modName != m->modName) {
        ctxErrorAt(ctx, m->line, m->nameSpan, NULL,
                   "derive operators in the module declaring %s", DN(type->edef));
        return false;
    }
    astForwardOperator(c->arena, m, type, c->tBool, isCmpOp(m->name));
    return true;
}
