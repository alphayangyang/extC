/* The checked protocol is consumed here. No downstream pass resolves a
 * method by spelling or needs the host representation of a synchronization object. */

/** @brief Allocate state independently of the value holding the handle.
 * Copies of that value preserve the hidden backing reference, including
 * when the copy travels through a return or a nested field. */
static MirInst *newProvider(Builder *b, Expr *e, Vec *actuals, const ProviderMethod *spec) {
    MirModule *m = b->moduleIR;
    Type *type = concrete(b->instance, e->type);
    MirTypeId id = lowerType(m, b->instance, type);
    const MirRecord *r = mirRecord(m, id);
    size_t slot = mirFieldIndex(r, "$state");
    MirTypeId item = mirHandleElement(m, id, spec->role);
    if (!item || slot == SIZE_MAX || actuals->len != (spec->param == PT_VOID ? 0u : 1u))
        return emit(b, MIR_GAP, e->line, "synchronized-state");
    if (!mirProviderItem(m, spec->role, item))
        return emit(b, MIR_GAP, e->line, "message-needs-independent-storage");
    MirTypeId ptr = r->fields[slot].type;
    MirType state = *mirType(m, ptr);
    state.nullable = false;
    if (mirValueObligations(m, item).effective & MIR_VALUE_RELEASE)
        cleanupDecl(b, *(Type **)vecAt(&type->targs, 0), item);
    MirInst *capacity = !actuals->len ? NULL : expr(b, *(Expr **)vecAt(actuals, 0));
    if (!b->current) return NULL;
    MirInst *alloc = emit(b, MIR_ALLOC, e->line, spec->name);
    alloc->typeId = mirInternType(m, state);
    alloc->data.payload = id;
    if (capacity) mirAppendInput(b->arena, &alloc->inputs, capacity);
    MirInst *handle = emit(b, MIR_AGGREGATE, e->line, NULL);
    handle->typeId = id;
    MirPlace field = {MP_FIELD, {.key = "$state"}, handle, NULL};
    MirInst *save = accessPlace(b, MIR_STORE, e->line, field, ptr);
    save->value = alloc;
    save->isRef = true;
    useOrigin(b, save)->store = MIR_USE_FIELD;
    return handle;
}

/** @brief Send and version adoption consume a delivered value.
 * Other operations borrow only their receiver. */
static MirInst *syncCall(Builder *b, Expr *e, const MirDecl *decl, Vec *actuals, FuncDef *f) {
    ProviderId op = planProvider(f);
    const ProviderMethod *spec = providerMethod(op);
    if (spec && spec->hook == PH_CREATE && e->kind == EX_ASSOC) return newProvider(b, e, actuals, spec);
    if (!spec || !decl || e->kind != EX_METHOD || spec->hook == PH_CREATE ||
        actuals->len != (spec->param == PT_VOID ? 0u : 1u))
        return emit(b, MIR_GAP, e->line, "synchronized-operation");
    MirInst *self = lowerArgument(b, e->u.method.recv, decl, 0);
    if (!b->current) return NULL;
    const MirType *pointer = self ? mirType(b->moduleIR, self->typeId) : NULL;
    MirTypeId item = pointer ? mirHandleElement(b->moduleIR, pointer->element, spec->role) : 0;
    if (!mirProviderItem(b->moduleIR, spec->role, item))
        return emit(b, MIR_GAP, e->line, "message-needs-independent-storage");
    MirInst *v = NULL;
    if (actuals->len == 1) {
        Expr *value = *(Expr **)vecAt(actuals, 0);
        v = spec->transfer ? delivery(b, value) : expr(b, value);
        if (!b->current) return NULL;
        self = carry(b, self, e->line);
    }
    return providerInst(b, op, e->line, decl->returnType, self, v);
}
