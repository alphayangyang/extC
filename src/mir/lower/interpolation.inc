/* Checked interpolation consumed immediately by the standard output sink.
 * Build the whole plan before emitting a single instruction. A value use,
 * unknown overload, unstable borrow or owner cleanup keeps the normal
 * materializing path. No user operation may be reordered past a write. */
/* The actual declarations, including parameter types, are authoritative.
 * Lookup is lazy and confined to programs using fields or numbers. */
typedef struct OutputLibrary {
    FuncDef *signedField, *unsignedField, *fixed, *text;
    FuncDef *signedNumber, *unsignedNumber;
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
        else if (!strcmp(f->name, "string$pFieldFloat")) lib->fixed = f;
        else if (!strcmp(f->name, "io$padText")) lib->text = f;
        else if (!strcmp(f->name, "string$pWriteI64")) lib->signedNumber = f;
        else if (!strcmp(f->name, "string$pWriteU64")) lib->unsignedNumber = f;
    }
    return b->dynamic->outputLibrary = lib;
}

typedef struct {
    Expr *value;
    int64_t width, align, fill, precision;
    FuncDef *field, *fixed;
    FuncDef *project;
    MirInst *evaluated;
    bool borrowed, scalarDisplay;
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
    else if (!strcmp(f->name, "string$padText")) p->field = lib->text;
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
        if (interpolate && ttIsInteger(t) && !p->width) {
            OutputLibrary *lib = outputLibrary(b);
            p->field = ttIntSigned(t) ? lib->signedNumber : lib->unsignedNumber;
            if (!p->field || p->field->params.len != 1) return false;
        }
        if (interpolate && ttIsFloat(t)) {
            p->fixed = outputLibrary(b)->fixed;
            if (!p->fixed || p->fixed->params.len != 3) return false;
            Type *dest = (*(Param **)vecAt(&p->fixed->params, 2))->type;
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

/** @brief Unroll just the parser-marked left spine. A same-named method
 * supplied by a user, including an extension on string, keeps its call. */
static bool collectOutputString(Builder *b, Vec *parts, Expr *s) {
    size_t first = parts->len;
    while (s && s->formatPart == FSTR_APPEND) {
        if (s->kind != EX_BIN || s->prefix || s->fromTarget ||
            planDeclaredOutput(planCallee(s)) != OUTPUT_STRING_APPEND) return false;
        if (!collectOutputPart(b, parts, s->u.bin.right, true)) return false;
        s = s->u.bin.left;
    }
    if (!s || s->formatPart != FSTR_FROM || s->prefix || s->fromTarget ||
        planDeclaredOutput(planCallee(s)) != OUTPUT_STRING_FROM) return false;
    Vec *args = s->kind == EX_CALL ? &s->u.call.args :
                s->kind == EX_ASSOC ? &s->u.assoc.args : NULL;
    if (!args || args->len != 1) return false;
    Expr *start = *(Expr **)vecAt(args, 0);
    if (start->kind != EX_STR || !collectOutputPart(b, parts, start, true)) return false;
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
    vecInit(&cast->inputs, b->arena, sizeof(MirInst *));
    *(MirInst **)vecPush(&cast->inputs) = v;
    return cast;
}

static MirInst *readPart(Builder *b, OutputPart *p) {
    Expr *e = p->value;
    if (!p->project) {
        MirInst *v = exprForUse(b, e, true);
        if (!v || !b->current) return NULL;
        if (p->scalarDisplay) v = scalarBits(b, v, e->line);
        if (!p->fixed) return v;
        const MirDecl *d = resolveDecl(b, p->fixed, NULL);
        Type *array = (*(Param **)vecAt(&p->fixed->params, 2))->type->inner;
        MirInst *value = fieldValue(b, d, v, e->line);
        MirInst *prec = fieldInteger(b, d, 1, p->precision, e->line);
        return writeBuffer(b, d, array, value, prec, e->line);
    }
    Type *t = concrete(b->instance, e->type);
    const MirDecl *d = resolveDecl(b, p->project, t->kind == TY_GENERIC ? t : NULL);
    MirInst *self = lowerArgument(b, e, d, 0);
    if (!b->current || !self) return NULL;
    return renderBytes(b, t, p->project, self, e->line);
}

static bool streamInterpolation(Builder *b, Expr *call, Vec *args, PlanOutput role, MirInst **result) {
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
        if (s ? !collectOutputString(b, &parts, s) : !collectOutputPart(b, &parts, arg, false)) return false;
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
        part->evaluated = readPart(b, part);
        if (!b->current || !part->evaluated) return true;
        if (part->borrowed) {
            /* Materializing a string would first read this view now. Keep
             * the validity check before any later slot or output effect. */
            MirInst *v = part->evaluated;
            MirInst *zero = emit(b, MIR_INT, part->value->line, NULL);
            zero->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            MirInst *view = emit(b, MIR_VIEW, part->value->line, NULL);
            view->typeId = v->typeId;
            vecInit(&view->inputs, b->arena, sizeof(MirInst *));
            *(MirInst **)vecPush(&view->inputs) = v;
            *(MirInst **)vecPush(&view->inputs) = zero;
            part->evaluated = view;
        }
    }
    for (size_t j = 0; j < parts.len; ++j) {
        OutputPart *p = vecAt(&parts, j);
        MirInst *value = carry(b, p->evaluated, p->value->line);
        int line = p->value->line;
        if (p->field && p->field->params.len == 1) {
            const MirDecl *d = resolveDecl(b, p->field, NULL);
            *result = protocolCall(b, d, line, fieldValue(b, d, value, line), NULL);
        } else if (p->field && p->width) {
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
        *result = displayWrite(b, call->line, "$write", displayLiteral(b, call->line, "\\n"), MIR_IO_LINE);
    return true;
}
