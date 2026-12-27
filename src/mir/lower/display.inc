/* Typed structural display. Every traversal is a Native procedure with one
 * borrowed receiver. No run-time metadata, host offsets or recursive C emitter. */

/** @brief Share a traversal when the visible declaration and the concrete type agree. */
static const MirDecl *displayDecl(Builder *b, Type *t, MirTypeId id) {
    MirModule *m = b->moduleIR;
    Source *origin = b->instance;
    for (size_t k = 0; k < b->sources->len; k++) {
        Source *s = *(Source **)vecAt(b->sources, k);
        if (s->display && s->diagnostic == b->diagnostic && s->func->modName == origin->func->modName &&
            mirInstance(m, k)->receiver == id)
            return mirDecl(m, k);
    }
    Source *s = addSource(b->sources, b->arena, origin->tt, origin->func, origin->owner);
    s->display = t;
    s->diagnostic = b->diagnostic;
    MirDecl *d = mirAddDecl(m, arenaPrintf(m->arena, "$show.T%zu", id), MIR_DECL_FUNCTION, MIR_ABI_NATIVE);
    d->returnType = mirInternType(m, (MirType){.kind = MT_VOID, .name = "void"});
    *(MirTypeId *)vecPush(&d->parameterTypes) =
        mirInternType(m, (MirType){.kind = MT_REF, .element = id});
    ((MirInstance *)vecAt(&m->instances, d->id))->receiver = id;
    return d;
}

/** @brief Identify values whose shape needs a generated traversal. */
static bool displayComposite(MirModule *m, Type *source, MirTypeId id) {
    if (ttDisplayMethod(source)) return true;
    const MirType *t = mirType(m, id);
    return t && (t->kind == MT_RECORD || t->kind == MT_ENUM || t->kind == MT_VIEW || t->kind == MT_ARRAY);
}

/** @brief The output ABI transports bytes; it cannot observe an integer width. */
static MirTypeId displayBytes(MirModule *m) {
    MirTypeId byte = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "u8"});
    return mirInternType(m, (MirType){.kind = MT_BYTES, .name = "slice", .element = byte});
}

/** @brief Convert a scalar in a non-escaping scratch buffer at its single consumer. */
static MirInst *formatted(Builder *b, int line, MirInst *v) {
    const MirType *t = v ? mirType(b->moduleIR, v->typeId) : NULL;
    if (!t || t->kind != MT_BUILTIN) return v;
    MirInst *f = emit(b, MIR_FORMAT, line, NULL);
    f->typeId = displayBytes(b->moduleIR);
    vecInit(&f->inputs, b->arena, sizeof(MirInst *));
    *(MirInst **)vecPush(&f->inputs) = v;
    return f;
}

/** @brief Register an ordered output effect with no retention or allocation. */
static MirInst *displayWrite(Builder *b, int line, const char *label, MirInst *v, MirOutput op) {
    MirModule *m = b->moduleIR;
    if (b->diagnostic && op == MIR_IO_PRINT) op = MIR_IO_DIAGNOSTIC;
    v = formatted(b, line, v);
    MirInst *call = emit(b, MIR_CALL, line, label);
    call->typeId = mirInternType(m, (MirType){.kind = MT_VOID, .name = "void"});
    vecInit(&call->inputs, b->arena, sizeof(MirInst *));
    if (v) *(MirInst **)vecPush(&call->inputs) = v;
    call->callId = m->calls.len;
    MirCallSite *site = vecPush(&m->calls);
    *site = (MirCallSite){.uid = call->uid, .caller = b->fn->id, .declId = SIZE_MAX, .abi = MIR_ABI_UNKNOWN};
    if (mirOutputAccepts(m, op, &call->inputs)) {
        site->output = op;
        site->kind = MIR_CALL_INTRINSIC;
    }
    return call;
}

/** @brief Separators, field names and tags are ordinary immutable byte strings. */
static MirInst *displayLiteral(Builder *b, int line, const char *text) {
    MirInst *msg = emit(b, MIR_STRING, line, NULL);
    msg->typeId = displayBytes(b->moduleIR);
    msg->data.string = text;
    return msg;
}

/** @brief Emit a literal through the same byte sink as runtime values. */
static void displayText(Builder *b, int line, const char *text) {
    displayWrite(b, line, "$write", displayLiteral(b, line, text), MIR_IO_PRINT);
}

/** @brief Each selected place is read once. A reference field is an edge
 * of an object graph, so displaying the container never follows that edge. */
static void displayMember(Builder *b, Type *t, MirPlace place, int line) {
    MirTypeId id = lowerType(b->moduleIR, b->instance, t);
    if (mirType(b->moduleIR, id)->hiddenRepresentation && !ttDisplayMethod(t)) {
        displayText(b, line, "<private>");
        return;
    }
    if (t->kind == TY_REF) {
        displayText(b, line, "<ref>");
        return;
    }
    if (displayComposite(b->moduleIR, t, id)) {
        MirPlace p = place;
        if (p.kind == MP_INDEX) {
            const MirType *base = mirType(b->moduleIR, p.base->typeId);
            if (base && base->kind == MT_REF) base = mirType(b->moduleIR, base->element);
            if (mirIsView(base) && mirSlotPayload(b->moduleIR, id)) {
                MirInst *v = accessPlace(b, MIR_LOAD, line, p, id);
                p = snapshot(b, v, line);
            }
        }
        MirInst *addr = placeAddress(b, p, id, line, false);
        protocolCall(b, displayDecl(b, t, id), line, addr, NULL);
        return;
    }
    MirInst *v = accessPlace(b, MIR_LOAD, line, place, id);
    if (t->kind == TY_ANY) anyOperation(b, ANY_SHOW, v, NULL, NULL, line);
    else displayWrite(b, line, "$write", v, MIR_IO_PRINT);
}

/** @brief Re-read the parameter in each block. Values never span a CFG edge. */
static MirInst *displayReceiver(Builder *b, int line) {
    MirTypeId ref = *(MirTypeId *)vecAt(&b->fn->decl->parameterTypes, 0);
    MirInst *self = accessPlace(b, MIR_LOAD, line, local("value"), ref);
    self->isRef = true;
    return self;
}

/** @brief An enum's default display is its active variant name, without
 * visiting inactive storage or following a hidden resource. */
static void displayEnum(Builder *b, MirTypeId id, int line) {
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    if (!layout) {
        emit(b, MIR_UNKNOWN, line, "missing-display-variants");
        return;
    }
    MirBlock *done = block(b, b->current->scope);
    for (size_t k = 0; k < layout->count; k++) {
        MirInst *self = displayReceiver(b, line);
        MirPlace p = {.kind = MP_DEREF, .base = self};
        const MirVariant *v = &layout->variants[k];
        MirBlock *next = variantArm(b, p, id, v, line);
        displayText(b, line, v->name);
        jump(b, done, line);
        b->current = next;
    }
    projectionTrap(b, line, "invalid enum tag");
    b->current = done;
}

/** @brief Fixed arrays and variable-length views use the same counted loop.
 * Only the bound differs. Empty views never evaluate an element address. */
static void displaySequence(Builder *b, Type *t, int line) {
    MirModule *m = b->moduleIR;
    Type *element = t->kind == TY_ARRAY ? t->inner : *(Type **)vecAt(&t->targs, 0);
    MirTypeId word = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "i64"});
    MirTypeId bit = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    displayText(b, line, "[");
    MirInst *zero = emit(b, MIR_INT, line, NULL);
    zero->typeId = word;
    MirPlace counter = local("$index");
    MirInst *initial = accessPlace(b, MIR_STORE, line, counter, word);
    initial->declaration = true;
    initial->value = zero;
    size_t scope = b->current->scope;
    MirBlock *test = block(b, scope), *body = block(b, scope), *done = block(b, scope);
    jump(b, test, line);
    b->current = test;
    MirInst *limit;
    if (t->kind == TY_ARRAY) {
        limit = emit(b, MIR_INT, line, NULL);
        limit->typeId = word;
        limit->data.integer = t->asize;
    } else {
        MirPlace len = {MP_FIELD, {.key = "len"}, displayReceiver(b, line), NULL};
        limit = accessPlace(b, MIR_LOAD, line, len, word);
    }
    MirInst *i = accessPlace(b, MIR_LOAD, line, counter, word);
    MirInst *more = nativeBinary(b, line, "<", i, limit);
    more->typeId = bit;
    end(b, MIR_BRANCH, line, more, body, done);
    b->current = body;
    i = accessPlace(b, MIR_LOAD, line, counter, word);
    zero = emit(b, MIR_INT, line, NULL);
    zero->typeId = word;
    MirInst *later = nativeBinary(b, line, ">", i, zero);
    later->typeId = bit;
    MirBlock *comma = block(b, scope), *item = block(b, scope);
    end(b, MIR_BRANCH, line, later, comma, item);
    b->current = comma;
    displayText(b, line, ", ");
    jump(b, item, line);
    b->current = item;
    i = accessPlace(b, MIR_LOAD, line, counter, word);
    MirInst *self = displayReceiver(b, line);
    displayMember(b, element, (MirPlace){MP_INDEX, {.key = NULL}, self, i}, line);
    endElements(b, (ElementLoop){counter, test, done, i, line});
    displayText(b, line, "]");
}

/** @brief A bounded renderer gets fresh zeroed storage in this activation.
 * Slice the written prefix through the normal checked MIR view operation.
 * The user method never supplies an address for the destination bytes. */
static MirInst *writeBuffer(Builder *b, const MirDecl *decl, Type *array, MirInst *value,
                            MirInst *precision, int line) {
    MirInst *buffer = zeroValue(b, array, line);
    MirPlace dest = snapshot(b, buffer, line);
    MirInst *addr = placeAddress(b, dest, buffer->typeId, line, true);
    MirInst *args[] = {value, precision ? precision : addr, addr};
    MirInst *count = nativeCall(b, decl, line, precision ? 3 : 2, args);
    MirInst *zero = emit(b, MIR_INT, line, NULL);
    zero->typeId = count->typeId;
    MirInst *bytes = emit(b, MIR_VIEW, line, NULL);
    bytes->typeId = displayBytes(b->moduleIR);
    vecInit(&bytes->inputs, b->arena, sizeof(MirInst *));
    *(MirInst **)vecPush(&bytes->inputs) = addr;
    *(MirInst **)vecPush(&bytes->inputs) = zero;
    *(MirInst **)vecPush(&bytes->inputs) = count;
    return bytes;
}

/** @brief Choose the borrowed byte method or its bounded counterpart. */
static MirInst *renderBytes(Builder *b, Type *t, FuncDef *f, MirInst *self, int line) {
    if (f->params.len == 1) return hookCall(b, t, f, line, self, NULL);
    Type *array = (*(Param **)vecAt(&f->params, 1))->type->inner;
    const MirDecl *d = resolveDecl(b, f, t->kind == TY_GENERIC ? t : NULL);
    return writeBuffer(b, d, array, self, NULL, line);
}

/** @brief The source module governs visibility, independently of the C layout. */
static void lowerDisplay(Builder *b, Type *t, int line) {
    b->diagnostic = b->instance->diagnostic;
    MirTypeId ptr = *(MirTypeId *)vecAt(&b->fn->decl->parameterTypes, 0);
    MirTypeId id = mirType(b->moduleIR, ptr)->element;
    *(MirParam *)vecPush(&b->fn->params) = (MirParam){"value", "value", MIR_PARAM_REF, line, ptr};
    enterBlock(b, line);
    if (t->kind == TY_REF && t->nullable) {
        MirPlace src = {.kind = MP_DEREF, .base = displayReceiver(b, line)};
        MirInst *ptr = accessPlace(b, MIR_LOAD, line, src, id);
        ptr->isRef = true;
        MirBlock *hit = onMissing(b, ptr, NULL, line);
        displayText(b, line, "<null>");
        end(b, MIR_RETURN, line, NULL, NULL, NULL);
        b->current = hit;
        MirTypeId view = mirInternType(b->moduleIR, (MirType){.kind = MT_REF,
            .element = lowerType(b->moduleIR, b->instance, t->inner), .writable = t->mut});
        MirInst *live = accessPlace(b, MIR_LOAD, line, snapshot(b, ptr, line), view);
        live->isRef = true;
        displayMember(b, t->inner, (MirPlace){.kind = MP_DEREF, .base = live}, line);
    } else if (ttDisplayMethod(t)) {
        MirInst *bytes = renderBytes(b, t, ttDisplayMethod(t), displayReceiver(b, line), line);
        displayWrite(b, line, "$write", bytes, MIR_IO_PRINT);
    } else if (t->kind == TY_ARRAY || ttIsViewType(t)) displaySequence(b, t, line);
    else if (t->kind == TY_ENUM) displayEnum(b, id, line);
    else if (t->sdef) {
        StructDef *sd = t->sdef;
        displayText(b, line, arenaPrintf(b->arena, "%s { ", ttDispName(sd->srcName, sd->name)));
        size_t shown = 0;
        for (size_t k = 0; k < sd->fields.len; k++) {
            FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, k);
            if (fd->isPrivate && sd->modName != b->instance->func->modName) continue;
            displayText(b, line, arenaPrintf(b->arena, "%s%s: ", shown++ ? ", " : "", fd->name));
            MirPlace member = {MP_FIELD, {.key = fd->name}, displayReceiver(b, line), NULL};
            displayMember(b, memberType(b, t, fd), member, line);
        }
        displayText(b, line, " }");
    } else emit(b, MIR_UNKNOWN, line, "missing-display-shape");
    end(b, MIR_RETURN, line, NULL, NULL, NULL);
}

/** @brief Render a failed main step on the diagnostic stream before the trap.
 * Borrow the payload without transferring it or running a success cleanup. */
static void displayFailure(Builder *b, Type *t, MirInst *value, int line) {
    MirInst *prefix = displayLiteral(b, line, "a step in `main` failed: ");
    displayWrite(b, line, "$diagnose", prefix, MIR_IO_TRAP_PREFIX);
    b->diagnostic = true;
    displayMember(b, t, snapshot(b, value, line), line);
    b->diagnostic = false;
    projectionTrap(b, line, "");
}

/** @brief Evaluate all actuals before emitting anything. A failure in a
 * later argument unwinds the earlier temporaries without printing a prefix. */
static MirInst *displayArguments(Builder *b, Expr *call, Vec *actuals, PlanOutput output) {
    int line = call->line;
    const char *label = callLabel(b, call);
    if (output == OUTPUT_FLUSH) return displayWrite(b, line, label, NULL, MIR_IO_FLUSH_ALL);
    size_t mark = b->owned.len;
    Vec values;
    MirInst *lastBorrow = NULL;
    vecInit(&values, b->arena, sizeof(MirInst *));
    for (size_t k = 0; k < actuals->len; k++) {
        Expr *arg = *(Expr **)vecAt(actuals, k);
        Type *t = concrete(b->instance, arg->type);
        if (requiresValue(b, ttBase(t), arg, DERIVE_DISPLAY))
            return emit(b, MIR_UNKNOWN, arg->line, "private-representation-display");
        /* A later expression may mutate this argument. For the last
         * argument the place is still current when traversal starts. */
        bool last = k + 1 == actuals->len;
        MirTypeId id = lowerType(b->moduleIR, b->instance, t);
        if (last && arg->kind == EX_IDENT && arg->prefix == PREFIX_NONE &&
            !arg->fromTarget && displayComposite(b->moduleIR, t, id)) {
            lastBorrow = placeAddress(b, lowerPlace(b, arg), id, arg->line, false);
            *(MirInst **)vecPush(&values) = lastBorrow;
            continue;
        }
        MirInst *v = exprForUse(b, arg, true);
        if (!v || !b->current) return NULL;
        pendingOperand(b, arg, v);
        if (t && t->kind == TY_REF && !t->nullable) {
            MirTypeId value = lowerType(b->moduleIR, b->instance, t->inner);
            if (last && displayComposite(b->moduleIR, t->inner, value)) lastBorrow = v;
            else {
                v = accessPlace(b, MIR_LOAD, arg->line, (MirPlace){.kind = MP_DEREF, .base = v}, value);
                useOrigin(b, v)->form = MIR_FROM_PLACE;
            }
        }
        *(MirInst **)vecPush(&values) = v;
    }
    b->owned.len = mark;
    carryInputs(b, &values, line);
    MirInst *result = NULL;
    MirPlace *cleanup = actuals->len ? arenaAllocZero(b->arena, actuals->len * sizeof *cleanup) : NULL;
    for (size_t k = 0; k < values.len; k++) {
        Expr *arg = *(Expr **)vecAt(actuals, k);
        MirInst *v = *(MirInst **)vecAt(&values, k);
        Type *t = concrete(b->instance, arg->type);
        if (t && t->kind == TY_REF && !t->nullable) t = t->inner;
        if (t && t->kind == TY_ANY) {
            result = anyOperation(b, ANY_SHOW, v, NULL, NULL, line);
        } else if (v == lastBorrow) {
            MirTypeId id = mirType(b->moduleIR, v->typeId)->element;
            result = protocolCall(b, displayDecl(b, t, id), line, v, NULL);
        } else if (t && (displayComposite(b->moduleIR, t, v->typeId) || (t->kind == TY_REF && t->nullable))) {
            MirPlace p = snapshot(b, v, line);
            if ((mirValueObligations(b->moduleIR, v->typeId).effective & MIR_VALUE_RELEASE) &&
                !borrowedSource(b, v)) cleanup[k] = p;
            MirInst *addr = placeAddress(b, p, v->typeId, line, false);
            result = protocolCall(b, displayDecl(b, t, v->typeId), line, addr, NULL);
        } else {
            result = displayWrite(b, line, label, v, MIR_IO_PRINT);
        }
    }
    if (output == OUTPUT_LINE)
        result = displayWrite(b, line, label, displayLiteral(b, line, "\\n"), MIR_IO_LINE);
    else if (!result)
        result = displayWrite(b, line, label, displayLiteral(b, line, ""), MIR_IO_PRINT);
    for (size_t k = values.len; k; k--) {
        Expr *arg = *(Expr **)vecAt(actuals, k - 1);
        if (cleanup[k - 1].kind) {
            Type *t = concrete(b->instance, arg->fromTarget ? arg->fromTarget : arg->type);
            releaseValue(b, t, cleanup[k - 1], arg->line, 0, false);
        } else finishArgument(b, arg, *(MirInst **)vecAt(&values, k - 1), true);
    }
    return result;
}
