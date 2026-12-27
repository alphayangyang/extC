/* ============================================================================
 * cg/205-comptime.inc -- value-level comptime, the code generation half.
 *
 * The checker records one site per call of a `@comptime` function made from run-time code,
 * with constant arguments, and stores the site id on the call expression (the plan layer).
 * The product never calls that function at run time: each site becomes one constant object,
 * and the call expression becomes a read of it.
 *
 * The value is produced by a second emission of the same program: with `Ctx.ctRunner` set, the
 * entry function's body is replaced by a runner that evaluates every site once and writes the
 * raw bytes to a file named by `EXTC_COMPTIME_OUT`. The driver compiles and runs it under a
 * CPU and memory budget, then hands the bytes to the plan through `planCtSetResult` and
 * generates the product. Both emissions are compiled by the same host C compiler for the same
 * target, so `sizeof` and field offsets agree by construction: the compiler never needs to know
 * a layout. That is also why the interface is bytes and not text.
 *
 * Padding is part of those bytes, so the packer zeroes the buffer before copying the leaves.
 * Indeterminate padding would make two builds of the same program differ byte for byte.
 * ========================================================================== */

/**
 * @brief Whether a type is written down by copying one whole C object.
 *
 * Scalars and payload-free enums are one object each. Everything else (arrays, structs) is
 * walked field by field so that padding never enters the byte stream.
 *
 * @param t The type to classify; NULL counts as a leaf.
 * @return  True when the packer may `memcpy` the whole value.
 */
static bool ctPackLeaf(Type *t) {
    if (!t) return true;
    if (t->kind == TY_BUILTIN) return true;
    if (t->kind == TY_ENUM) {
        TypeDef *td = t->edef;
        if (!td) return true;
        for (size_t i = 0; i < td->variants.len; i++) {
            Variant *v = *(Variant **)vecAt(&td->variants, i);
            if (v && v->types.len > 0) return false;   /* a payload enum is a tag and a union */
        }
        return true;
    }
    return false;
}

/**
 * @brief Whether a leaf is a floating type.
 *
 * @param t The leaf type; a NULL type is not a float.
 * @return  True for `f32` and `f64`.
 */
static bool ctPackFloat(Type *t) {
    return t && (ttIs(t, "f32") || ttIs(t, "f64"));
}

/**
 * @brief Refuse to write a non-finite float into the value stream.
 *
 * The boundary promises finite floats: the bit pattern of nan and inf is not part
 * of the language value set, so the evaluator refuses the value instead of carrying
 * bytes the product could only reinterpret.
 *
 * @param g    Generator state.
 * @param expr C expression holding the float value.
 */
static void ctEmitFloatCheck(CG *g, const char *expr) {
    cgLine(g, "if (!__builtin_isfinite(%s)) {", expr);
    g->indent++;
    cgLine(g, "fputs(\"comptime result contains a non-finite float\", stderr);");
    cgLine(g, "fputc(10, stderr);");
    cgLine(g, "exit(1);");
    g->indent--;
    cgLine(g, "}");
}
/**
 * @brief Resolve one field's type in an instance of a generic struct.
 *
 * @param g    Generator state, for the type table.
 * @param base The struct instance being packed, or NULL for the declaration itself.
 * @param sd   The struct declaration.
 * @param fd   The field to resolve.
 * @return     The field's type with the instance's arguments substituted.
 */
static Type *ctPackFieldType(CG *g, Type *base, StructDef *sd, FieldDef *fd) {
    if (!fd) return NULL;
    if (base && base->kind == TY_GENERIC && base->sdef == sd &&
        base->targs.len == sd->typeParams.len)
        return ttSubstitute(g->tt, fd->type, &sd->typeParams, &base->targs);
    return fd->type;
}

/**
 * @brief Index of a type's pack helper, adding the type to the worklist when it is new.
 *
 * @param g Generator state; `ctPackTypes` is the worklist.
 * @param t The type to look up.
 * @return  Its index, which is also the helper's number.
 */
static int ctPackIndexOf(CG *g, Type *t) {
    for (size_t i = 0; i < g->ctPackTypes.len; i++)
        if (*(Type **)vecAt(&g->ctPackTypes, i) == t) return (int)i;
    *(Type **)vecPush(&g->ctPackTypes) = t;
    return (int)g->ctPackTypes.len - 1;
}

/**
 * @brief Register the pack helper of a type and of every aggregate inside it.
 *
 * The helper bodies call each other, so every type has to be known before the first body is
 * written; C also wants a declaration before the call.
 *
 * @param g     Generator state; `ctPackTypes` receives the types.
 * @param t     The type to register.
 * @param depth Recursion guard; a value type cannot contain itself, so this only stops a
 *              malformed program.
 */
static void ctPackCollect(CG *g, Type *t, int depth) {
    if (!t || depth > 32) return;
    ctPackIndexOf(g, t);
    if (t->kind == TY_ARRAY) {
        if (!ctPackLeaf(t->inner)) ctPackCollect(g, t->inner, depth + 1);
        return;
    }
    if (t->kind != TY_STRUCT && t->kind != TY_GENERIC) return;
    StructDef *sd = t->sdef;
    if (!sd) return;
    for (size_t i = 0; i < sd->fields.len; i++) {
        FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
        Type *ft = ctPackFieldType(g, t, sd, fd);
        if (!ctPackLeaf(ft)) ctPackCollect(g, ft, depth + 1);
    }
}

/**
 * @brief Emit one pack helper: zero the buffer, then copy every leaf into place.
 *
 * @param g   Generator state; the helper is appended to `g->out`.
 * @param t   The type the helper packs.
 * @param idx The helper's number.
 */
static void ctEmitPackBody(CG *g, Type *t, int idx) {
    const char *ct = cType(g, t);
    cgLine(g, "static void __extc_ct_pack_%d(unsigned char *b, const %s *v) {", idx, ct);
    g->indent++;
    cgLine(g, "memset(b, 0, sizeof *v);");
    if (t->kind == TY_ARRAY) {
        if (ctPackLeaf(t->inner)) {
            if (ctPackFloat(t->inner)) {
                cgLine(g, "for (int64_t i = 0; i < %lld; i++)", (long long)t->asize);
                g->indent++;
                ctEmitFloatCheck(g, "v->data[i]");
                g->indent--;
            }
            cgLine(g, "memcpy(b, v->data, sizeof v->data);");
        } else {
            int ei = ctPackIndexOf(g, t->inner);
            cgLine(g, "for (int64_t i = 0; i < %lld; i++) __extc_ct_pack_%d(b + (size_t)i * sizeof v->data[0], &v->data[i]);",
                   (long long)t->asize, ei);
        }
    } else if (t->kind == TY_STRUCT || t->kind == TY_GENERIC) {
        StructDef *sd = t->sdef;
        for (size_t i = 0; sd && i < sd->fields.len; i++) {
            FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
            Type *ft = ctPackFieldType(g, t, sd, fd);
            if (ctPackLeaf(ft)) {
                if (ctPackFloat(ft)) ctEmitFloatCheck(g, arenaPrintf(g->arena, "v->%s", fd->name));
                cgLine(g, "memcpy(b + offsetof(%s, %s), &v->%s, sizeof v->%s);", ct, fd->name, fd->name, fd->name);
            } else {
                int fi = ctPackIndexOf(g, ft);
                cgLine(g, "__extc_ct_pack_%d(b + offsetof(%s, %s), &v->%s);", fi, ct, fd->name, fd->name);
            }
        }
    } else {
        if (ctPackFloat(t)) ctEmitFloatCheck(g, "*v");
        cgLine(g, "memcpy(b, v, sizeof *v);");
    }
    g->indent--;
    cgLine(g, "}");
}

/**
 * @brief Emit the pack helpers every recorded site needs, with declarations first.
 *
 * @param g Generator state; `ctPackTypes` is filled here and the helpers go to `g->out`.
 */
static void ctEmitPackTypes(CG *g) {
    for (int id = 0; id < planCtCount(); id++) {
        const CtSite *s = planCtAt(id);
        if (s && s->siteType) ctPackCollect(g, s->siteType, 0);
    }
    for (size_t i = 0; i < g->ctPackTypes.len; i++) {
        Type *t = *(Type **)vecAt(&g->ctPackTypes, i);
        cgLine(g, "static void __extc_ct_pack_%d(unsigned char *b, const %s *v);", (int)i, cType(g, t));
    }
    for (size_t i = 0; i < g->ctPackTypes.len; i++) {
        Type *t = *(Type **)vecAt(&g->ctPackTypes, i);
        ctEmitPackBody(g, t, (int)i);
    }
}

/**
 * @brief Emit the writer the runner uses to hand one site's bytes back to the driver.
 *
 * The file is named by `EXTC_COMPTIME_OUT` and opened on the first record; the magic number
 * lets the driver reject a file some other program wrote. Each record is `id`, byte count, then
 * the bytes, all in the host's byte order, which both sides share because both run on the host.
 *
 * @param g Generator state; the writer goes to `g->out`.
 */
static void ctEmitWriter(CG *g) {
    cgLine(g, "static FILE *__extc_ct_out;");
    cgLine(g, "");
    cgLine(g, "static void extc_ct_write(unsigned int id, const unsigned char *b, unsigned int n) {");
    g->indent++;
    cgLine(g, "if (!__extc_ct_out) {");
    g->indent++;
    cgLine(g, "const char *p = getenv(\"EXTC_COMPTIME_OUT\");");
    cgLine(g, "if (!p) { fprintf(stderr, \"extc: EXTC_COMPTIME_OUT is not set\\n\"); exit(1); }");
    cgLine(g, "__extc_ct_out = fopen(p, \"wb\");");
    cgLine(g, "if (!__extc_ct_out) { fprintf(stderr, \"extc: cannot write the build-time value file\\n\"); exit(1); }");
    cgLine(g, "if (fwrite(\"EXTCCMP1\", 1, 8, __extc_ct_out) != 8) exit(1);");
    g->indent--;
    cgLine(g, "}");
    cgLine(g, "if (fwrite(&id, sizeof id, 1, __extc_ct_out) != 1) exit(1);");
    cgLine(g, "if (fwrite(&n, sizeof n, 1, __extc_ct_out) != 1) exit(1);");
    cgLine(g, "if (n && fwrite(b, 1, n, __extc_ct_out) != n) exit(1);");
    cgLine(g, "fflush(__extc_ct_out);");
    g->indent--;
    cgLine(g, "}");
}

/* A constant object's identity in the product: the C type it is read as, and the bytes written
 * into it. Two records with the same pair are the same object. */
typedef struct {
    Type                *constType;
    const unsigned char *b;
    size_t               n;
    const char          *objName;  /* the C object the site reads through .v */
    const char          *extSym;   /* non-NULL when an assembly side file defines the bytes */
} CtConst;

/**
 * @brief Emit the product's constants: one union object per distinct value.
 *
 * The union is what keeps the generated C defined: writing the `unsigned char` member and then
 * reading the value member is type punning through a union, which the C standard allows; casting
 * the byte array instead would be undefined behaviour. The compiler writes the bytes it was
 * handed and never spells a field, so no layout knowledge lives in extC.
 *
 * One object per distinct (type, bytes) pair, not per site: the same call written twice is one
 * constant, and two calls that happen to produce the same value are one constant too, because the
 * product never needs to tell them apart. `g->ctConstOf` records the object each site reads.
 *
 * @param g Generator state; the constants go to `g->out`, ahead of every body that reads them.
 */
static void ctEmitConstants(CG *g) {
    int sites = planCtCount();
    g->ctConstOf = arenaAllocZero(g->arena, (size_t)(sites > 0 ? sites : 1) * sizeof *g->ctConstOf);
    g->ctSiteName = arenaAllocZero(g->arena,
                                   (size_t)(sites > 0 ? sites : 1) * sizeof *g->ctSiteName);
    Vec done;
    vecInit(&done, g->arena, sizeof(CtConst));
    for (int id = 0; id < sites; id++) {
        const CtSite *s = planCtAt(id);
        if (!s) continue;
        size_t n = 0;
        const unsigned char *b = planCtResult(id, &n);
        if (!b || n == 0) {
            ctxError(g->ctx, s->line ? s->line : 1, 1,
                     "The build-time evaluation has to hand every site a value. This is an extc bug; report the program.",
                     "comptime site %d has no value", id);
            continue;
        }
        /* A side-file value already has its name and does not pay for the bytes twice; an
         * inline value is named by its object number. Two side-file sites share an object when
         * the driver gave them the same symbol (it deduplicates by type and bytes), so the
         * string is the identity there. */
        const char *extSym = planCtExternal(id);
        int obj = -1;
        for (size_t k = 0; k < done.len; k++) {
            const CtConst *c = (const CtConst *)vecAt(&done, k);
            if (extSym || c->extSym) {
                if (extSym && c->extSym && strcmp(c->extSym, extSym) == 0) { obj = (int)k; break; }
            } else if (c->constType == s->siteType && c->n == n && memcmp(c->b, b, n) == 0) {
                obj = (int)k;
                break;
            }
        }
        if (obj < 0) {
            obj = (int)done.len;
            CtConst c;
            c.constType = s->siteType;
            c.b = b;
            c.n = n;
            c.extSym = extSym;
            c.objName = extSym ? extSym : arenaPrintf(g->arena, "__extc_ct_%d", obj);
            *(CtConst *)vecPush(&done) = c;
            cgLine(g, "");
            cgLine(g, "/* comptime: %s:%d */", s->siteFile ? s->siteFile : "?", s->line);
            if (extSym) {
                cgLine(g, "extern const union { unsigned char b[%lu]; %s v; } %s;",
                       (unsigned long)n, cType(g, s->siteType), extSym);
            } else {
                cgLine(g, "static EXTC_UNUSED const union { unsigned char b[%lu]; %s v; } %s = { .b = {",
                       (unsigned long)n, cType(g, s->siteType), c.objName);
                g->indent++;
                Buf row;
                bufInit(&row, g->arena);
                for (size_t i = 0; i < n; i++) {
                    bufPrintf(&row, "0x%02x,", (unsigned)b[i]);
                    if ((i + 1) % 16 == 0 || i + 1 == n) {
                        cgLine(g, "%s", bufCstr(&row));
                        bufInit(&row, g->arena);
                    }
                }
                g->indent--;
                cgLine(g, "} };");
            }
        }
        g->ctConstOf[id] = obj;
        g->ctSiteName[id] = ((const CtConst *)vecAt(&done, (size_t)obj))->objName;
    }
}

/**
 * @brief Emit assignments for `@comptime` module-level bindings.
 *
 * A build-time value is not a C constant expression: the constant is a const object read through
 * a union member, so a global that holds one cannot keep a static initializer. It is declared
 * uninitialized and filled once, at the first entry function, through an idempotent helper.
 * Uniform for `let`, `const` and `var`: immutability is the checker's promise, not C's `const`.
 *
 * @param g Generator state; the helper goes to `g->out` after the globals and the prototypes.
 * @param m The current module, whose `globals` are the candidates.
 */
static void ctEmitBinds(CG *g, Module *m) {
    bool any = false;
    for (size_t i = 0; i < m->globals.len; i++) {
        GlobalDef *gd = *(GlobalDef **)vecAt(&m->globals, i);
        if (gd && gd->isComptime && !ttIsError(gd->ann)) { any = true; break; }
    }
    if (!any) return;
    g->needCtBind = true;
    cgLine(g, "");
    cgLine(g, "EXTC_UNUSED static void __extc_ct_bind(void) {");
    g->indent++;
    cgLine(g, "static int __extc_ct_bound;");
    cgLine(g, "if (__extc_ct_bound) return;");
    cgLine(g, "__extc_ct_bound = 1;");
    for (size_t i = 0; i < m->globals.len; i++) {
        GlobalDef *gd = *(GlobalDef **)vecAt(&m->globals, i);
        if (!gd || !gd->isComptime || !gd->init || ttIsError(gd->ann)) continue;
        const char *v = genExpr(g, gd->init);
        flushPrefix(g);
        cgLine(g, "%s = %s;", gd->name, v);
    }
    g->indent--;
    cgLine(g, "}");
}

/**
 * @brief Emit the body of the runner: bind the globals, then evaluate every site.
 *
 * The runner is the user's entry function with this body instead, so the prologue has already
 * set up the home arena and the console buffering that an ordinary `main` would have. Constant
 * arguments are what make it legal to expand a site's call expression here, away from the place
 * it was written: the expression names nothing that only exists at the original site.
 *
 * @param g Generator state; the statements go into the entry function's body.
 */
static void genCtRunnerBody(CG *g) {
    if (g->needCtBind) cgLine(g, "__extc_ct_bind();");
    for (int id = 0; id < planCtCount(); id++) {
        const CtSite *s = planCtAt(id);
        if (!s || !s->siteCall) continue;
        const char *expr = genExpr(g, s->siteCall);
        flushPrefix(g);
        const char *ct = cType(g, s->siteType);
        int k = ctPackIndexOf(g, s->siteType);
        cgLine(g, "{");
        g->indent++;
        cgLine(g, "%s __extc_ct_v%d = %s;", ct, id, expr);
        cgLine(g, "unsigned char __extc_ct_b%d[sizeof __extc_ct_v%d];", id, id);
        cgLine(g, "__extc_ct_pack_%d(__extc_ct_b%d, &__extc_ct_v%d);", k, id, id);
        cgLine(g, "extc_ct_write(%d, __extc_ct_b%d, (unsigned int)sizeof __extc_ct_b%d);", id, id, id);
        g->indent--;
        cgLine(g, "}");
    }
}

/**
 * @brief Emit C's `main` for the runner, forwarding to the renamed entry function.
 *
 * The user's entry is emitted as `static int __extc_ct_program_main`, so the unit has no `main`
 * of its own; this one supplies it. Both emissions share the C entry signature, which is why the
 * forward costs nothing: `main(args)` is still handed the real command line.
 *
 * @param g Generator state; the definition goes to `g->out`, after every other body.
 */
static void emitCtRunnerMain(CG *g) {
    FuncDef *entry = NULL;
    for (size_t i = 0; i < g->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&g->funcs, i);
        if (f && cgIsMain(f)) { entry = f; break; }
    }
    if (!entry) {
        cgLine(g, "#error \"extc: build-time evaluation needs a main function to run the sites\"");
        return;
    }
    /* The unit already carries a prototype for C entry function, built from the entry's
     * parameter list, so this definition has to use the same shape: void when the entry
     * takes no arguments, the two C arguments otherwise. */
    bool takesArgs = entry->params.len > 0 || g->needModuleTramp;
    cgLine(g, "");
    if (takesArgs) cgLine(g, "int main(int argc, char **argv) {");
    else cgLine(g, "int main(void) {");
    g->indent++;
    cgLine(g, "int result = __extc_ct_program_main(%s);", takesArgs ? "argc, argv" : "");
#ifdef __linux__
    cgLine(g, EXTC_SOURCE_CHECK_PEAK, EXTC_CT_MEMORY_EXIT);
#endif
    cgLine(g, "return result;");
    g->indent--;
    cgLine(g, "}");
}
