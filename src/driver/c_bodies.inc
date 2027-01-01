/* The audit stream includes unused declarations. Target emission only sees
 * reachable definitions, so walk checked declarations before MIR pruning.
 * Keep the scanner's standalone ABI (including unused-parameter annotations). */
static const char *auditCType(Arena *arena, Type *t) {
    if (!t || t->kind == TY_VOID) return "void";
    if (t->kind == TY_REF) {
        const char *inner = auditCType(arena, t->inner);
        return inner ? arenaPrintf(arena, "%s *", inner) : NULL;
    }
    if (t->kind == TY_BUILTIN)
        return mcScalarType(&(MirType){.kind = MT_BUILTIN, .name = t->name});
    if (t->sdef && t->sdef->name) {
        if (!strcmp(t->sdef->name, "chan")) return "ExtcChan *";
        if (!strcmp(t->sdef->name, "shared")) return "ExtcCell *";
        if (!strcmp(t->sdef->name, "snapshot")) return "ExtcSnap *";
    }
    return NULL;
}

static bool auditCSignature(Arena *arena, FuncDef *f, Buf *sig) {
    const char *result = auditCType(arena, f->ret);
    if (!result) return false;
    bufPrintf(sig, "static inline %s extc_%s(", result, cBodyBaseName(f));
    if (!f->params.len) bufPuts(sig, "void");
    for (size_t i = 0; i < f->params.len; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        const char *name = p->cname ? p->cname : p->name;
        bool view = ttIsViewType(p->type);
        Type *type = view ? ttBase(*(Type **)vecAt(&p->type->targs, 0)) : p->type;
        const char *word = auditCType(arena, type);
        if (!word || !name) return false;
        if (i) bufPuts(sig, ", ");
        if (view)
            bufPrintf(sig, "__extc_c_unused %s *%s_data, __extc_c_unused int64_t %s_len", word, name, name);
        else
            bufPrintf(sig, "__extc_c_unused %s %s", word, name);
    }
    bufPuts(sig, ");");
    return true;
}

/* A record consists of a header and two byte-counted payloads. A prologue
 * has an empty signature. Never publish a partial manifest on a type error. */
static int emitCBodiesDump(FILE *out, Arena *arena, Module *m) {
    Buf records;
    bufInit(&records, arena);
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f || !f->cBody) continue;
        const char *file = f->srcPath ? f->srcPath : "<stdin>";
        Buf sig;
        bufInit(&sig, arena);
        if (!auditCSignature(arena, f, &sig)) {
            fprintf(stderr, "%s:%d: error: cannot describe inline C signature\n", file, f->line);
            return 1;
        }
        bufPrintf(&records, "##### body %s:%d function %s %zu %zu\n",
                  file, f->line, cBodyBaseName(f), sig.len, strlen(f->cBody));
        bufPutn(&records, sig.data, sig.len);
        bufPutc(&records, '\n');
        bufPuts(&records, f->cBody);
        bufPutc(&records, '\n');
    }
    for (size_t i = 0; i < m->cprologues.len; i++) {
        CBodyDecl *d = *(CBodyDecl **)vecAt(&m->cprologues, i);
        if (!d || !d->cText) continue;
        bufPrintf(&records, "##### body %s:%d prologue - 0 %zu\n\n",
                  d->cPath ? d->cPath : "<stdin>", d->line, strlen(d->cText));
        bufPuts(&records, d->cText);
        bufPutc(&records, '\n');
    }
    if (records.len && fwrite(records.data, 1, records.len, out) != records.len) return 1;
    return ferror(out) ? 1 : 0;
}
