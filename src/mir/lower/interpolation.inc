/* Checked interpolation for standard output, byte concatenation and append.
 * Build the whole plan before emitting a single instruction. Unknown
 * overloads, unstable borrows and owner cleanups keep the ordinary calls.
 * No user operation may be reordered past a write. */
/* Look up the standard declarations and their actual signatures lazily. */
typedef struct OutputLibrary {
    FuncDef *signedField, *unsignedField, *fixed, *general, *text;
    FuncDef *signedNumber, *unsignedNumber;
    FuncDef *hex[4];
    FuncDef *append32, *append64, *concatParts;
} OutputLibrary;

static OutputLibrary *outputLibrary(Builder *b) {
    if (b->dynamic->outputLibrary) return b->dynamic->outputLibrary;
    OutputLibrary *lib = arenaAllocZero(b->arena, sizeof *lib);
    Module *module = b->dynamic->module;
    for (size_t j = 0; module && j < module->funcs.len; ++j) {
        FuncDef *f = *(FuncDef **)vecAt(&module->funcs, j);
        if (!planIsStdlib(f)) continue;
        if (!strcmp(f->name, "string$pFieldI64")) lib->signedField = f;
        else if (!strcmp(f->name, "string$pFieldU64")) lib->unsignedField = f;
        else if (!strcmp(f->name, "string$pFieldHexI64")) lib->hex[0] = f;
        else if (!strcmp(f->name, "string$pFieldHexU64")) lib->hex[1] = f;
        else if (!strcmp(f->name, "string$pFieldUpperHexI64")) lib->hex[2] = f;
        else if (!strcmp(f->name, "string$pFieldUpperHexU64")) lib->hex[3] = f;
        else if (!strcmp(f->name, "string$pFieldFloat")) lib->fixed = f;
        else if (!strcmp(f->name, "string$pGeneralFloat")) lib->general = f;
        else if (!strcmp(f->name, "string$pInterpolate32")) lib->append32 = f;
        else if (!strcmp(f->name, "string$pInterpolate64")) lib->append64 = f;
        else if (!strcmp(f->name, "io$padText")) lib->text = f;
        else if (!strcmp(f->name, "string$pWriteI64")) lib->signedNumber = f;
        else if (!strcmp(f->name, "string$pWriteU64")) lib->unsignedNumber = f;
        else if (!strcmp(f->name, "string$concatParts")) lib->concatParts = f;
    }
    return b->dynamic->outputLibrary = lib;
}

/* Only parser-marked bare fields select general float display. Use the
 * checked overload, including a deferred generic slot. */
static FuncDef *interpolationAppend(Builder *b, FuncDef *f) {
    if (planDeclaredOutput(f) != OUTPUT_STRING_APPEND || f->params.len != 2) return f;
    Type *slot = (*(Param **)vecAt(&f->params, 1))->type;
    if (!ttIsFloat(slot)) return f;
    OutputLibrary *lib = outputLibrary(b);
    FuncDef *format = ttIs(slot, "f32") ? lib->append32 : lib->append64;
    return format ? format : f;
}

typedef struct {
    Expr *value;
    int64_t width, align, fill, precision;
    FuncDef *field, *floating;
    FuncDef *project;
    MirInst *evaluated;
    bool borrowed, scalarDisplay, hexadecimal;
} OutputPart;

/** @brief Check only ABI identities supplied by the standard module loader. */
static Expr *outputString(Expr *arg, bool stream) {
    if (stream) {
        if (arg->kind != EX_METHOD || arg->u.method.args.len ||
            planDeclaredOutput(planCallee(arg)) != OUTPUT_STRING_VIEW) return NULL;
        arg = arg->u.method.recv;
    }
    return arg && (arg->formatPart == FSTR_FROM || arg->formatPart == FSTR_APPEND) ? arg : NULL;
}

/** @brief A borrowed fragment may be delayed only across inert expressions.
 * Even a read-only byte view can share its backing with a writable alias. */
static bool inertPart(OutputPart *part) {
    Expr *e = part->value;
    if (part->project || e->prefix || e->fromTarget || planAnyTo(e) || planCallee(e)) return false;
    return e->kind == EX_STR || e->kind == EX_IDENT || e->kind == EX_INT ||
           e->kind == EX_FLOAT || e->kind == EX_BOOL;
}

/** @brief Only consume a checked standard pad call with literal controls.
 * The checker has already supplied default alignment and precision. */
static bool readFormatSpec(Builder *b, OutputPart *p, Expr *e) {
    FuncDef *f = planCallee(e);
    if (e->kind != EX_CALL || !f || !planIsStdlib(f)) return false;
    Vec *args = &e->u.call.args;
    bool floating = !strcmp(f->name, "string$padF64");
    if (args->len != (floating ? 5 : 4)) return false;
    Expr **v = (Expr **)args->data;
    for (size_t j = 1; j < args->len; ++j)
        if (v[j]->kind != EX_INT) return false;
    p->value = v[0];
    p->width = v[1]->u.ival;
    p->fill = v[args->len-2]->u.ival;
    p->align = v[args->len-1]->u.ival;
    OutputLibrary *lib = outputLibrary(b);
    if (floating) {
        p->precision = v[2]->u.ival;
        p->field = lib->text;
    } else if (!strcmp(f->name, "string$padI64")) p->field = lib->signedField;
    else if (!strcmp(f->name, "string$padU64")) p->field = lib->unsignedField;
    else if (!strcmp(f->name, "string$padHexI64")) p->field = lib->hex[0];
    else if (!strcmp(f->name, "string$padHexU64")) p->field = lib->hex[1];
    else if (!strcmp(f->name, "string$padUpperHexI64")) p->field = lib->hex[2];
    else if (!strcmp(f->name, "string$padUpperHexU64")) p->field = lib->hex[3];
    else if (!strcmp(f->name, "string$padText")) p->field = lib->text;
    p->hexadecimal = p->field && p->field != lib->signedField &&
                     p->field != lib->unsignedField && p->field != lib->text;
    return p->field && p->field->params.len == 4;
}

/** @brief Reject ownership, conversions and implicit representation access.
 * Renders are explicit checked methods, never a byte cast of the value. */
static bool collectOutputPart(Builder *b, Vec *parts, Expr *e, bool interpolate) {
    if (!e || e->prefix || e->fromTarget || planAnyTo(e)) return false;
    OutputPart *p = vecPush(parts);
    *p = (OutputPart){.value = e, .precision = 6};
    if (e->formatPart == FSTR_PAD) {
        if (!interpolate || !readFormatSpec(b, p, e)) return false;
        e = p->value;
        if (!e || e->prefix || e->fromTarget || planAnyTo(e)) return false;
    }
    Type *t = concrete(b->instance, e->type);
    if (!t || t->kind == TY_REF || ttHasParam(t)) return false;
    if (interpolate && t->scalarBase && !ttDisplayMethod(t) && !requiresValue(b, t, e, DERIVE_DISPLAY)) {
        p->scalarDisplay = true; /* shared generic template */
        t = t->scalarBase;
    }
    if (t->kind == TY_BUILTIN && !t->scalarBase) {
        if (interpolate && ttIsInteger(t) && !p->width && !p->hexadecimal) {
            OutputLibrary *lib = outputLibrary(b);
            p->field = ttIntSigned(t) ? lib->signedNumber : lib->unsignedNumber;
            if (!p->field || p->field->params.len != 1) return false;
        }
        if (interpolate && ttIsFloat(t)) {
            OutputLibrary *lib = outputLibrary(b);
            p->floating = p->field ? lib->fixed : lib->general;
            size_t count = p->field ? 3 : 2;
            if (!p->floating || p->floating->params.len != count) return false;
            Type *dest = (*(Param **)vecAt(&p->floating->params, count - 1))->type;
            if (dest->kind != TY_REF || !dest->mut || !dest->inner || dest->inner->kind != TY_ARRAY ||
                !ttEquals(dest->inner->inner, ttFromName(b->instance->tt, "u8"))) return false;
        }
        return true;
    }
    if (ttIsViewType(t) && ttEquals(*(Type **)vecAt(&t->targs, 0), ttFromName(b->instance->tt, "u8"))) {
        if (!interpolate || e->kind == EX_STR) return true;
        p->borrowed = true;
        if (e->kind == EX_METHOD && !e->u.method.args.len &&
            planCallee(e) == ttDisplayMethod(concrete(b->instance, e->u.method.recv->type))) {
            e = e->u.method.recv;
        } else return e->kind == EX_IDENT || e->kind == EX_SLICE;
    } else if (!interpolate) return false;
    t = concrete(b->instance, e->type);
    FuncDef *f = ttDisplayMethod(t);
    if (!f || e->prefix || e->fromTarget || planAnyTo(e)) return false;
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    if (e->kind != EX_IDENT && (mirValueObligations(b->moduleIR, id).effective & MIR_VALUE_RELEASE))
        return false;
    p->project = f;
    p->value = e;
    p->borrowed = f->params.len == 1;
    return true;
}

/* Delaying copies is only valid across plain reads. Even a user-defined
 * display that returns a byte view may modify an earlier slot's backing. */
static bool plainPart(Expr *e) {
    return e && !e->prefix && !e->fromTarget && !e->fromMethod && !planAnyTo(e) && !planAnyBox(e) &&
           !e->pipeUse && !e->pipeStage && !e->isSpawn;
}

static bool stablePlace(Builder *b, Expr *e) {
    while (plainPart(e) && !planCallee(e)) {
        if (e->kind == EX_IDENT) {
            /* Taking a view here instead of inside + can look like a
             * retained reference to a resource parameter. Preserve the
             * original read-only contract, including pattern aliases. */
            const char *name = binding(e);
            if (matchBorrow(b, name, false)) return false;
            for (size_t n = 0; n < b->fn->params.len; ++n) {
                MirParam *p = vecAt(&b->fn->params, n);
                if (p->binding && !strcmp(name, p->binding))
                    return !(mirValueObligations(b->moduleIR, p->typeId).effective & MIR_VALUE_RESOURCE);
            }
            return true;
        }
        if (e->kind != EX_FIELD) return false;
        e = e->u.field.obj;
    }
    return false;
}

/** @brief Only byte concatenation always returns the exact capacity of
 * forLength(total). Numeric and custom overloads keep their normal calls. */
static bool collectBatchPart(Builder *b, Vec *parts, Expr *e) {
    if (!plainPart(e) || (e->kind != EX_STR && !stablePlace(b, e))) return false;
    Type *t = concrete(b->instance, e->type);
    if (!t || t->kind == TY_REF || ttHasParam(t)) return false;
    FuncDef *project = NULL;
    if (ttIsViewType(t)) {
        if (t->mut || !ttEquals(*(Type **)vecAt(&t->targs, 0), ttFromName(b->instance->tt, "u8"))) return false;
    } else {
        project = ttDisplayMethod(t);
        if (planDeclaredOutput(project) != OUTPUT_STRING_VIEW) return false;
    }
    *(OutputPart *)vecPush(parts) = (OutputPart){.value = e, .project = project, .borrowed = e->kind != EX_STR};
    return true;
}

/** @brief Unroll just the parser-marked left spine. A same-named method
 * supplied by a user, including an extension on string, keeps its call. */
static bool collectOutputString(Builder *b, Vec *parts, Expr *s, bool batch) {
    size_t first = parts->len;
    while (s && s->formatPart == FSTR_APPEND) {
        if (s->kind != EX_BIN || s->prefix || s->fromTarget ||
            planDeclaredOutput(planCallee(s)) != OUTPUT_STRING_APPEND) return false;
        if (batch) {
            /* Bound the size of a temporary descriptor array. */
            if (parts->len >= 63 || !plainPart(s) || planNeedOp(s) ||
                !collectBatchPart(b, parts, s->u.bin.right)) return false;
        } else if (!collectOutputPart(b, parts, s->u.bin.right, true)) return false;
        s = s->u.bin.left;
    }
    if (!s || s->formatPart != FSTR_FROM || s->prefix || s->fromTarget ||
        planDeclaredOutput(planCallee(s)) != OUTPUT_STRING_FROM) return false;
    Vec *args = s->kind == EX_CALL ? &s->u.call.args :
                s->kind == EX_ASSOC ? &s->u.assoc.args : NULL;
    if (!args || args->len != 1) return false;
    Expr *start = *(Expr **)vecAt(args, 0);
    if (start->kind != EX_STR) return false;
    if (batch) {
        if (!plainPart(s) || !collectBatchPart(b, parts, start)) return false;
    } else if (!collectOutputPart(b, parts, start, true)) return false;
    size_t last = parts->len - 1;
    while (first < last) {
        OutputPart *a = vecAt(parts, first++), *z = vecAt(parts, last--);
        OutputPart tmp = *a;
        *a = *z;
        *z = tmp;
    }
    return true;
}

/** @brief All format controls are parser-checked and fit the library ABI. */
static MirInst *fieldInteger(Builder *b, const MirDecl *d, size_t n, int64_t value, int line) {
    MirInst *v = emit(b, MIR_INT, line, NULL);
    v->typeId = ((const MirTypeId *)d->parameterTypes.data)[n];
    v->data.integer = value;
    return v;
}

/** @brief Library padding uses wide integers or double. Widen only an
 * already checked built-in scalar, never the bits of a nominal type. */
static MirInst *fieldValue(Builder *b, const MirDecl *d, MirInst *v, int line) {
    MirTypeId want = ((const MirTypeId *)d->parameterTypes.data)[0];
    if (want == v->typeId || mirIsView(mirType(b->moduleIR, want))) return v;
    MirInst *cast = emit(b, MIR_CAST, line, NULL);
    cast->typeId = want;
    mirAppendInput(b->arena, &cast->inputs, v);
    return cast;
}

static MirInst *readPart(Builder *b, OutputPart *p) {
    Expr *e = p->value;
    if (!p->project) {
        MirInst *v = exprForUse(b, e, true);
        if (!v || !b->current) return NULL;
        if (p->scalarDisplay) v = scalarBits(b, v, e->line);
        if (!p->floating) return v;
        const MirDecl *d = resolveDecl(b, p->floating, NULL);
        Vec *params = &p->floating->params;
        Type *array = (*(Param **)vecAt(params, params->len - 1))->type->inner;
        MirInst *value = fieldValue(b, d, v, e->line);
        MirInst *prec = p->field ? fieldInteger(b, d, 1, p->precision, e->line) : NULL;
        return writeBuffer(b, d, array, value, prec, e->line);
    }
    Type *t = concrete(b->instance, e->type);
    const MirDecl *d = resolveDecl(b, p->project, t->kind == TY_GENERIC ? t : NULL);
    MirInst *self = lowerArgument(b, e, d, 0);
    if (!b->current || !self) return NULL;
    return renderBytes(b, t, p->project, self, e->line);
}

/** @brief Use ordinary checked v[0..] for a borrowed slice or local array. */
static MirInst *partView(Builder *b, MirInst *v, MirTypeId type, int line) {
    MirInst *zero = emit(b, MIR_INT, line, NULL);
    zero->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
    MirInst *view = emit(b, MIR_VIEW, line, NULL);
    view->typeId = type;
    mirAppendInput(b->arena, &view->inputs, v);
    mirAppendInput(b->arena, &view->inputs, zero);
    return view;
}

/** @brief Preserve the checked read of each borrowed slot before later
 * operands, even though the library will only copy the data at the end. */
static MirInst *readCheckedPart(Builder *b, OutputPart *part) {
    MirInst *v = readPart(b, part);
    if (!b->current || !v || !part->borrowed) return v;
    return partView(b, v, v->typeId, part->value->line);
}

/** @brief One concatenation or one append, without intermediate owners.
 * First evaluate the receiver and all fragments in source order. A local
 * array carries just the descriptors. The library checks the combined
 * length, reserves once and keeps aliased storage live until copying ends. */
static bool batchInterpolation(Builder *b, Expr *s, Expr *call, MirInst **result) {
    Expr *recv = call ? call->u.method.recv : NULL;
    if (!s || b->fn->decl->unchecked || (recv && !stablePlace(b, recv))) return false;
    for (MatchBorrow *borrow = b->matched; borrow; borrow = borrow->parent)
        if (borrow->slotType) return false;
    Vec parts;
    vecInit(&parts, b->arena, sizeof(OutputPart));
    if (!collectOutputString(b, &parts, s, true)) return false;
    OutputPart *first = vecAt(&parts, 0);
    /* The parser seeds a leading slot with from(""). */
    size_t start = parts.len > 1 && !first->value->u.str.text[0];
    bool single = parts.len - start == 1;
    FuncDef *f;
    if (single) {
        /* One slice needs neither the descriptor array nor a length pass. */
        f = call ? planCallee(call) : planCallee(s->u.bin.left);
    } else if (recv) {
        f = findMethod(ttBase(concrete(b->instance, recv->type)), "appendParts");
        if (planDeclaredOutput(f) != OUTPUT_STRING_PARTS) return false;
    } else f = outputLibrary(b)->concatParts;
    if (!f || f->params.len != (recv ? 2 : 1)) return false;
    const MirDecl *d = resolveDecl(b, f, NULL);
    if (!d || d->parameterTypes.len != f->params.len) return false;
    MirTypeId list = ((const MirTypeId *)d->parameterTypes.data)[recv ? 1 : 0];
    const MirType *t = mirType(b->moduleIR, list);
    if (!t || (!single && t->kind != MT_VIEW)) return false;
    MirTypeId bytes = single ? list : t->element;
    t = mirType(b->moduleIR, bytes);
    if (!t || t->kind != MT_BYTES || t->writable) return false;
    int line = s->line;
    MirInst *owner = recv ? lowerArgument(b, recv, d, 0) : NULL;
    if (recv && (!owner || !b->current)) return true;
    Vec values;
    vecInit(&values, b->arena, sizeof(MirInst *));
    for (size_t j = start; j < parts.len; ++j) {
        MirInst *value = readCheckedPart(b, vecAt(&parts, j));
        if (!b->current || !value) return true;
        if (single) {
            *result = protocolCall(b, d, line, owner, value);
            return true;
        }
        *(MirInst **)vecPush(&values) = value;
    }
    MirInst *array = emit(b, MIR_AGGREGATE, line, NULL);
    array->inputs = mirFreezeInputs(values);
    array->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_ARRAY, .element = bytes, .length = values.len});
    MirPlace slot = snapshot(b, array, line);
    MirInst *addr = placeAddress(b, slot, array->typeId, line, false);
    MirInst *view = partView(b, addr, list, line);
    *result = protocolCall(b, d, line, owner, view);
    return true;
}

static bool streamInterpolation(Builder *b, Expr *call, Vec *args, PlanOutput role, MirInst **result) {
    if (role == OUTPUT_STRING_WRITE && call->kind == EX_METHOD && args->len == 1 && plainPart(call)) {
        Expr *arg = *(Expr **)vecAt(args, 0);
        if (!plainPart(arg)) return false;
        if (call->dynTrait || planDynCall(call) || planParWorker(call)) return false;
        return batchInterpolation(b, outputString(arg, true), call, result);
    }
    bool stream = role == OUTPUT_STDOUT_PRINT || role == OUTPUT_STDOUT_LINE;
    if (stream) {
        Expr *recv = call->u.method.recv;
        if (recv->kind != EX_IDENT || args->len != 1) return false;
        GlobalDef *g = planStaticBinding(recv).moduleSlot;
        if (!g || g->mut || strcmp(g->name, "io$stdout")) return false;
    } else if (role != OUTPUT_PRINT && role != OUTPUT_LINE) return false;
    bool found = false;
    for (size_t j = 0; j < args->len; ++j)
        if (outputString(*(Expr **)vecAt(args, j), stream)) { found = true; break; }
    if (!found) return false;

    Vec parts;
    vecInit(&parts, b->arena, sizeof(OutputPart));
    for (size_t j = 0; j < args->len; ++j) {
        Expr *arg = *(Expr **)vecAt(args, j);
        Expr *s = outputString(arg, stream);
        if (s ? !collectOutputString(b, &parts, s, false) : !collectOutputPart(b, &parts, arg, false)) return false;
    }
    bool live = false;
    for (size_t j = 0; j < parts.len; ++j) {
        OutputPart *part = vecAt(&parts, j);
        /* An unchecked caller cannot absorb a checked read from string.+. */
        if (part->borrowed && b->fn->decl->unchecked) return false;
        if (live && !inertPart(part)) return false;
        live |= part->borrowed;
    }
    /* Evaluate every operand first, including when ? exits the procedure.
     * Carry values across block boundaries just as for ordinary actuals. */
    for (size_t j = 0; j < parts.len; ++j) {
        OutputPart *part = vecAt(&parts, j);
        part->evaluated = readCheckedPart(b, part);
        if (!b->current || !part->evaluated) return true;
    }
    for (size_t j = 0; j < parts.len; ++j) {
        OutputPart *p = vecAt(&parts, j);
        MirInst *value = carry(b, p->evaluated, p->value->line);
        int line = p->value->line;
        if (p->field && p->field->params.len == 1) {
            const MirDecl *d = resolveDecl(b, p->field, NULL);
            *result = protocolCall(b, d, line, fieldValue(b, d, value, line), NULL);
        } else if (p->field && (p->width || p->hexadecimal)) {
            const MirDecl *d = resolveDecl(b, p->field, NULL);
            MirInst *params[4];
            params[0] = fieldValue(b, d, value, line);
            params[1] = fieldInteger(b, d, 1, p->width, line);
            params[2] = fieldInteger(b, d, 2, p->fill, line);
            params[3] = fieldInteger(b, d, 3, p->align, line);
            *result = nativeCall(b, d, line, 4, params);
        } else *result = displayWrite(b, line, "$write", value, MIR_IO_PRINT);
    }
    if (role == OUTPUT_STDOUT_LINE || role == OUTPUT_LINE)
        *result = displayWrite(b, call->line, "$write", displayLiteral(b, call->line, "\\n"), MIR_IO_PRINT);
    return true;
}
