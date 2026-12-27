#include "emit_internal.h"

/* %a round-trips finite values, but its inf/nan spellings are not C constants. */
/** @brief Preserve finite and nonfinite values in C literal form. */
void mcEmitRealLiteral(Buf *out, double value) {
    if (isnan(value)) bufPuts(out, "__builtin_nan(\"\")");
    else if (isinf(value)) bufPuts(out, signbit(value) ? "-__builtin_inf()" : "__builtin_inf()");
    else bufPrintf(out, "%a", value);
}

/** @brief Emit a value expression for a supported MIR instruction. */
bool mcExpression(Buf *out, MirModule *m, MirInst *i, const char *type,
                       const char *loc, const char *arena, const char **terms, OperandPlan *plan) {
    switch (i->opcode) {
    case MIR_SCALAR:
        if (mirType(m, i->typeId)->kind == MT_FUNCTION && i->data.function) {
            bufPrintf(out, "&extc_target%zu", i->data.function - 1);
            break;
        }
        if (mirType(m, i->typeId)->kind != MT_STREAM) return false;
        bufPrintf(out, "%lld", (long long)i->data.integer);
        break;
    case MIR_NULL:
        if (!mirType(m, i->typeId)->nullable) return false;
        bufPuts(out, "NULL");
        break;
    case MIR_INT:
        if (!strcmp(type, "uint64_t")) bufPrintf(out, "%lluULL", (unsigned long long)i->data.integer);
        else if (i->data.integer == INT64_MIN) bufPuts(out, "INT64_MIN");
        else bufPrintf(out, "%lldLL", (long long)i->data.integer);
        break;
    case MIR_FLOAT: mcEmitRealLiteral(out, i->data.real); break;
    case MIR_BOOL: bufPuts(out, i->data.boolean ? "true" : "false"); break;
    case MIR_LOAD: bufPuts(out, loc); break;
    case MIR_ADDR: bufPrintf(out, "&(%s)", loc); break;
    case MIR_VARIANT: {
        const MirEnum *layout = mirEnum(m, i->typeId);
        size_t tag = mirVariantIndex(layout, i->name);
        if (layout->tagOnly) bufPrintf(out, "%zuU", tag);
        else {
            bufPrintf(out, "{ .tag = %zuU", tag);
            for (size_t k = 0; k < i->inputs.len; k++)
                bufPrintf(out, ", .data.v%zu.f%zu = v%zu", tag, k, mcInput(i, k)->uid);
            bufPuts(out, " }");
        }
        break;
    }
    case MIR_IS_VARIANT: case MIR_PAYLOAD: {
        MirInst *subject = mcInput(i, 0);
        const MirEnum *layout = mirEnum(m, subject->typeId);
        size_t tag = mirVariantIndex(layout, i->name);
        if (i->opcode == MIR_IS_VARIANT)
            bufPrintf(out, "v%zu%s == %zuU", subject->uid, layout->tagOnly ? "" : ".tag", tag);
        else bufPrintf(out, "v%zu.data.v%zu.f%zu", subject->uid, tag, i->data.payloadIndex);
        break;
    }
    case MIR_ENV: case MIR_AGGREGATE:
        if (!i->inputs.len) bufPuts(out, "{0}");
        else {
            bufPuts(out, "{ .data = {");
            for (size_t j = 0; j < i->inputs.len; j++)
                bufPrintf(out, "%sv%zu", j ? ", " : "", mcInput(i, j)->uid);
            bufPuts(out, "} }");
        }
        break;
    case MIR_BINARY:
        if (mirReadsBytes(m, i)) {
            if (terms) return false;
            size_t x = mcInput(i, 0)->uid, y = mcInput(i, 1)->uid;
            bufPrintf(out, "(v%zu.len == v%zu.len && (!v%zu.len || "
                      "memcmp(v%zu.data, v%zu.data, (size_t)v%zu.len) == 0))", x, y, y, x, y, y);
            break;
        }
        if (!strcmp(i->name, "/") && mcFloatType(mirType(m, i->typeId))) {
            bufPrintf(out, "%s / %s", mcOperand(m, i, 0, terms), mcOperand(m, i, 1, terms));
            break;
        }
        if (mcDivision(i->name) || mcShift(i->name)) {
            if (terms) return false; /* Never fuse away a trap or reorder it across a call. */
            MirInst *x = mcInput(i, 0), *y = mcInput(i, 1);
            const Integer *lhs = mcIntegerType(mirType(m, x->typeId));
            if (!lhs) return false;
            const char *wide = lhs->isSigned && strcmp(i->name, "<<") ? "int64_t" : "uint64_t";
            bufPrintf(out, "(%s)((%s)v%zu %s (%s)v%zu)", type, wide, x->uid, i->name, wide, y->uid);
            break;
        }
        if (!mcBinaryOp(i->name)) return false;
        if (mirType(m, mcInput(i, 0)->typeId)->kind == MT_REF ||
            mirType(m, mcInput(i, 1)->typeId)->kind == MT_REF) {
            if (terms || (strcmp(i->name, "==") && strcmp(i->name, "!="))) return false;
            const MirType *x = mirType(m, mcInput(i, 0)->typeId), *y = mirType(m, mcInput(i, 1)->typeId);
            if (!x || !y || x->kind != MT_REF || y->kind != MT_REF || x->element != y->element)
                return false;
            bufPrintf(out, "v%zu %s v%zu", mcInput(i, 0)->uid, i->name, mcInput(i, 1)->uid);
            break;
        }
        for (size_t j = 0; j < 2; j++) {
            MirTypeId id = mcInput(i, j)->typeId;
            const MirType *t = mirType(m, id);
            if (t && t->kind == MT_ENUM) {
                const MirEnum *layout = mirEnum(m, id);
                if (!layout || !layout->tagOnly || mcInput(i, 1 - j)->typeId != id ||
                    (strcmp(i->name, "==") && strcmp(i->name, "!="))) return false;
            } else if (!mcScalarType(t)) return false;
        }
        /* Unsigned carriers avoid signed overflow and C integer promotions
         * (notably u16 * u16). Truncate at each MIR result, including fused trees. */
        if (mcIntegerType(mirType(m, i->typeId)))
            bufPrintf(out, "(%s)((uint64_t)%s %s (uint64_t)%s)", type,
                      mcOperand(m, i, 0, terms), i->name, mcOperand(m, i, 1, terms));
        else {
            const Integer *lhs = mcIntegerType(mirType(m, mcInput(i, 0)->typeId));
            const Integer *rhs = mcIntegerType(mirType(m, mcInput(i, 1)->typeId));
            const char *a = mcOperand(m, i, 0, terms), *b = mcOperand(m, i, 1, terms);
            /* For x:u64 == 0, the checker proved that the signed token
             * fits x. Make C's usual conversion explicit for these pairs.
             * A wider signed operand (i64 vs u32) must stay signed. */
            if (lhs && rhs && lhs->isSigned != rhs->isSigned) {
                const Integer *u = lhs->isSigned ? rhs : lhs;
                const Integer *s = lhs->isSigned ? lhs : rhs;
                if (u->bits >= 32 && u->bits >= s->bits) {
                    bufPrintf(out, "(%s)%s %s (%s)%s", u->ctype, a, i->name, u->ctype, b);
                    break;
                }
            }
            bufPrintf(out, "%s %s %s", a, i->name, b);
        }
        break;
    case MIR_UNARY:
        if (strcmp(i->name, "!") && strcmp(i->name, "-") && strcmp(i->name, "~")) return false;
        if (!strcmp(i->name, "!")) bufPrintf(out, "!v%zu", mcInput(i, 0)->uid);
        else if (mcFloatType(mirType(m, i->typeId))) bufPrintf(out, "-v%zu", mcInput(i, 0)->uid);
        else bufPrintf(out, "(%s)(%s(uint64_t)v%zu)", type, i->name, mcInput(i, 0)->uid);
        break;
    case MIR_CAST:
        if (!i->data.checkedCast && mcFloatType(mirType(m, mcInput(i, 0)->typeId)) && mcIntegerType(mirType(m, i->typeId)))
            return false; /* An unchecked C float-to-integer conversion can be undefined. */
        if (mirType(m, mcInput(i, 0)->typeId)->kind == MT_REF &&
            mirType(m, i->typeId)->kind != MT_FUNCTION)
            bufPrintf(out, "(%s)(uintptr_t)v%zu", type, mcInput(i, 0)->uid);
        else bufPrintf(out, "(%s)v%zu", type, mcInput(i, 0)->uid);
        break;
    case MIR_CALL: {
        if (mirForeign(m, i)) return mcForeignCall(out, m, i, terms);
        MirBodyId targetBody = mirCallee(m, i);
        if (targetBody >= m->bodies.len) return false;
        MirBody *callee = vecAt(&m->bodies, targetBody);
        if (i->inputs.len != callee->params.len || i->typeId != callee->decl->returnType) return false;
        if (plan && plan[i->id].arrayCall) {
            if (arena || terms) return false;
            bufPrintf(out, "array%zu(&v%zu", targetBody, i->uid);
            for (size_t j = 0; j < i->inputs.len; ++j) {
                MirInst *arg = mcInput(i, j);
                if (arg->typeId != i->typeId || plan[arg->id].borrow) return false;
                bufPrintf(out, ", &v%zu", arg->uid);
            }
            bufPuts(out, ")");
            break;
        }
        bufPrintf(out, "f%zu(%s", targetBody, arena ? arena : "");
        const MirAbiLayout *layout = plan ? plan[i->id].callee : NULL;
        for (MirSet s = layout ? layout->reuse : NULL; s; s = s->rest)
            bufPrintf(out, ", &cell%zu_%zu", i->uid, s->id);
        for (size_t j = 0; j < i->inputs.len; j++) {
            MirParam *param = vecAt(&callee->params, j);
            if (!mirAssignable(m, param->typeId, mcInput(i, j))) return false;
            bool indirect = mirAbiIndirect(layout, j);
            bool address = indirect && !plan[mcInput(i, j)->id].borrow;
            bufPrintf(out, "%s%s%s", j || arena ? ", " : "", address ? "&" : "", mcOperand(m, i, j, terms));
        }
        bufPuts(out, ")");
        break;
    }
    default: return false;
    }
    return true;
}
