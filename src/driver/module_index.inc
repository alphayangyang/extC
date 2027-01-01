/** @brief Native modules use the driver host ABI. Cross-target publication
 * requires separately attested target data and is deliberately unavailable. */
static const char *moduleHost(Arena *arena) {
    return arenaPrintf(arena, "%s-%s-%s-%s-%s-%u-%u-%u", hostPlatform.os,
        hostPlatform.cpu, hostPlatform.abi, hostPlatform.object, hostPlatform.endian,
        hostPlatform.pointerBytes, hostPlatform.pointerAlign, hostPlatform.longBytes);
}

/** @brief Emit an observational module index after full validation. No index
 * field is an authority for suppressing an ownership or GC check. */
static void indexString(Buf *b, const char *s) {
    bufPutc(b, '"');
    bufJsonEscape(b, s);
    bufPutc(b, '"');
}

/** @brief Encode formal positions without retaining MIR site numbers. */
static void indexOrigins(Buf *b, MirSet set, size_t count) {
    bufPutc(b, '[');
    for (MirSet p = set; p; p = p->rest) {
        if (p != set) bufPutc(b, ',');
        if (p->id < count) bufPrintf(b, "%zu", (size_t)p->id);
        else indexString(b, p->id == MIR_FRESH_SITE ? "fresh" : "other");
    }
    bufPutc(b, ']');
}

/** @brief Restrict the native object surface to non-nominal machine scalars. */
static const char *indexScalar(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    return t && t->kind == MT_BUILTIN && !t->nominal ? t->name : NULL;
}

/** @brief Render a closed value or read-only scalar loan in an interface. */
static const char *indexValue(Arena *a, MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (t && t->kind == MT_REF && !t->nullable && !t->writable) {
        const char *item = indexScalar(m, t->element);
        if (item) return arenaPrintf(a, "ref %s", item);
    }
    return indexScalar(m, id);
}

/** @brief Derive an exact return expression only from a complete straight-line
 * body. A singleton may-origin would not exclude a release, trap or loop. */
static void indexReturn(Buf *out, MirModule *m, MirBody *body) {
    if (body->blocks.len != 2) return;
    MirBlock *entry = *(MirBlock **)vecAt(&body->blocks, 0);
    MirBlock *exit = *(MirBlock **)vecAt(&body->blocks, 1);
    if (entry->term != MIR_JUMP || entry->yes != exit || !mirFinalReturn(exit) ||
        !exit->value || entry->code.len != 1 || exit->code.len != 2 ||
        !mirScopeEnter(*(MirInst **)vecAt(&entry->code, 0)) ||
        !mirScopeExit(*(MirInst **)vecAt(&exit->code, 1))) return;
    const MirInst *v = exit->value;
    if (v != *(MirInst **)vecAt(&exit->code, 0) || v->inputs.len) return;
    const MirType *t = mirType(m, body->decl->returnType);
    if (!t || t->kind != MT_REF || t->nullable || t->writable || !indexScalar(m, t->element)) return;
    if (v->opcode == MIR_ALLOC && !v->data.upgrade && !v->data.reuse && mirType(m, v->typeId)->kind == MT_REF &&
        mirType(m, v->typeId)->element == t->element) {
        bufPuts(out, ",\"recipe\":\"new\"");
    } else if (v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL && v->place.key) {
        for (size_t k = 0; k < body->params.len; k++) {
            const MirParam *p = vecAt(&body->params, k);
            if (p->typeId == body->decl->returnType && p->binding && !strcmp(p->binding, v->place.key))
                bufPrintf(out, ",\"recipe\":%zu", k);
        }
    }
}

/** @brief Extract only a finite decision tree of boolean parameter reads and
 * returned read-only loans. Never derive a must-return from a may-set. */
static bool indexLoanNode(Buf *out, MirModule *m, MirBody *fn, MirBlock *bb, size_t *budget) {
    if (!bb || !*budget) return false;
    --*budget;
    MirInst *v = NULL;
    for (size_t k = 0; k < bb->code.len; ++k) {
        MirInst *i = *(MirInst **)vecAt(&bb->code, k);
        if (mirScopeChange(i) && !i->inputs.len && !i->data.cancel) continue;
        if (v || i->opcode != MIR_LOAD || i->place.kind != MP_LOCAL || !i->place.key) return false;
        v = i;
    }
    if (bb->term == MIR_JUMP && !v) return indexLoanNode(out, m, fn, bb->yes, budget);
    if (!v || v != bb->value) return false;
    size_t p = 0;
    for (; p < fn->params.len; ++p) {
        MirParam *arg = vecAt(&fn->params, p);
        if (arg->typeId == v->typeId && arg->binding && !strcmp(arg->binding, v->place.key)) break;
    }
    if (p == fn->params.len) return false;
    if (out->len) bufPutc(out, ',');
    if (mirFinalReturn(bb) && v->typeId == fn->decl->returnType) {
        bufPrintf(out, "[\"r\",%zu]", p);
        return true;
    }
    const char *type = indexScalar(m, v->typeId);
    if (bb->term != MIR_BRANCH || !type || strcmp(type, "bool")) return false;
    bufPrintf(out, "[\"?\",%zu]", p);
    return indexLoanNode(out, m, fn, bb->yes, budget) && indexLoanNode(out, m, fn, bb->no, budget);
}

/** @brief Encode a complete two-block scalar CFG, with implicit entry/exit
 * scopes and final return. All operands are local positions, never UIDs. */
static void indexLinear(Buf *out, MirModule *m, MirBody *body) {
    const char *result = indexScalar(m, body->decl->returnType);
    if (!result || strcmp(result, "i64") || body->blocks.len != 2) return;
    MirBlock *head = *(MirBlock **)vecAt(&body->blocks, 0);
    MirBlock *tail = *(MirBlock **)vecAt(&body->blocks, 1);
    size_t n = tail->code.len;
    if (head->term != MIR_JUMP || head->yes != tail || head->code.len != 1 ||
        !mirScopeEnter(*(MirInst **)vecAt(&head->code, 0)) || !mirFinalReturn(tail) ||
        n < 2 || n > 127 || tail->value != *(MirInst **)vecAt(&tail->code, n-2) ||
        !mirScopeExit(*(MirInst **)vecAt(&tail->code, n-1))) return;
    Buf program;
    bufInit(&program, m->arena);
    for (size_t k = 0; k+1 < n; k++) {
        MirInst *v = *(MirInst **)vecAt(&tail->code, k);
        if (v->typeId != body->decl->returnType || v->id != k) return;
        if (k) bufPutc(&program, ',');
        if (v->opcode == MIR_LOAD && v->place.kind == MP_LOCAL && v->place.key) {
            size_t p = 0;
            for (; p < body->params.len; p++) {
                MirParam *arg = vecAt(&body->params, p);
                if (arg->binding && !strcmp(arg->binding, v->place.key)) break;
            }
            if (p == body->params.len) return;
            bufPrintf(&program, "[\"p\",%zu]", p);
        } else if (v->opcode == MIR_BINARY && v->inputs.len == 2 && !v->data.uncheckedBinary &&
                   v->name && strlen(v->name) == 1 && strchr("+-*", v->name[0])) {
            bufPrintf(&program, "[\"%s\",%zu,%zu]", v->name, v->inputs.data[0]->id, v->inputs.data[1]->id);
        } else return;
    }
    bufPrintf(out, ",\"linear\":[%s]", bufCstr(&program));
}

/** @brief Record module-local declarations independently of body enumeration. */
static int moduleIndex(Arena *arena, Module *source, Ctx *ctx, MirModule *m, MirAnalyses *a) {
    Buf out;
    bufInit(&out, arena);
    bufPuts(&out, "{\"schema\":1,\"module\":");
    indexString(&out, baseName(arena, ctx->path));
    bufPuts(&out, ",\"host\":");
    indexString(&out, moduleHost(arena));
    bufPuts(&out, ",\"scalarTypes\":[");
    bool hasType = false;
    for (size_t i = 0; i < source->types.len; i++) {
        TypeDef *t = *(TypeDef **)vecAt(&source->types, i);
        if (t->ctx != ctx || t->isPrivate || t->bounds || t->predicate || t->typeParams.len ||
            t->representation || t->aliasParent || t->generated || t->sealed) continue;
        if (t->aliasTarget && t->aliasTarget->kind != TY_UNRESOLVED && t->aliasTarget->kind != TY_BUILTIN) continue;
        const char *base = t->aliasTarget ? t->aliasTarget->name : t->scalarName;
        if (!base) continue;
        if (hasType) bufPutc(&out, ',');
        hasType = true;
        bufPutc(&out, '[');
        indexString(&out, t->name);
        bufPutc(&out, ',');
        indexString(&out, base);
        bufPrintf(&out, ",%d]", !!t->aliasTarget);
    }
    bufPutc(&out, ']');
    bufPuts(&out, ",\"functions\":[");
    bool comma = false;
    for (size_t k = 0; k < source->funcs.len; k++) {
        FuncDef *f = *(FuncDef **)vecAt(&source->funcs, k);
        if (!f || f->ctx != ctx || funcIsMethod(f) || f->targs.len) continue;
        if (comma) bufPutc(&out, ',');
        comma = true;
        bufPuts(&out, "{\"name\":");
        indexString(&out, f->name);
        bufPrintf(&out, ",\"private\":%d,\"staged\":%d,\"extern\":%d",
                  f->isPrivate, f->isComptime || f->typeParams.len || f->stagedBody, f->isExtern);
        for (size_t j = 0; j < m->bodies.len; j++) {
            MirBody *body = vecAt(&m->bodies, j);
            const MirDecl *d = body->decl;
            if (body->dependency || strcmp(d->name, f->name)) continue;
            const MirFacts *facts = mirFacts(a, j);
            const MirEffects *e = &facts->effects;
            const MirAbiLayout *abi = mirAbiLayout(a, d->id);
            const char *result = indexScalar(m, d->returnType);
            bool plain = !f->invalidates && !f->resourceProtocol && !f->packName &&
                !f->isExport && !d->unchecked && !d->threadUnsafe && !body->groups.len;
            for (size_t i = 0; i < f->params.len; i++) {
                Param *p = *(Param **)vecAt(&f->params, i);
                if (p->dflt || p->receives) plain = false;
            }
            const MirControl *control = mirControl(a, j);
            const MirGlobalEffects *globals = mirGlobalEffects(a, j);
            if (globals->threadUnsafe || globals->mutableAccess || globals->unknown ||
                abi->blocked || abi->ownerHomes || abi->reuse || facts->limit ||
                e->unknown || e->external || e->activates) plain = false;
            if (plain) indexReturn(&out, m, body);
            bufPrintf(&out, ",\"traps\":%u,\"neverReturns\":%d,\"mutableGlobal\":%d,\"slots\":%zu",
                      control->mayTrap, control->neverReturns, globals->mutableAccess, abi->paramCount);
            bufPuts(&out, ",\"access\":[");
            for (size_t i = 0; i < body->params.len; i++) {
                const MirParamContract *c = mirParamContract(a, body->id, i);
                if (i) bufPutc(&out, ',');
                bufPrintf(&out, "{\"mode\":%u,\"observed\":%u,\"indirect\":%d,\"gaps\":%u}",
                          (unsigned)c->mode, (unsigned)c->observed, mirAbiIndirect(abi, i), (unsigned)c->reasons);
            }
            bufPutc(&out, ']');
            bool leaf = plain && result && !e->allocates && !abi->firstParam &&
                !control->mayTrap && !control->neverReturns;
            bufPrintf(&out, ",\"home\":%s,\"first\":%zu,\"args\":[",
                      abi->home == SIZE_MAX ? "false" : "true", abi->firstParam);
            for (size_t i = 0; i < body->params.len; i++) {
                const MirParam *p = vecAt(&body->params, i);
                const char *t = indexScalar(m, p->typeId);
                if (!t || mirAbiIndirect(abi, i)) leaf = false;
                if (i) bufPutc(&out, ',');
                bufPutc(&out, '[');
                indexString(&out, p->name);
                bufPutc(&out, ',');
                t = indexValue(arena, m, p->typeId);
                indexString(&out, t ? t : "");
                bufPutc(&out, ']');
            }
            bufPuts(&out, "],\"stores\":[");
            for (size_t i = 0; i < body->params.len; i++) {
                if (i) bufPutc(&out, ',');
                indexOrigins(&out, e->stores ? e->stores[i] : NULL, body->params.len);
            }
            bufPuts(&out, "],\"returns\":");
            result = indexValue(arena, m, d->returnType);
            indexString(&out, result ? result : "");
            bufPrintf(&out, ",\"unknown\":%d,\"alloc\":%d,\"external\":%u,\"result\":",
                      facts->limit || e->unknown, e->allocates, e->external);
            indexOrigins(&out, e->result, body->params.len);
            bufPuts(&out, ",\"retained\":");
            indexOrigins(&out, e->retained, body->params.len);
            bufPuts(&out, ",\"writes\":");
            indexOrigins(&out, e->writes, body->params.len);
            bufPuts(&out, ",\"calls\":[");
            bool first = true;
            for (size_t n = 0; n < body->blocks.len; n++) {
                MirBlock *bb = *(MirBlock **)vecAt(&body->blocks, n);
                for (size_t l = 0; l < bb->code.len; l++) {
                    const MirInst *i = *(MirInst **)vecAt(&bb->code, l);
                    if (i->opcode == MIR_CALL) {
                        size_t to = mirCallee(m, i);
                        const MirBody *target = to < m->bodies.len ? vecAt(&m->bodies, to) : NULL;
                        if (!first) bufPutc(&out, ',');
                        first = false;
                        indexString(&out, target ? target->decl->name : "<boundary>");
                    }
                    if (!(mirOperation(i->opcode) == MIR_CONST || mirScopeEnter(i) || mirScopeExit(i) ||
                          (i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL) ||
                          mirOperation(i->opcode) == MIR_COMPUTE)) leaf = false;
                }
            }
            bufPrintf(&out, "],\"scalarLeaf\":%s", leaf ? "true" : "false");
            if (plain && result && !strcmp(result, "ref i64") && !e->allocates &&
                !e->writes && !control->mayTrap && body->blocks.len) {
                Buf tree;
                bufInit(&tree, arena);
                size_t budget = 126;
                if (indexLoanNode(&tree, m, body, *(MirBlock **)vecAt(&body->blocks, 0), &budget))
                    bufPrintf(&out, ",\"loanTree\":[%s]", bufCstr(&tree));
            }
            if (leaf) indexLinear(&out, m, body);
            break;
        }
        bufPutc(&out, '}');
    }
    bufPuts(&out, "]}\n");
    return fwrite(out.data, 1, out.len, stdout) == out.len ? 0 : 1;
}

/** @brief Seal only the bottom element of the owner/global lattices. A
 * context-specific placement, borrow, or root map must never cross clients. */
static void sealScalarSummaries(MirModule *unit, MirOrigins *origins, MirAnalyses *a, Vec *modules) {
    for (size_t j=0; j<unit->bodies.len; ++j) {
        MirBody *fn=vecAt(&unit->bodies,j);
        if (!fn->summaryOffset) continue;
        const MirActivity *owners=mirActivity(a,j);
        const MirGlobalEffects *effects=mirGlobalEffects(a,j);
        if (!owners || owners->blocked || owners->failure || owners->count || owners->reserved ||
            !effects || effects->threadUnsafe || effects->unknown || effects->mutableAccess) continue;
        size_t i=0;
        while (i<unit->globals.len && !effects->access[i]) ++i;
        if (i<unit->globals.len) continue;
        const char *file=*(const char **)vecAt(&origins->files,j);
        for (size_t k=0; k<modules->len; ++k) {
            Ctx *ctx=*(Ctx **)vecAt(modules,k);
            if (!ctx || !ctx->sdkLowered || strcmp(ctx->path,file)) continue;
            if (fn->summaryOffset<ctx->sdkLowered->len)
                ctx->sdkLowered->data[fn->summaryOffset]=1;
            break;
        }
    }
}

/** @brief Describe checked input lexemes for a relocatable staged module.
 * Only byte ranges leave the compiler. No persisted type or effect is trusted. */
static int moduleLexemes(Arena *a, Vec *modules) {
    Buf out;
    bufInit(&out, a);
    bufPuts(&out, "[");
    bool comma = false;
    for (size_t i = 0; i < modules->len; i++) {
        Ctx *ctx = *(Ctx **)vecAt(modules, i);
        if (!ctx || !strcmp(ctx->path, PRELUDE_PATH)) continue;
        if (comma) bufPutc(&out, ',');
        comma = true;
        bufPuts(&out, "{\"path\":");
        indexString(&out, ctx->path);
        /* Retain the dependency edge without pretending this is a source file. */
        if (!strncmp(ctx->src, "!extc-", 6)) {
            bufPuts(&out, ",\"binary\":true}");
            continue;
        }
        if (ctx->sdkLowered) {
            bufPuts(&out, ",\"checked\":\"");
            for (size_t k = 0; ctx->sdkCapture && k < ctx->sdkCapture->len; ++k)
                bufPrintf(&out, "%02x", (unsigned char)ctx->sdkCapture->data[k]);
            bufPuts(&out, "\",\"mir\":\"");
            for (size_t k = 0; k < ctx->sdkLowered->len; ++k)
                bufPrintf(&out, "%02x", (unsigned char)ctx->sdkLowered->data[k]);
            bufPutc(&out, '"');
        }
        Vec tokens;
        vecInit(&tokens, a, sizeof(Token));
        lexAll(ctx, &tokens);
        if (ctx->hasError) return 1;
        Sha256 hash;
        unsigned char bytes[32];
        char hex[65];
        sha256Init(&hash);
        sha256Update(&hash, ctx->src, ctx->srcLen);
        sha256Final(&hash, bytes);
        sha256Hex(bytes, hex);
        bufPrintf(&out, ",\"sha256\":\"%s\",\"spans\":[", hex);
        bool first = true;
        for (size_t j = 0; j < tokens.len; j++) {
            Token *t = vecAt(&tokens, j);
            if (t->kind == TK_NEWLINE || t->kind == TK_EOF) continue;
            if (t->span.begin >= t->span.end || t->span.end > ctx->srcLen) return 1;
            bufPrintf(&out, "%s[%u,%u]", first ? "" : ",", t->span.begin, t->span.end);
            first = false;
        }
        bufPuts(&out, "],\"lines\":[");
        first = true;
        for (size_t j = 0; j < tokens.len; j++) {
            Token *t = vecAt(&tokens, j);
            if (t->kind != TK_NEWLINE) continue;
            bufPrintf(&out, "%s%zu", first ? "" : ",", j);
            first = false;
        }
        bufPuts(&out, "]}");
    }
    bufPuts(&out, "]\n");
    return fwrite(out.data, 1, out.len, stdout) == out.len ? 0 : 1;
}

/** @brief Freeze closed integer globals using exactly the static evaluator
 * used by the production MIR lowering. The wire format is endian-neutral. */
static int moduleTables(Arena *a, Module *root, MirModule *unit) {
    Buf out;
    bufInit(&out, a);
    if (!root->globals.len || root->globals.len > 127 || root->funcs.len || root->uses.len ||
        root->structs.len || root->types.len || root->traits.len || root->impls.len ||
        root->cprologues.len || root->declName) return 1;
    bufPutc(&out, (char)root->globals.len);
    for (size_t j = 0; j < root->globals.len; j++) {
        GlobalDef *g = *(GlobalDef **)vecAt(&root->globals, j);
        Type *t = g->ann;
        int bits;
        bool sign;
        if (!g->isConst || g->mut || g->isPrivate || g->isComptime || !g->init ||
            g->init->kind != EX_ARRAYLIT || !t || t->kind != TY_ARRAY ||
            !t->inner || t->inner->kind != TY_BUILTIN || t->inner->scalarBase ||
            !cxIntTypeName(t->inner->name, &bits, &sign) || t->asize < 1 ||
            (size_t)t->asize != g->init->u.arraylit.elems.len ||
            t->asize > 16777216 || strlen(g->name) > 127) return 1;
        bufPutc(&out, (char)strlen(g->name));
        bufPuts(&out, g->name);
        bufPutc(&out, (char)strlen(t->inner->name));
        bufPuts(&out, t->inner->name);
        bufPrintf(&out, "%08x%08x", (unsigned)g->line, (unsigned)t->asize);
        MirTypeId elem = mirInternType(unit, (MirType){.kind=MT_BUILTIN, .name=t->inner->name});
        for (size_t k = 0; k < (size_t)t->asize; ++k) {
            Expr *v = *(Expr **)vecAt(&g->init->u.arraylit.elems, k);
            MirConstant c;
            if (mirFoldStatic(unit, elem, v, &c, NULL, NULL) || c.kind != MC_BITS) return 1;
            for (int shift = bits-4; shift >= 0; shift -= 4)
                bufPutc(&out, "0123456789abcdef"[(c.bits >> shift) & 15]);
        }
    }
    Sha256 hash;
    unsigned char digest[32];
    char hex[65];
    sha256Init(&hash);
    sha256Update(&hash, out.data, out.len);
    sha256Final(&hash, digest);
    sha256Hex(digest, hex);
    if (printf("!extc-data-v1\n%s", hex) < 0) return 1;
    return fwrite(out.data, 1, out.len, stdout) == out.len ? 0 : 1;
}
