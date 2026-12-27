/** @brief Expose one native key after checking all lexical boundaries. */
static MirInst *scalarBits(Builder *b, MirInst *v, int line) {
    MirTypeId id = v->typeId;
    while (mirType(b->moduleIR, id)->scalarParent) {
        id = mirType(b->moduleIR, id)->scalarParent;
        MirInst *raw = emit(b, MIR_CAST, line, NULL);
        raw->typeId = id;
        raw->data.nominalBoundary = true;
        vecInit(&raw->inputs, b->arena, sizeof(MirInst *));
        *(MirInst **)vecPush(&raw->inputs) = v;
        v = raw;
    }
    return v;
}

/* Emit only residual primitive tests. The operand is evaluated once,
 * before the option branches, including when failure is known statically. */
static void valueCondition(Builder *b, const ValueTest *test, MirPlace slot, MirTypeId id,
                           MirBlock *yes, MirBlock *no, int line) {
    if (test->lhs) {
        bool both = !strcmp(test->op, "&&");
        MirBlock *right = block(b, b->current->scope);
        valueCondition(b, test->lhs, slot, id, both ? right : yes, both ? no : right, line);
        b->current = right;
        valueCondition(b, test->rhs, slot, id, yes, no, line);
        return;
    }
    if (!test->op) {
        jump(b, test->values ? yes : no, line);
        return;
    }
    MirInst *v = accessPlace(b, MIR_LOAD, line, slot, id);
    v = scalarBits(b, v, line);
    id = v->typeId;
    if (!strcmp(mirType(b->moduleIR, id)->name, "bool")) {
        bool truth = !!test->bits == !strcmp(test->op, "==");
        end(b, MIR_BRANCH, line, v, truth ? yes : no, truth ? no : yes);
        return;
    }
    if (test->mask != UINT64_MAX) {
        MirInst *mask = emit(b, MIR_INT, line, NULL);
        mask->typeId = id;
        mask->data.integer = (int64_t)test->mask;
        v = nativeBinary(b, line, "&", v, mask);
        v->typeId = id;
    }
    MirInst *n = emit(b, MIR_INT, line, NULL);
    n->typeId = id;
    n->data.integer = (int64_t)test->bits;
    MirInst *cmp = nativeBinary(b, line, test->op, v, n);
    cmp->typeId = mirInternType(b->moduleIR, (MirType){.kind = MT_BUILTIN, .name = "bool"});
    end(b, MIR_BRANCH, line, cmp, yes, no);
}

static MirInst *optionValue(Builder *b, MirTypeId result, MirTypeId target, MirInst *v, int line) {
    Vec args;
    vecInit(&args, b->arena, sizeof(MirInst *));
    if (v) {
        MirInst *cast = emit(b, MIR_CAST, line, NULL);
        cast->typeId = target;
        cast->data.nominalBoundary = true;
        vecInit(&cast->inputs, b->arena, sizeof(MirInst *));
        *(MirInst **)vecPush(&cast->inputs) = v;
        *(MirInst **)vecPush(&args) = cast;
    }
    return variantValue(b, result, v ? "some" : "none", args, line);
}

static MirInst *constructOption(Builder *b, Expr *e, const Construction *p) {
    int line = e->line;
    if (requiresValue(b, p->scalar, e, DERIVE_PACK))
        return emit(b, MIR_UNKNOWN, line, "private-representation-construction");
    MirInst *v = expr(b, *(Expr **)vecAt(&e->u.assoc.args, 0));
    if (!v || !b->current) return NULL;
    MirTypeId result = lowerType(b->moduleIR, b->instance, e->type);
    MirTypeId target = lowerType(b->moduleIR, b->instance, p->scalar);
    if (!p->test) return optionValue(b, result, target, p->success ? v : NULL, line);
    MirPlace slot = snapshot(b, v, line);
    Join join = beginJoin(b, result);
    MirBlock *yes = block(b, b->current->scope);
    MirBlock *no = block(b, b->current->scope);
    valueCondition(b, p->test, slot, v->typeId, yes, no, line);
    b->current = yes;
    MirInst *payload = accessPlace(b, MIR_LOAD, line, slot, v->typeId);
    joinArm(b, join, optionValue(b, result, target, payload, line), line);
    b->current = no;
    joinArm(b, join, optionValue(b, result, target, NULL, line), line);
    return resumeJoin(b, join, line);
}
