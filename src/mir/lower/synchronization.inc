/* The checked protocol is consumed here. No downstream pass resolves a
 * method by spelling or needs the host representation of a synchronization object. */

/** @brief Allocate state independently of the value holding the handle.
 * Copies of that value preserve the hidden backing reference, including
 * when the copy travels through a return or a nested field. */
static MirInst *newSync(Builder *b, Expr *e, Vec *actuals) {
    MirModule *m = b->moduleIR;
    Type *type = concrete(b->instance, e->type);
    MirTypeId id = lowerType(m, b->instance, type);
    const MirRecord *r = mirRecord(m, id);
    size_t slot = mirFieldIndex(r, "$state");
    bool cell = r && r->role == MIR_ROLE_SHARED;
    MirTypeId item = mirHandleElement(m, id, cell ? MIR_ROLE_SHARED : MIR_ROLE_CHANNEL);
    if (!item || slot == SIZE_MAX || actuals->len != (cell ? 0u : 1u))
        return emit(b, MIR_UNKNOWN, e->line, "synchronized-state");
    if (cell ? !mirPublishable(m, item) : !mirSendable(m, item))
        return emit(b, MIR_UNKNOWN, e->line, "message-needs-independent-storage");
    MirTypeId ptr = r->fields[slot].type;
    MirType state = *mirType(m, ptr);
    state.nullable = false;
    if (mirValueObligations(m, item).effective & MIR_VALUE_RELEASE)
        cleanupDecl(b, *(Type **)vecAt(&type->targs, 0), item);
    MirInst *capacity = cell ? NULL : expr(b, *(Expr **)vecAt(actuals, 0));
    if (!b->current) return NULL;
    MirInst *alloc = emit(b, MIR_ALLOC, e->line, cell ? "shared" : "channel");
    alloc->typeId = mirInternType(m, state);
    alloc->data.payload = id;
    vecInit(&alloc->inputs, b->arena, sizeof(MirInst *));
    if (capacity) *(MirInst **)vecPush(&alloc->inputs) = capacity;
    placement(b, alloc, e, OBSERVE_CALL);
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
    int channel = planChanProto(f), cell = planCellProto(f), snapshot = planSnapProto(f);
    if ((channel == 1 || cell == 1) && e->kind == EX_ASSOC) return newSync(b, e, actuals);
    if (!decl || e->kind != EX_METHOD)
        return emit(b, MIR_UNKNOWN, e->line, "synchronized-operation");
    static const MirSync queueOps[] = {MIR_SEND, MIR_RECV, MIR_TRY_RECV, MIR_CLOSE, MIR_DESCRIPTOR};
    static const MirSync cellOps[] = {MIR_PUBLISH, MIR_SNAPSHOT, MIR_GENERATION, MIR_SHARED_READ, MIR_ADOPT};
    static const MirSync snapOps[] = {MIR_SNAPSHOT_LEN, MIR_SNAPSHOT_AT, MIR_SNAPSHOT_RELEASE, MIR_SNAPSHOT_CLONE};
    MirSync op;
    if (channel >= 2 && channel <= 6) op = queueOps[channel-2];
    else if (cell >= 2 && cell <= 6) op = cellOps[cell-2];
    else if (snapshot >= 1 && snapshot <= 4) op = snapOps[snapshot-1];
    else return emit(b, MIR_UNKNOWN, e->line, "synchronized-operation");
    MirInst *self = lowerArgument(b, e->u.method.recv, decl, 0);
    if (!b->current) return NULL;
    const MirType *pointer = self ? mirType(b->moduleIR, self->typeId) : NULL;
    MirExecutionRole role = channel ? MIR_ROLE_CHANNEL : cell ? MIR_ROLE_SHARED : MIR_ROLE_SNAPSHOT;
    MirTypeId item = pointer ? mirHandleElement(b->moduleIR, pointer->element, role) : 0;
    if (!item || (channel ? !mirSendable(b->moduleIR, item) : !mirPublishable(b->moduleIR, item)))
        return emit(b, MIR_UNKNOWN, e->line, "message-needs-independent-storage");
    MirInst *v = NULL;
    if (actuals->len == 1) {
        Expr *value = *(Expr **)vecAt(actuals, 0);
        v = (op == MIR_SEND || op == MIR_ADOPT) ? delivery(b, value) : expr(b, value);
        if (!b->current) return NULL;
        self = carry(b, self, e->line);
    }
    return syncInst(b, op, e->line, decl->returnType, self, v);
}
