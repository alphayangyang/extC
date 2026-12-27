/* Bound callbacks without publishing any argument or adding heap edges. */
static bool leafCallback(MirModule *m, const MirDecl *d) {
    const MirType *result = mirType(m,d->returnType);
    if (!result || (result->kind != MT_BUILTIN && result->kind != MT_VOID)) return false;
    MirBody *body = vecAt(&m->bodies,d->bodyId);
    for (size_t k = 0; k < body->blocks.len; ++k) {
        MirBlock *b = *(MirBlock **)vecAt(&body->blocks,k);
        if (b->term == MIR_SUSPEND) return false;
        for (size_t n = 0; n < b->code.len; ++n) {
            MirInst *i = *(MirInst **)vecAt(&b->code,n);
            switch (i->opcode) {
            case MIR_INT: case MIR_FLOAT: case MIR_BOOL: case MIR_NULL:
            case MIR_BINARY: case MIR_UNARY: case MIR_IS_VARIANT:
            case MIR_ARENA_ENTER: case MIR_ARENA_EXIT: break;
            case MIR_LOAD:
                if (i->place.kind == MP_GLOBAL) return false;
                break;
            case MIR_STORE:
                if (i->place.kind == MP_LOCAL) break;
                /* Clearing a field cannot add a heap edge. */
                if (i->place.kind != MP_FIELD || i->value->opcode != MIR_NULL ||
                    i->place.base->opcode != MIR_LOAD || i->place.base->place.kind != MP_LOCAL) return false;
                break;
            default: return false;
            }
        }
    }
    return true;
}

/* Index only local function slots. A second definition, an address or a
 * continuation makes the slot ineligible, even if it happens after a call. */
typedef struct { const char *key; MirInst *value; } CallbackDefinition;

static int callbackOrder(const void *x, const void *y) {
    return strcmp(((const CallbackDefinition *)x)->key, ((const CallbackDefinition *)y)->key);
}

static void indexCallbacks(MirModule *m, MirBody *fn, Vec *defs) {
    vecInit(defs, m->arena, sizeof(CallbackDefinition));
    for (size_t k = 0; k < fn->blocks.len; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        for (size_t n = 0; n < b->code.len; n++) {
            MirInst *i = *(MirInst **)vecAt(&b->code, n);
            if (i->place.kind != MP_LOCAL || i->opcode == MIR_LOAD) continue;
            const MirType *t = mirType(m, i->typeId);
            if (t && i->opcode == MIR_ADDR) t = mirType(m, t->element);
            if (!t || t->kind != MT_FUNCTION) continue;
            bool init = i->opcode == MIR_STORE && i->declaration && !i->data.join;
            *(CallbackDefinition *)vecPush(defs) = (CallbackDefinition){i->place.key, init ? i->value : NULL};
        }
    }
    if (defs->len > 1) qsort(defs->data, defs->len, sizeof(CallbackDefinition), callbackOrder);
}

/* Follow pure immutable copies. A local load alone says nothing about the
 * identity of a formal or the active predecessor of a join. */
static MirInst *callbackSource(MirModule *m, Vec *tables, MirBody *fn, MirInst *v) {
    if (!v || v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL) return v;
    Vec *defs = &tables[fn->id];
    if (!defs->elemSize) indexCallbacks(m, fn, defs);
    const CallbackDefinition *items = (const CallbackDefinition *)defs->data;
    for (size_t depth = 0; depth < defs->len && v->opcode == MIR_LOAD; depth++) {
        if (v->place.kind != MP_LOCAL || v->data.join || v->isRef) return NULL;
        size_t lo = 0, hi = defs->len;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (strcmp(items[mid].key, v->place.key) < 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo == defs->len || strcmp(items[lo].key, v->place.key) ||
            (lo + 1 < defs->len && !strcmp(items[lo + 1].key, v->place.key))) return NULL;
        MirInst *source = items[lo].value;
        if (!source || source->typeId != v->typeId) return NULL;
        v = source;
    }
    return v;
}

/* A code address must agree with the exact native signature, including
 * nominal identities. Keep C and closure adapters on their original path. */
static const MirDecl *callbackTarget(MirModule *m, MirInst *v, MirInst *call) {
    if (!v || v->opcode != MIR_SCALAR || !v->data.function ||
        v->typeId != call->calleeValue->typeId) return NULL;
    const MirDecl *next = mirDecl(m, v->data.function - 1);
    if (!next || next->abi != MIR_ABI_NATIVE || next->bodyId >= m->bodies.len ||
        next->emptyEnvironment || next->closure || next->incomingBindings ||
        next->returnType != call->typeId || next->parameterTypes.len != call->inputs.len) return NULL;
    /* The code pointer and declaration have identical signatures. An
     * actual argument can still have a stronger permission (mut slice to
     * read-only slice) or a narrower numeric type. Use the direct-call
     * predicate, never the C boundary's pointer erasure. */
    const MirType *sig = mirType(m, v->typeId);
    if (!sig || sig->kind != MT_FUNCTION || sig->element != next->returnType ||
        sig->argCount != call->inputs.len) return NULL;
    for (size_t x = 0; x < call->inputs.len; x++) {
        MirTypeId param = ((const MirTypeId *)next->parameterTypes.data)[x];
        if (sig->argIds[x] != param ||
            !mirAssignable(m, param, *(MirInst **)vecAt(&call->inputs, x))) return NULL;
    }
    return next;
}

/* Resolve immutable callback formals in closed native procedures. Multiple
 * literal targets keep their dispatch and may share a retention bound. */
static const MirDecl *uniqueCallback(MirModule *m, Vec *tables, MirBody *fn, MirInst *call, MirCallSite *site) {
    MirInst *load = call->calleeValue;
    const MirDecl *local = callbackTarget(m, callbackSource(m, tables, fn, load), call);
    if (local) return local;
    const MirDecl *d = fn->decl;
    if (!load || load->opcode != MIR_LOAD || load->place.kind != MP_LOCAL ||
        d->addressed || d->boundary || d->command || d->closure || d->resumes || d->resourceHook ||
        d->abi != MIR_ABI_NATIVE || !strcmp(d->name,"main")) return NULL;
    size_t arg = 0;
    while (arg < fn->params.len && strcmp(((MirParam *)vecAt(&fn->params,arg))->binding,load->place.key)) ++arg;
    if (arg == fn->params.len) return NULL;
    for (size_t j = 0; j < m->declarations.len; ++j) {
        const MirDispatch *dispatch = mirDecl(m,j)->dispatch;
        for (size_t k = 0; dispatch && k < dispatch->count; ++k)
            if (dispatch->targets[k] == d->id) return NULL;
    }
    const MirDecl *target = NULL;
    bool multiple = false, leaves = true;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *caller = vecAt(&m->bodies,j);
        for (size_t k = 0; k < caller->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&caller->blocks,k);
            for (size_t n = 0; n < b->code.len; ++n) {
                MirInst *i = *(MirInst **)vecAt(&b->code,n);
                if (caller == fn && i->place.kind == MP_LOCAL && i->opcode != MIR_LOAD &&
                    !strcmp(i->place.key,load->place.key)) return NULL;
                if (i->opcode != MIR_CALL || mirCallSite(m,i)->declId != d->id) continue;
                if (mirCallee(m,i) != fn->id || arg >= i->inputs.len) return NULL;
                MirInst *v = *(MirInst **)vecAt(&i->inputs,arg);
                const MirDecl *next = callbackTarget(m, callbackSource(m, tables, caller, v), call);
                if (!next) return NULL;
                multiple |= target && next != target;
                leaves &= leafCallback(m,next);
                target = next;
            }
        }
    }
    if (multiple) {
        site->nonRetainingLeaves = leaves;
        return NULL;
    }
    return target;
}

static bool resolveCallbacks(MirModule *m) {
    bool changed = false;
    Vec *tables = NULL;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies,j);
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks,k);
            for (size_t n = 0; n < b->code.len; ++n) {
                MirInst *i = *(MirInst **)vecAt(&b->code,n);
                if (i->opcode != MIR_CALL || !i->calleeValue) continue;
                MirCallSite *site = vecAt(&m->calls,i->callId);
                if (!site->signature || site->slot) continue;
                if (!tables) tables = arenaAllocZero(m->arena, m->bodies.len * sizeof(Vec));
                const MirDecl *target = uniqueCallback(m, tables, fn, i, site);
                if (!target) continue;
                site->kind = MIR_CALL_DIRECT;
                site->abi = MIR_ABI_NATIVE;
                site->signature = 0;
                site->declId = target->id;
                i->calleeValue = NULL;
                i->name = target->name;
                changed = true;
            }
        }
    }
    if (changed) mirChanged(m);
    return changed;
}
