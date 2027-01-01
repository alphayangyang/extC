/* Resumable procedures are constructed separately from their execution.
 * The publicly visible handle is a typed sum of private environments. */

/** @brief One step receives its own environment, the current request and
 * an explicit request to close without executing another user operation. */
static void stepParameters(Builder *b, int line) {
    const MirTypeId *types = (const MirTypeId *)b->fn->decl->parameterTypes.data;
    static const char *const keys[] = {"$self", "$request", "$closing"};
    for (size_t j = 0; j < 3; j++) {
        MirParamKind kind = j ? MIR_PARAM_SCALAR : MIR_PARAM_REF;
        *(MirParam *)vecPush(&b->fn->params) = (MirParam){keys[j], keys[j], kind, line, types[j]};
    }
}

/** @brief Restore the source inputs once, before the first suspension.
 * Subsequent resumes obtain persistent locals from the liveness analysis. */
static void captureArguments(Builder *b) {
    FuncDef *f = b->instance->func;
    const MirDecl *ctor = mirDecl(b->moduleIR, b->instance->parent->ordinal);
    MirTypeId ptr = *(MirTypeId *)b->fn->decl->parameterTypes.data;
    const MirRecord *r = mirRecord(b->moduleIR, mirType(b->moduleIR, ptr)->element);
    for (size_t k = 0; k < f->params.len; k++) {
        Param *p = *(Param **)vecAt(&f->params, k);
        const MirField *field = &r->fields[k+1];
        MirInst *self = accessPlace(b, MIR_LOAD, p->line, local("$self"), ptr);
        self->isRef = true;
        MirPlace src = {.kind = MP_FIELD, .key = field->name, .base = self};
        MirInst *arg = accessPlace(b, MIR_LOAD, p->line, src, field->type);
        arg->isRef = borrowedField(b->moduleIR, field->type);
        MirPlace dst = local(p->cname ? p->cname : p->name);
        MirInst *save = accessPlace(b, MIR_STORE, p->line, dst, field->type);
        save->declaration = true;
        save->isRef = mirType(b->moduleIR, field->type)->kind == MT_REF;
        save->value = arg;
        useOrigin(b, save)->store = MIR_USE_INIT;
        if (mirReceives(b->moduleIR, ctor, k)) {
            *(OwnedLocal *)vecPush(&b->owned) = (OwnedLocal){
                dst, concrete(b->instance, p->type), b->current->scope, NULL, false};
            if (!mayEnd(b, dst.key)) *(const char **)vecPush(&b->ended) = dst.key;
        }
    }
    /* The activation owns take arguments until its first entry. Closing
     * an unstarted frame follows the normal exit with only those inputs
     * live. Suspended frames already have their own cleanup edges. */
    if (b->fn->decl->closeUnstarted) {
        int line = f->line;
        MirInst *closing = accessPlace(b, MIR_LOAD, line, local("$closing"), b->fn->decl->returnType);
        MirBlock *close = block(b, b->current->scope);
        MirBlock *run = block(b, b->current->scope);
        end(b, MIR_BRANCH, line, closing, close, run);
        b->current = close;
        end(b, MIR_RETURN, line, NULL, NULL, NULL);
        b->current = run;
    }
}

/** @brief Allocate a distinct typed environment at each invocation. Its
 * retention summary is just the ordinary store/return summary of this body. */
static void coroutineConstructor(Builder *b) {
    Source *s = b->instance;
    MirModule *m = b->moduleIR;
    const MirDecl *owner = b->fn->decl;
    MirTypeId family = owner->returnType;
    int line = s->func->line;
    enterBlock(b, line);
    const MirType *h = mirType(m, family);
    if (!h || h->kind != MT_COROUTINE || h->argCount != 2 || h->argIds[1] != owner->yieldType) {
        emit(b, MIR_GAP, line, "coroutine-signature");
        return;
    }
    MirTypeId request = h->argIds[0];
    size_t count = b->fn->params.len;
    bool owns = false;
    MirField *fields = arenaAlloc(b->arena, (count+1) * sizeof *fields);
    fields[0] = (MirField){"$last", owner->yieldType};
    for (size_t j = 0; j < count; j++) {
        MirParam *p = vecAt(&b->fn->params, j);
        fields[j+1] = (MirField){arenaPrintf(b->arena, "$arg%zu", j), p->typeId};
        if (mirReceives(m, owner, j)) owns = true;
        else if (mirValueObligations(m, p->typeId).effective & MIR_VALUE_RESOURCE) {
            emit(b, MIR_GAP, p->line, "coroutine-capture-requires-borrow");
            return;
        }
    }
    MirTypeId env = mirInternType(m, (MirType){.kind = MT_RECORD,
        .name = arenaPrintf(b->arena, "$activation.D%zu", owner->id)});
    size_t tag = mirDefineRecord(m, env, fields, count+1) ? mirDynamicCase(m, family, env) : 0;
    if (!tag) {
        emit(b, MIR_GAP, line, "coroutine-environment");
        return;
    }
    Source *step = addSource(b->sources, b->arena, s->tt, s->func, s->owner);
    step->resume = true;
    step->parent = s;
    step->lexical = s->lexical;
    MirDecl *d = mirAddDecl(m, arenaPrintf(b->arena, "$step.%s", owner->name),
                             MIR_DECL_FUNCTION, MIR_ABI_NATIVE);
    d->resumes = family;
    d->closeUnstarted = owns;
    d->returnType = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    const MirVariant *v = &mirEnum(m, family)->variants[tag];
    *(MirTypeId *)vecPush(&d->parameterTypes) = v->payloadTypes[0];
    *(MirTypeId *)vecPush(&d->parameterTypes) = request;
    *(MirTypeId *)vecPush(&d->parameterTypes) = d->returnType;
    ((MirRecord *)vecAt(&m->records, env))->activation = d->id+1;
    MirInst *ptr = emit(b, MIR_ALLOC, line, "activation");
    ptr->typeId = v->payloadTypes[0];
    ptr->data.payload = family;
    for (size_t j = 0; j < count; j++) {
        MirParam *p = vecAt(&b->fn->params, j);
        MirInst *arg = accessPlace(b, MIR_LOAD, line, local(p->binding), p->typeId);
        arg->isRef = borrowedField(m, p->typeId);
        MirPlace member = {.kind = MP_FIELD, .key = fields[j+1].name, .base = ptr};
        MirInst *store = accessPlace(b, MIR_STORE, line, member, p->typeId);
        store->isRef = arg->isRef;
        store->value = arg;
        useOrigin(b, store)->store = MIR_USE_FIELD;
    }
    end(b, MIR_RETURN, line, rewrap(b, family, v->name, ptr, line), NULL, NULL);
}

/** @brief Place the current cleanup path on its own edge. No exit, release
 * or subsequent statement is evaluated while returning a yielded value. */
static void suspendBody(Builder *b, Stmt *s) {
    int line = s->line;
    const MirDecl *d = b->fn->decl;
    if (!d->resumes) {
        emit(b, MIR_GAP, line, "suspend-outside-coroutine");
        return;
    }
    MirInst *value = expr(b, s->u.yield_.value);
    if (!b->current) return;
    MirTypeId ptr = *(MirTypeId *)d->parameterTypes.data;
    MirInst *self = accessPlace(b, MIR_LOAD, line, local("$self"), ptr);
    self->isRef = true;
    MirPlace last = {.kind = MP_FIELD, .key = "$last", .base = self};
    MirTypeId reply = mirType(b->moduleIR, d->resumes)->argIds[1];
    MirInst *store = accessPlace(b, MIR_STORE, line, last, reply);
    store->value = value;
    useOrigin(b, store)->store = MIR_USE_UPDATE;
    MirBlock *resume = block(b, b->current->scope);
    MirBlock *cancel = block(b, b->current->scope);
    end(b, MIR_RETURN, line, value, resume, cancel);
    b->current = cancel;
    b->cancelling = true;
    end(b, MIR_RETURN, line, NULL, NULL, NULL);
    b->cancelling = false;
    b->current = resume;
    if (!s->u.yield_.bind) return;
    const char *key = s->u.yield_.bindCName ? s->u.yield_.bindCName : s->u.yield_.bind;
    bool declare = s->u.yield_.declares;
    MirTypeId id = ((MirTypeId *)d->parameterTypes.data)[1];
    MirInst *received = accessPlace(b, MIR_LOAD, line, local("$request"), id);
    MirInst *save = accessPlace(b, MIR_STORE, line, local(key), id);
    save->declaration = declare;
    save->value = received;
    useOrigin(b, save)->store = declare ? MIR_USE_INIT : MIR_USE_UPDATE;
}

/** @brief Use checked method identities for both concrete and erased handles. */
static const MirDecl *coroutineDriver(Builder *b, MirTypeId family, int proto, int line) {
    MirModule *m = b->moduleIR;
    const MirType *t = mirType(m, family);
    if (!t || t->kind != MT_COROUTINE) return NULL;
    MirTypeId request = t->argIds[0], reply = t->argIds[1];
    DynamicOp op = proto == 1 || proto == 3 ? CORO_NEXT : proto == 2 || proto == 4 ? CORO_VALUE :
                   proto == 7 ? CORO_CLOSE : proto == 8 ? CORO_DRAIN : CORO_SEND;
    DispatchMethod *method = arenaAllocZero(b->arena, sizeof *method);
    method->family = family;
    method->line = line;
    method->op = op;
    *(DispatchMethod **)vecPush(&b->dynamic->methods) = method;
    Source *s = addSource(b->sources, b->arena, b->instance->tt, b->instance->func, NULL);
    s->dispatch = method;
    s->parent = b->instance;
    const char *label = op == CORO_NEXT ? "next" : op == CORO_SEND ? "send" : op == CORO_VALUE ? "value" :
                        op == CORO_DRAIN ? "drain" : "close";
    MirDecl *d = method->declaration = mirAddDecl(m, arenaPrintf(b->arena, "$%s.T%zu.L%d", label, family, line),
                                                  MIR_DECL_FUNCTION, MIR_ABI_NATIVE);
    d->checkedHandle = proto == 3 || proto == 4 || proto == 6;
    d->returnType = op == CORO_DRAIN ? mirInternType(m, (MirType){.kind = MT_VOID, .name = "void"}) :
        op == CORO_VALUE ? reply : mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    *(MirTypeId *)vecPush(&d->parameterTypes) = family;
    if (op == CORO_SEND) *(MirTypeId *)vecPush(&d->parameterTypes) = request;
    return d;
}

/** @brief Each selected step remains a direct, typed edge in the effects graph. */
static void lowerCoroutineDriver(Builder *b, DispatchMethod *method) {
    MirModule *m = b->moduleIR;
    int line = method->line;
    MirTypeId family = method->family;
    MirTypeId request = mirType(m, family)->argIds[0];
    const MirEnum *e = mirEnum(m, family);
    for (size_t j = 1; j < e->count; j++) {
        const MirVariant *v = &e->variants[j];
        MirBlock *next = variantArm(b, local("receiver"), family, v, line);
        MirBlock *again = b->current;
        MirInst *handle = accessPlace(b, MIR_LOAD, line, local("receiver"), family);
        MirInst *ptr = variantRead(b, handle, v, 0, line);
        MirTypeId env = mirType(m, ptr->typeId)->element;
        const MirRecord *r = mirRecord(m, env);
        MirInst *result;
        if (method->op == CORO_VALUE) {
            MirPlace field = {.kind = MP_FIELD, .key = "$last", .base = ptr};
            result = accessPlace(b, MIR_LOAD, line, field, r->fields[0].type);
        } else {
            const MirDecl *step = mirDecl(m, r->activation - 1);
            MirInst *arg = method->op == CORO_SEND ? accessPlace(b, MIR_LOAD, line, local("arg1"), request) :
                materializeEmpty(b, NULL, request, mirClassifyValue(m, request).emptyOp, line);
            if (!arg) arg = emit(b, MIR_GAP, line, "coroutine-default-request");
            MirInst *close = emit(b, MIR_BOOL, line, NULL);
            close->typeId = step->returnType;
            close->data.boolean = method->op == CORO_CLOSE;
            Vec args;
            vecInit(&args, b->arena, sizeof(MirInst *));
            *(MirInst **)vecPush(&args) = ptr;
            *(MirInst **)vecPush(&args) = arg;
            *(MirInst **)vecPush(&args) = close;
            result = emit(b, MIR_CALL, line, step->name);
            result->typeId = step->returnType;
            result->inputs = mirFreezeInputs(args);
            result->callId = m->calls.len;
            *(MirCallSite *)vecPush(&m->calls) = (MirCallSite){.uid = result->uid, .caller = b->fn->id,
                .kind = MIR_CALL_DIRECT, .abi = step->abi, .declId = step->id};
        }
        if (method->op == CORO_DRAIN) {
            MirBlock *done = block(b, b->current->scope);
            end(b, MIR_BRANCH, line, result, again, done);
            b->current = done;
            result = NULL;
        }
        end(b, MIR_RETURN, line, result, NULL, NULL);
        b->current = next;
    }
    projectionTrap(b, line, "invalid coroutine handle");
}
