/* Close a dynamic interface over its actual payloads. This construction
 * state belongs to lowering. Only types, declarations and ordinary checked
 * MIR bodies are published to the analyses. */
typedef struct {
    MirTypeId family, concrete;
    size_t tag;
    Type *type;
    Source *scope;
} Alternative;

typedef struct DispatchMethod {
    MirTypeId family;
    const char *name;
    int line;
    bool writable, diagnostic;
    DynamicOp op;
    const Expr *site; /* preserve the blame site of each fallible any lookup */
    Type *projection; /* a checked any-to-concrete conversion at a source site */
    MirDecl *declaration;
    Vec targets; /* const MirDecl *, indexed by tag */
} DispatchMethod;

typedef struct Dynamic {
    Module *module;
    struct OutputLibrary *outputLibrary; /* lazy, shared across this module's bodies */
    Vec alternatives, methods, targets;
    size_t queued;
} Dynamic;

/** @brief Resolve only members of the selected interface's implementation. */
static FuncDef *traitImplementation(Builder *b, DispatchMethod *method, Alternative *a) {
    const MirType *family = mirType(b->moduleIR, a->family);
    Module *module = b->dynamic->module;
    for (size_t k = 0; module && k < module->impls.len; k++) {
        ImplDef *im = *(ImplDef **)vecAt(&module->impls, k);
        TraitDef *trait = planImplTrait(im);
        Type *target = planImplTarget(im);
        if (!trait || !trait->name || strcmp(trait->name, family->name) || !target) continue;
        Type *owner = ttBase(target);
        if (!owner || (!ttEquals(owner, a->type) &&
            !(owner->kind == TY_GENERIC && owner->sdef && owner->sdef == a->type->sdef &&
              ttHasParam(owner)))) continue;
        for (size_t n = 0; n < im->methods.len; n++) {
            FuncDef *f = *(FuncDef **)vecAt(&im->methods, n);
            if (!strcmp(f->name, method->name)) return f;
        }
    }
    return NULL;
}

static Alternative *registerAlternative(Builder *b, MirTypeId family, Type *type, MirTypeId concrete);

/** @brief Identify a member with the uniform, read-only dynamic call convention. */
static FuncDef *anyMethod(Type *t, const char *name) {
    FuncDef *f = findMethod(t, name);
    if (!f || f->params.len != 1 || f->typeParams.len) return NULL;
    Type *self = (*(Param **)vecAt(&f->params, 0))->type;
    return self && self->kind == TY_REF && !self->mut ? f : NULL;
}

/** @brief Discover a target regardless of which arrived first, a call or a constructor. */
static void bindAlternative(Builder *b, DispatchMethod *method, Alternative *a) {
    if (method->family != a->family || method->op != DYN_METHOD) return;
    while (method->targets.len <= a->tag) *(const MirDecl **)vecPush(&method->targets) = NULL;
    bool any = mirType(b->moduleIR, a->family)->kind == MT_ANY;
    FuncDef *f = any ? anyMethod(a->type, method->name) : traitImplementation(b, method, a);
    if (!f) return;
    if (any && f->isPrivate && f->modName !=
        (*(Source **)vecAt(b->sources, method->declaration->id))->func->modName) return;
    Builder context = *b;
    context.instance = a->scope;
    const MirDecl *target = resolveDecl(&context, f, a->type->kind == TY_GENERIC ? a->type : NULL);
    *(const MirDecl **)vecAt(&method->targets, a->tag) = target;
    if (!target) return;
    *(const MirDecl **)vecPush(&b->dynamic->targets) = target;
    if (any) {
        const MirType *result = mirType(b->moduleIR, target->returnType);
        if (result && result->kind != MT_VOID && result->kind != MT_NEVER && result->kind != MT_ANY) {
            context.instance = *(Source **)vecAt(b->sources, target->id);
            Type *type = concrete(context.instance, f->ret);
            MirTypeId id = target->returnType;
            if (type && type->kind == TY_REF && !type->nullable) {
                type = type->inner;
                id = result->element;
            }
            if (type) registerAlternative(&context, method->family, type, id);
        }
    }
}

/** @brief The value's concrete type is carried by a nominal tag, never by a source name. */
static Alternative *registerAlternative(Builder *b, MirTypeId family, Type *type, MirTypeId concrete) {
    Dynamic *d = b->dynamic;
    for (size_t k = 0; k < d->alternatives.len; k++) {
        Alternative *a = *(Alternative **)vecAt(&d->alternatives, k);
        if (a->family == family && a->concrete == concrete) return a;
    }
    size_t tag = mirDynamicCase(b->moduleIR, family, concrete);
    if (!tag) return NULL;
    Alternative *a = arenaAlloc(b->arena, sizeof *a);
    *a = (Alternative){family, concrete, tag, type, b->instance};
    *(Alternative **)vecPush(&d->alternatives) = a;
    for (size_t k = 0; k < d->methods.len; k++)
        bindAlternative(b, *(DispatchMethod **)vecAt(&d->methods, k), a);
    return a;
}

/** @brief Search value edges only. A reference or another immutable box is
 * an identity boundary. Recursive containers are visited once per query. */
static bool viewInside(MirModule *m, MirTypeId id, bool writable, bool *seen) {
    if (!id || seen[id]) return false;
    seen[id] = true;
    const MirType *t = mirType(m, id);
    if (mirIsView(t) && (!writable || t->writable)) return true;
    if (t->kind == MT_ARRAY || mirIsView(t)) return viewInside(m, t->element, writable, seen);
    const MirRecord *r = mirRecord(m, id);
    if (r && r->shape == MIR_REFS)
        for (size_t k = 0; k < r->count; k++)
            if (viewInside(m, r->fields[k].type, writable, seen)) return true;
    if (t->kind == MT_ENUM) {
        const MirEnum *e = mirEnum(m, id);
        for (size_t j = 0; e && j < e->count; j++)
            for (size_t k = 0; k < e->variants[j].count; k++)
                if (viewInside(m, e->variants[j].payloadTypes[k], writable, seen)) return true;
    }
    return false;
}

/** @brief Box every sequence by value. Unboxing needs a private copy only
 * when the selected type would give the caller write access to the snapshot. */
static bool needsSnapshot(Builder *b, MirTypeId id, bool writable) {
    MirModule *m = b->moduleIR;
    if (!borrowedField(m, id)) return false;
    bool *seen = arenaAllocZero(b->arena, m->types.len * sizeof *seen);
    return viewInside(m, id, writable, seen);
}

/** @brief A helper per concrete type keeps the caller's CFG and nested loops bounded. */
static MirInst *snapshotAny(Builder *b, MirInst *value, int line) {
    if (!needsSnapshot(b, value->typeId, false)) return value;
    return anyOperation(b, ANY_SNAPSHOT, value, NULL, NULL, line);
}

/** @brief Copy one element at a time when an inner descriptor also needs a snapshot. */
static void snapshotElements(Builder *b, MirInst *value, MirInst *dest, MirType type,
                             MirInst *bound, int line) {
    ElementLoop loop = elements(b, 0, type.length, false, line, bound);
    MirPlace src = {MP_INDEX, {.key = NULL}, value, loop.index};
    MirInst *item = accessPlace(b, MIR_LOAD, line, src, type.element);
    item->isRef = borrowedField(b->moduleIR, type.element);
    MirInst *copy = snapshotAny(b, item, line);
    MirPlace slot = {MP_INDEX, {.key = NULL}, dest, loop.index};
    MirInst *save = accessPlace(b, MIR_STORE, line, slot, type.element);
    save->value = copy;
    save->isRef = item->isRef;
    useOrigin(b, save)->store = MIR_USE_FIELD;
    endElements(b, loop);
}

/** @brief Duplicate the view's bytes before publishing a dynamic snapshot.
 * The copy is a normal checked primitive with explicit access to both regions. */
static MirInst *snapshotView(Builder *b, MirInst *value, int line) {
    MirModule *m = b->moduleIR;
    MirType view = *mirType(m, value->typeId);
    view.writable = true;
    MirTypeId dest = mirInternType(m, view);
    MirTypeId i64 = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "i64"});
    if (!mirArrayAllocation(m, dest, i64))
        return emit(b, MIR_UNKNOWN, line, "snapshot-element");
    MirInst *n = accessPlace(b, MIR_LOAD, line, (MirPlace){.kind = MP_FIELD, .key = "len", .base = value}, i64);
    MirInst *copy = emit(b, MIR_ALLOC, line, "snapshot");
    copy->typeId = dest;
    observeHome(b, copy);
    vecInit(&copy->inputs, b->arena, sizeof(MirInst *));
    *(MirInst **)vecPush(&copy->inputs) = n;
    if (needsSnapshot(b, view.element, false)) {
        snapshotElements(b, value, copy, view, n, line);
        return carry(b, copy, line);
    }
    Vec args;
    vecInit(&args, b->arena, sizeof(MirInst *));
    *(MirInst **)vecPush(&args) = copy;
    *(MirInst **)vecPush(&args) = value;
    *(MirInst **)vecPush(&args) = n;
    const MirDecl *d = primitiveInstance(b, PRIM_COPY, view.element, i64, &args);
    MirInst *call = emit(b, MIR_CALL, line, d->name);
    call->inputs = args;
    call->typeId = i64;
    call->callId = m->calls.len;
    *(MirCallSite *)vecPush(&m->calls) = (MirCallSite){.uid = call->uid, .caller = b->fn->id,
        .abi = d->abi, .declId = d->id, .kind = MIR_CALL_INTRINSIC};
    return copy;
}

/** @brief Rebuild only the active enum arm. Array and record construction
 * publish the completed value after all its inner sequences have been copied. */
static void lowerAnySnapshot(Builder *b, DispatchMethod *method) {
    MirModule *m = b->moduleIR;
    MirTypeId id = method->family;
    MirType t = *mirType(m, id);
    int line = method->line;
    MirPlace receiver = local("receiver");
    if (t.kind == MT_ENUM) {
        const MirEnum *layout = mirEnum(m, id);
        for (size_t j = 0; j < layout->count; j++) {
            const MirVariant *v = &layout->variants[j];
            MirBlock *next = variantArm(b, receiver, id, v, line);
            Vec fields;
            vecInit(&fields, b->arena, sizeof(MirInst *));
            MirInst *subject = accessPlace(b, MIR_LOAD, line, receiver, id);
            for (size_t k = 0; k < v->count; k++) {
                MirInst *field = variantRead(b, subject, v, k, line);
                *(MirInst **)vecPush(&fields) = snapshotAny(b, field, line);
            }
            MirInst *copy = variantValue(b, id, v->name, fields, line);
            end(b, MIR_RETURN, line, copy, NULL, NULL);
            b->current = next;
        }
        projectionTrap(b, line, "invalid enum tag");
        return;
    }
    MirInst *value = accessPlace(b, MIR_LOAD, line, receiver, id);
    MirInst *copy;
    if (mirIsView(&t)) copy = snapshotView(b, value, line);
    else if (t.kind == MT_ARRAY) {
        MirInst *initial = emit(b, MIR_AGGREGATE, line, NULL);
        initial->typeId = id;
        MirPlace dest = snapshot(b, initial, line);
        snapshotElements(b, value, placeAddress(b, dest, id, line, true), t, NULL, line);
        copy = accessPlace(b, MIR_LOAD, line, dest, id);
    } else {
        MirRecord r = *mirRecord(m, id);
        copy = emit(b, MIR_AGGREGATE, line, NULL);
        copy->typeId = id;
        for (size_t k = 0; k < r.count; k++) {
            const MirField *f = &r.fields[k];
            MirPlace field = {.kind = MP_FIELD, .key = f->name, .base = value};
            MirInst *member = accessPlace(b, MIR_LOAD, line, field, f->type);
            member->isRef = borrowedField(m, f->type);
            MirInst *v = snapshotAny(b, member, line);
            field.base = copy;
            MirInst *store = accessPlace(b, MIR_STORE, line, field, f->type);
            store->value = v;
            store->isRef = member->isRef;
            useOrigin(b, store)->store = MIR_USE_FIELD;
        }
    }
    end(b, MIR_RETURN, line, copy, NULL, NULL);
}

/** @brief Construct a private payload once. Copies of the resulting descriptor
 * preserve its identity. The regular allocation solver selects its Arena. */
static MirInst *boxDynamic(Builder *b, MirTypeId family, Type *type, MirInst *value, int line) {
    if (!value || !b->current) return NULL;
    MirModule *m = b->moduleIR;
    if (type && type->kind == TY_REF && !type->nullable) {
        type = type->inner;
        value = accessPlace(b, MIR_LOAD, line, (MirPlace){.kind = MP_DEREF, .base = value},
                            lowerType(m, b->instance, type));
        value->isRef = borrowedField(m, value->typeId);
    }
    if (!type || mirValueObligations(m, value->typeId).effective & MIR_VALUE_RESOURCE)
        return emit(b, MIR_UNKNOWN, line, "dynamic-resource-payload");
    Alternative *a = registerAlternative(b, family, type, value->typeId);
    if (!a) return emit(b, MIR_UNKNOWN, line, "dynamic-payload-type");
    if (mirType(m, family)->kind == MT_ANY) value = snapshotAny(b, value, line);
    const MirVariant *v = &mirEnum(m, family)->variants[a->tag];
    MirInst *storage = emit(b, MIR_ALLOC, line, "payload");
    storage->typeId = v->payloadTypes[0];
    storage->data.payload = family;
    observeHome(b, storage);
    MirPlace place = {.kind = MP_DEREF, .base = storage};
    MirInst *store = accessPlace(b, MIR_STORE, line, place, a->concrete);
    store->value = value;
    store->isRef = borrowedField(m, a->concrete);
    useOrigin(b, store)->store = MIR_USE_INIT;
    Vec args;
    vecInit(&args, b->arena, sizeof(MirInst *));
    *(MirInst **)vecPush(&args) = storage;
    return variantValue(b, family, v->name, args, line);
}

/** @brief Normalize immediate, stored and borrowed receivers before passing explicit arguments. */
static MirInst *dynamicReceiver(Builder *b, Expr *e, MirTypeId family) {
    Expr *recv = e->u.method.recv;
    Type *t = concrete(b->instance, recv->type);
    MirInst *value = expr(b, recv);
    if (!value || value->typeId == family) return value;
    if (t && t->kind == TY_REF && (ttBase(t)->kind == TY_DYN || ttBase(t)->kind == TY_ANY ||
                                     mirType(b->moduleIR, family)->kind == MT_COROUTINE)) {
        MirInst *read = accessPlace(b, MIR_LOAD, e->line, (MirPlace){.kind = MP_DEREF, .base = value}, family);
        read->isRef = true;
        return read;
    }
    return boxDynamic(b, family, t, value, e->line);
}

/** @brief One concrete signature per dynamic interface member. */
static const MirDecl *dispatchDecl(Builder *b, Expr *e, MirTypeId family) {
    Dynamic *d = b->dynamic;
    MirModule *m = b->moduleIR;
    const char *name = e->u.method.name;
    const Expr *site = mirType(m, family)->kind == MT_ANY ? e : NULL;
    for (size_t j = 0; j < d->methods.len; j++) {
        DispatchMethod *existing = *(DispatchMethod **)vecAt(&d->methods, j);
        if (existing->op == DYN_METHOD && existing->site == site && existing->family == family && !strcmp(existing->name, name))
            return existing->declaration;
    }
    DispatchMethod *method = arenaAllocZero(b->arena, sizeof *method);
    method->family = family;
    method->name = name;
    method->site = site;
    method->line = e->line;
    vecInit(&method->targets, b->arena, sizeof(const MirDecl *));
    *(DispatchMethod **)vecPush(&d->methods) = method;
    Source *s = addSource(b->sources, b->arena, b->instance->tt, b->instance->func, NULL);
    s->dispatch = method;
    s->parent = b->instance;
    const char *label = arenaPrintf(b->arena, "$dispatch.T%zu.%s", family, name);
    MirDecl *decl = method->declaration = mirAddDecl(m, label, MIR_DECL_FUNCTION, MIR_ABI_NATIVE);
    ((MirInstance *)vecAt(&m->instances, decl->id))->receiver = family;
    decl->returnType = lowerType(m, b->instance, e->type);
    *(MirTypeId *)vecPush(&decl->parameterTypes) = family;
    FuncDef *signature = planCallee(e);
    if (signature && signature->params.len) {
        Type *self = (*(Param **)vecAt(&signature->params, 0))->type;
        method->writable = self && self->kind == TY_REF && self->mut;
    }
    for (size_t k = 0; k < e->u.method.args.len; k++) {
        Expr *arg = *(Expr **)vecAt(&e->u.method.args, k);
        Type *t = signature && k + 1 < signature->params.len ?
            (*(Param **)vecAt(&signature->params, k + 1))->type : arg->type;
        *(MirTypeId *)vecPush(&decl->parameterTypes) = lowerType(m, b->instance, t);
    }
    for (size_t k = 0, count = d->alternatives.len; k < count; k++)
        bindAlternative(b, method, *(Alternative **)vecAt(&d->alternatives, k));
    return decl;
}

/** @brief Queue an operation against the final family of concrete types. Each
 * checked unbox has an individual blame site. Traversals share a body so a
 * record containing another dynamic value does not expand recursively. */
static MirInst *anyOperation(Builder *b, DynamicOp op, MirInst *x, MirInst *y, Type *target, int line) {
    MirModule *m = b->moduleIR;
    if (op != ANY_EQUAL && op != ANY_SNAPSHOT && mirType(m, x->typeId)->kind != MT_ANY)
        return emit(b, MIR_UNKNOWN, line, "dynamic-source");
    if (op != ANY_UNBOX) {
        for (size_t j = 0; j < b->dynamic->methods.len; j++) {
            DispatchMethod *old = *(DispatchMethod **)vecAt(&b->dynamic->methods, j);
            if (old->family == x->typeId && old->op == op &&
                old->diagnostic == b->diagnostic &&
                (op != ANY_SHOW || (*(Source **)vecAt(b->sources, old->declaration->id))->func->modName ==
                                   b->instance->func->modName))
                return protocolCall(b, old->declaration, line, x, y);
        }
    }
    DispatchMethod *method = arenaAllocZero(b->arena, sizeof *method);
    method->family = x->typeId;
    method->line = line;
    method->projection = target;
    method->op = op;
    method->diagnostic = b->diagnostic;
    *(DispatchMethod **)vecPush(&b->dynamic->methods) = method;
    Source *s = addSource(b->sources, b->arena, b->instance->tt, b->instance->func, NULL);
    s->dispatch = method;
    s->parent = b->instance;
    MirTypeId result = op == ANY_SNAPSHOT ? x->typeId : op == ANY_UNBOX ? lowerType(m, b->instance, target) :
        op == ANY_SHOW ? mirInternType(m, (MirType){.kind = MT_VOID, .name = "void"}) :
                         mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    const char *operation = op == ANY_UNBOX ? "unbox" : op == ANY_SHOW ? "showAny" :
                            op == ANY_SNAPSHOT ? "snapshot" : "equal";
    const char *name = arenaPrintf(b->arena, "$%s.T%zu.L%d", operation, op == ANY_UNBOX ? result : x->typeId, line);
    MirDecl *decl = method->declaration = mirAddDecl(m, name, MIR_DECL_FUNCTION, MIR_ABI_NATIVE);
    decl->returnType = result;
    *(MirTypeId *)vecPush(&decl->parameterTypes) = method->family;
    if (y) *(MirTypeId *)vecPush(&decl->parameterTypes) = method->family;
    return protocolCall(b, decl, line, x, y);
}

/** @brief Look up a checked alternative using the stable nominal tag. */
static Alternative *alternativeAt(Builder *b, MirTypeId family, size_t tag) {
    Vec *items = &b->dynamic->alternatives;
    for (size_t k = 0; k < items->len; k++) {
        Alternative *a = *(Alternative **)vecAt(items, k);
        if (a->family == family && a->tag == tag) return a;
    }
    return NULL;
}

/** @brief Omit the compiler's module prefix from user-visible type names. */
static const char *payloadName(Type *t) {
    if (!t || !t->name) return "value";
    const char *p = strrchr(t->name, '$');
    return p && p[1] ? p + 1 : t->name;
}

/** @brief Project only the active concrete type. Read-only views may drop permission. */
static void lowerUnbox(Builder *b, DispatchMethod *method) {
    int line = method->line;
    MirModule *m = b->moduleIR;
    const MirEnum *layout = mirEnum(m, method->family);
    MirTypeId result = method->declaration->returnType;
    Type *t = method->projection;
    for (size_t k = 1; k < layout->count; k++) {
        const MirVariant *v = &layout->variants[k];
        Alternative *a = alternativeAt(b, method->family, k);
        MirBlock *next = variantArm(b, local("receiver"), method->family, v, line);
        if (!a || !mirPayloadAccepts(m, result, a->concrete)) {
            projectionTrap(b, line, arenaPrintf(b->arena, "this `any` holds a `%s`, expected `%s`",
                payloadName(a ? a->type : NULL), payloadName(t)));
        } else {
            MirInst *handle = accessPlace(b, MIR_LOAD, line, local("receiver"), method->family);
            MirInst *ptr = variantRead(b, handle, v, 0, line);
            MirInst *read = accessPlace(b, MIR_LOAD, line, (MirPlace){.kind = MP_DEREF, .base = ptr}, a->concrete);
            read->isRef = borrowedField(m, read->typeId);
            if (needsSnapshot(b, result, true)) read = snapshotAny(b, read, line);
            end(b, MIR_RETURN, line, read, NULL, NULL);
        }
        b->current = next;
    }
    projectionTrap(b, line, "this `any` holds no value");
}

/** @brief Render a dynamic value through the same traversal and byte sink
 * as its static equivalent, respecting access from the calling module. */
static void lowerAnyShow(Builder *b, DispatchMethod *method) {
    int line = method->line;
    MirTypeId id = method->family;
    const MirEnum *layout = mirEnum(b->moduleIR, id);
    b->diagnostic = method->diagnostic;
    for (size_t k = 1; k < layout->count; k++) {
        Alternative *a = alternativeAt(b, id, k);
        const MirVariant *v = &layout->variants[k];
        MirBlock *next = variantArm(b, local("receiver"), id, v, line);
        MirInst *handle = accessPlace(b, MIR_LOAD, line, local("receiver"), id);
        MirInst *ptr = variantRead(b, handle, v, 0, line);
        if (a) displayMember(b, a->type, (MirPlace){.kind = MP_DEREF, .base = ptr}, line);
        else emit(b, MIR_UNKNOWN, line, "display-alternative");
        end(b, MIR_RETURN, line, NULL, NULL, NULL);
        b->current = next;
    }
    displayText(b, line, "<none>");
    end(b, MIR_RETURN, line, NULL, NULL, NULL);
}

/** @brief Stop at reference identity. Only the box itself owns its indirect
 * payload, and only that known outer reference is followed. */
static void comparePayload(Builder *b, MirInst *x, MirInst *y, MirBlock *no, int line) {
    MirModule *m = b->moduleIR;
    const MirType *t = mirType(m, x->typeId);
    MirInst *test;
    if (t->hiddenRepresentation) {
        /* A dynamic descriptor does not confer a representation operation.
         * Use the non-comparable result without reading payload bits. */
        test = emit(b, MIR_BOOL, line, NULL);
        test->typeId = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"});
        test->data.boolean = false;
    } else if (t->kind == MT_BUILTIN || t->kind == MT_REF) {
        test = nativeBinary(b, line, "==", x, y);
        test->typeId = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    } else test = anyOperation(b, ANY_EQUAL, x, y, NULL, line);
    equalGuard(b, test, no, line);
}

/** @brief Compare logical fields only. A type mismatch, length mismatch or
 * first unequal member skips all remaining reads. */
static void lowerAnyEqual(Builder *b, DispatchMethod *method) {
    MirModule *m = b->moduleIR;
    int line = method->line;
    MirTypeId id = method->family;
    MirType type = *mirType(m, id);
    MirPlace left = local("receiver"), right = local("arg1");
    MirBlock *no = block(b, b->current->scope);
    const MirEnum *layout = mirEnum(m, id);
    const MirRecord *record = mirRecord(m, id);
    if (layout) {
        MirBlock *yes = block(b, b->current->scope);
        for (size_t j = 0; j < layout->count; j++) {
            const MirVariant *v = &layout->variants[j];
            MirBlock *next = variantArm(b, left, id, v, line);
            MirInst *other = accessPlace(b, MIR_LOAD, line, right, id);
            equalGuard(b, variantRead(b, other, v, SIZE_MAX, line), no, line);
            for (size_t k = 0; k < v->count; k++) {
                MirInst *x = variantRead(b, accessPlace(b, MIR_LOAD, line, left, id), v, k, line);
                MirInst *y = variantRead(b, accessPlace(b, MIR_LOAD, line, right, id), v, k, line);
                if (type.kind == MT_ANY) {
                    MirTypeId concrete = mirType(m, x->typeId)->element;
                    x = accessPlace(b, MIR_LOAD, line, (MirPlace){.kind = MP_DEREF, .base = x}, concrete);
                    y = accessPlace(b, MIR_LOAD, line, (MirPlace){.kind = MP_DEREF, .base = y}, concrete);
                }
                comparePayload(b, x, y, no, line);
            }
            jump(b, yes, line);
            b->current = next;
        }
        jump(b, no, line);
        b->current = yes;
    } else if (mirIsView(&type) || type.kind == MT_ARRAY) {
        MirInst *a = accessPlace(b, MIR_LOAD, line, left, id);
        MirInst *c = accessPlace(b, MIR_LOAD, line, right, id);
        MirInst *bound = NULL;
        if (mirIsView(&type)) {
            MirTypeId word = mirInternType(m, (MirType){.kind = MT_BUILTIN, .name = "i64"});
            bound = accessPlace(b, MIR_LOAD, line, (MirPlace){.kind = MP_FIELD, .key = "len", .base = a}, word);
            MirInst *n = accessPlace(b, MIR_LOAD, line, (MirPlace){.kind = MP_FIELD, .key = "len", .base = c}, word);
            comparePayload(b, bound, n, no, line);
        }
        ElementLoop loop = elements(b, 0, type.length, false, line, bound);
        MirInst *x = accessPlace(b, MIR_LOAD, line, (MirPlace){MP_INDEX, {.key = NULL}, a, loop.index}, type.element);
        MirInst *y = accessPlace(b, MIR_LOAD, line, (MirPlace){MP_INDEX, {.key = NULL}, c, loop.index}, type.element);
        comparePayload(b, x, y, no, line);
        endElements(b, loop);
    } else if (record) {
        MirRecord r = *record;
        for (size_t k = 0; k < r.count; k++) {
            const MirField *f = &r.fields[k];
            MirInst *a = accessPlace(b, MIR_LOAD, line, left, id);
            MirInst *c = accessPlace(b, MIR_LOAD, line, right, id);
            MirInst *x = accessPlace(b, MIR_LOAD, line, (MirPlace){MP_FIELD, {.key = f->name}, a, NULL}, f->type);
            MirInst *y = accessPlace(b, MIR_LOAD, line, (MirPlace){MP_FIELD, {.key = f->name}, c, NULL}, f->type);
            comparePayload(b, x, y, no, line);
        }
    } else emit(b, MIR_UNKNOWN, line, "dynamic-comparison");
    for (int match = 1; match >= 0; match--) {
        if (!match) b->current = no;
        MirInst *v = emit(b, MIR_BOOL, line, NULL);
        v->typeId = method->declaration->returnType;
        v->data.boolean = match;
        end(b, MIR_RETURN, line, v, NULL, NULL);
    }
}

/** @brief Visit concrete dependencies before freezing a dispatch table. */
static bool queueDynamic(Builder *b, size_t body) {
    Dynamic *d = b->dynamic;
    MirModule *m = b->moduleIR;
    for (; d->queued < d->targets.len; d->queued++) {
        const MirDecl *target = *(const MirDecl **)vecAt(&d->targets, d->queued);
        if (target->bodyId != SIZE_MAX || target->kind != MIR_DECL_FUNCTION || target->boundary) continue;
        Source *next = *(Source **)vecAt(b->sources, target->id);
        if (!next->func->body || !concreteFunction(next->func)) return false;
        next->parent = b->instance;
        mirAddBody(m, *(MirDecl **)vecAt(&m->declarations, target->id))->dependency = true;
    }
    if (body + 1 != m->bodies.len) return true;
    /* A user display hook can itself construct an any. Visit its concrete
     * dependencies before freezing the tag set for any other operation. */
    for (size_t j = 0; j < d->methods.len; j++) {
        DispatchMethod *method = *(DispatchMethod **)vecAt(&d->methods, j);
        if (method->op != ANY_SHOW) continue;
        Builder context = *b;
        context.instance = *(Source **)vecAt(b->sources, method->declaration->id);
        context.diagnostic = method->diagnostic;
        for (size_t k = 0; k < d->alternatives.len; k++) {
            Alternative *a = *(Alternative **)vecAt(&d->alternatives, k);
            if (a->family != method->family || !displayComposite(m, a->type, a->concrete)) continue;
            const MirDecl *decl = displayDecl(&context, a->type, a->concrete);
            if (decl->bodyId != SIZE_MAX) continue;
            Source *next = *(Source **)vecAt(b->sources, decl->id);
            next->parent = context.instance;
            mirAddBody(m, *(MirDecl **)vecAt(&m->declarations, decl->id))->dependency = true;
        }
    }
    if (body + 1 != m->bodies.len) return true;
    for (size_t j = 0; j < d->methods.len; j++) {
        DispatchMethod *method = *(DispatchMethod **)vecAt(&d->methods, j);
        MirDecl *decl = method->declaration;
        if (decl->bodyId == SIZE_MAX) mirAddBody(m, decl)->dependency = true;
    }
    return true;
}

#include "coroutine.inc"

/** @brief Emit a checked branch per concrete target. Normal direct call summaries
 * join across the alternatives, including the contract for retained arguments. */
static void lowerDispatch(Builder *b, DispatchMethod *method) {
    MirModule *m = b->moduleIR;
    MirDecl *decl = method->declaration;
    int line = method->line;
    for (size_t k = 0; k < decl->parameterTypes.len; k++) {
        MirTypeId id = *(MirTypeId *)vecAt(&decl->parameterTypes, k);
        const MirType *t = mirType(m, id);
        MirParamKind kind = t && t->kind == MT_REF ? MIR_PARAM_REF :
            mirIsView(t) ? MIR_PARAM_VIEW : mirBorrowedAggregate(m, id) ? MIR_PARAM_FIELDS : MIR_PARAM_SCALAR;
        const char *key = k ? arenaPrintf(b->arena, "arg%zu", k) : "receiver";
        *(MirParam *)vecPush(&b->fn->params) = (MirParam){key, key, kind, line, id};
    }
    enterBlock(b, line);
    switch (method->op) {
    case ANY_UNBOX: lowerUnbox(b, method); return;
    case ANY_SHOW: lowerAnyShow(b, method); return;
    case ANY_EQUAL: lowerAnyEqual(b, method); return;
    case ANY_SNAPSHOT: lowerAnySnapshot(b, method); return;
    case CORO_NEXT: case CORO_SEND: case CORO_VALUE: case CORO_CLOSE: case CORO_DRAIN:
        lowerCoroutineDriver(b, method);
        return;
    case DYN_METHOD: break;
    }
    bool any = mirType(m, method->family)->kind == MT_ANY;
    const MirEnum *layout = mirEnum(m, method->family);
    MirDispatch *dispatch = arenaAlloc(b->arena, sizeof *dispatch);
    MirDeclId *targets = arenaAlloc(b->arena, layout->count * sizeof *targets);
    *dispatch = (MirDispatch){method->family, layout->count, targets, method->writable};
    decl->dispatch = dispatch;
    targets[0] = SIZE_MAX;
    for (size_t k = 1; k < layout->count; k++) {
        const MirVariant *v = &layout->variants[k];
        const MirDecl *target = k < method->targets.len ? *(const MirDecl **)vecAt(&method->targets, k) : NULL;
        targets[k] = target ? target->id : SIZE_MAX;
        MirBlock *next = variantArm(b, local("receiver"), method->family, v, line);
        if (!target) {
            Alternative *a = alternativeAt(b, method->family, k);
            if (!any) emit(b, MIR_UNKNOWN, line, "dynamic-method-target");
            projectionTrap(b, line, arenaPrintf(b->arena, "no `%s` for a `%s`", method->name,
                           payloadName(a ? a->type : NULL)));
            b->current = next;
            continue;
        }
        MirInst *receiver = accessPlace(b, MIR_LOAD, line, local("receiver"), method->family);
        MirInst *payload = variantRead(b, receiver, v, 0, line);
        Vec args;
        vecInit(&args, b->arena, sizeof(MirInst *));
        *(MirInst **)vecPush(&args) = payload;
        for (size_t n = 1; n < b->fn->params.len; n++) {
            MirParam *p = vecAt(&b->fn->params, n);
            MirInst *arg = accessPlace(b, MIR_LOAD, line, local(p->binding), p->typeId);
            *(MirInst **)vecPush(&args) = arg;
        }
        MirInst *call = emit(b, MIR_CALL, line, target->name);
        call->inputs = args;
        call->typeId = target->returnType;
        call->callId = m->calls.len;
        *(MirCallSite *)vecPush(&m->calls) = (MirCallSite){
            .uid = call->uid, .caller = b->fn->id, .declId = target->id, .abi = target->abi,
            .kind = MIR_CALL_DIRECT};
        observeHome(b, call);
        const MirType *result = mirType(m, target->returnType);
        if (result && result->kind == MT_NEVER) terminate(b, MIR_DIVERGE, line, NULL);
        else if (any && result && result->kind != MT_ANY) {
            MirInst *value;
            if (result->kind == MT_VOID) {
                Vec none;
                vecInit(&none, b->arena, sizeof(MirInst *));
                value = variantValue(b, method->family, "$empty", none, line);
            } else {
                Source *s = *(Source **)vecAt(b->sources, target->id);
                value = boxDynamic(b, method->family, concrete(s, s->func->ret), call, line);
            }
            end(b, MIR_RETURN, line, value, NULL, NULL);
        } else end(b, MIR_RETURN, line, result && result->kind == MT_VOID ? NULL : call, NULL, NULL);
        b->current = next;
    }
    projectionTrap(b, line, "invalid dynamic handle");
}
