/* ------------------------------------------------------------------ inline C */

/**
 * @brief Report whether any C body in the unit calls `EXTC_C_TRAP`.
 *
 * The `#define` is emitted only when it is used: the macro text names `extc_trapMsg`, and the
 * pruning pass keeps a primitive whose name occurs anywhere in the unit, so an unused `#define`
 * would drag the whole trap path into a program that never traps.
 *
 * @param m  The current module; its C bodies and file-level prologues are searched.
 * @return   true when at least one text mentions the macro.
 */
static bool cBodyUsesTrap(Module *m) {
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (f->cBody && strstr(f->cBody, "EXTC_C_TRAP")) return true;
    }
    for (size_t i = 0; i < m->cprologues.len; i++) {
        CBodyDecl *d = *(CBodyDecl **)vecAt(&m->cprologues, i);
        if (d->cText && strstr(d->cText, "EXTC_C_TRAP")) return true;
    }
    return false;
}

/**
 * @brief Append the C spelling of a C body parameter list.
 *
 * A `slice<T>` parameter is two C parameters (`T *data, int64_t len`), because the C body is also a
 * translation unit of its own and cannot name the generated `slice_<T>` struct. Everything else is
 * spelled by `cType`, which the prototype and the definition share so the two cannot drift apart.
 *
 * Every parameter carries `__extc_c_unused`: the signature is dictated by the extC side, so a C
 * body may ignore one of its parameters, which `-Wextra` would otherwise reject.
 *
 * @param g  The code generation context, used for `cType` and the scratch arena.
 * @param f  The C body whose parameters are printed.
 * @param b  The buffer the list is appended to, without parentheses.
 */
static void cBodyParamList(CG *g, FuncDef *f, Buf *b) {
    if (f->params.len == 0) { bufPuts(b, "void"); return; }
    for (size_t i = 0; i < f->params.len; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        const char *name = p->cname ? p->cname : p->name;
        if (i) bufPuts(b, ", ");
        if (ttIsViewType(p->type)) {
            Type *elem = ttBase(*(Type **)vecAt(&p->type->targs, 0));
            bufPrintf(b, "__extc_c_unused %s *%s_data, __extc_c_unused int64_t %s_len", cType(g, elem), name, name);
        } else {
            bufPrintf(b, "__extc_c_unused %s %s", cType(g, p->type), name);
        }
    }
}

/**
 * @brief Append one C body prototype: `static inline <ret> extc_<name>(<params>);`.
 *
 * The prototype comes first for every body, so a body may call one written after it, and it is
 * `static inline` so a body nothing calls costs nothing and trips no unused-function warning.
 *
 * @param g  The code generation context.
 * @param f  The function whose body is C text.
 * @param b  The buffer the declaration is appended to.
 */
static void cBodyProto(CG *g, FuncDef *f, Buf *b) {
    const char *ret = (!f->ret || f->ret->kind == TY_VOID) ? "void" : cType(g, f->ret);
    bufPrintf(b, "static inline %s extc_%s(", ret, cBodyBaseName(f));
    cBodyParamList(g, f, b);
    bufPuts(b, ");");
}

/**
 * @brief Emit the prototypes of every C body in the unit, one per line.
 *
 * @param g    The code generation context.
 * @param out  The unit text; the prototypes are appended here.
 * @param m    The current module; its functions are scanned for C bodies.
 */
static void cBodyProtos(CG *g, Buf *out, Module *m) {
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f->cBody) continue;
        size_t before = out->len;
        Buf b;
        bufInit(&b, g->arena);
        cBodyProto(g, f, &b);
        bufPuts(out, bufCstr(&b));
        bufPuts(out, "\n");
        /* The prelude is part of every unit, so a helper nothing calls would otherwise sit in
         * every generated program. Registering the prototype and the definition under the C
         * symbol lets dropUnreferenced take both back out when no emitted wrapper names them;
         * the other modules are loaded on demand, so their C bodies stay as they are. */
        if (f->srcPath && strcmp(f->srcPath, PRELUDE_PATH) == 0)
            deadDefAdd(g, arenaPrintf(g->arena, "extc_%s", cBodyBaseName(f)), before);
    }
}

/**
 * @brief Emit the definition of every C body in the unit.
 *
 * The text between the braces is the source the author wrote, byte for byte: the compiler never
 * parses or rewrites it. The attribute suppresses the unused-function warning clang raises for a
 * `static inline` body nothing calls, and the `#line` directive makes `EXTC_C_TRAP` name the .extC
 * line rather than a line of generated C.
 *
 * @param g    The code generation context.
 * @param out  The unit text; the definitions are appended here.
 * @param m    The current module; its functions are scanned for C bodies.
 */
static void cBodyDefs(CG *g, Buf *out, Module *m) {
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f->cBody) continue;
        size_t before = out->len;
        Buf sig;
        bufInit(&sig, g->arena);
        cBodyProto(g, f, &sig);
        if (sig.len > 0) sig.len -= 1;   /* drop the closing semicolon so the body can follow */
        if (!g->source.omitLines && f->srcPath && f->line > 0)
            bufPrintf(out, "#line %d \"%s\"\n", f->line, cgSourcePath(g, f->srcPath));
        bufPuts(out, "__extc_c_unused ");
        bufPuts(out, bufCstr(&sig));
        bufPuts(out, " {\n");
        bufPuts(out, f->cBody);
        bufPuts(out, "\n}\n");
        if (f->srcPath && strcmp(f->srcPath, PRELUDE_PATH) == 0)
            deadDefAdd(g, arenaPrintf(g->arena, "extc_%s", cBodyBaseName(f)), before);
    }
}

/**
 * @brief Emit the whole inline C section of the unit: prologues, then prototypes, then definitions.
 *
 * The section goes after the runtime primitive block is started (`emitRuntimePrologue`), so the
 * spliced block -- `extc_trapMsg`, `EXTC_NORETURN` -- is textually before it in the finished unit,
 * and before `buildRuntimeText`, so runtime text may call a C body. A file-level prologue is raw C
 * the author asked for at file scope (`#include`, macros, static helpers); it comes before the
 * bodies that use it.
 *
 * @param g    The code generation context.
 * @param out  The unit text; the section is appended here.
 * @param m    The current module whose C bodies and prologues are emitted.
 */
static void emitCBodySection(CG *g, Buf *out, Module *m) {
    bool any = false;
    for (size_t i = 0; i < m->funcs.len; i++) {
        if ((*(FuncDef **)vecAt(&m->funcs, i))->cBody) { any = true; break; }
    }
    if (!any && m->cprologues.len == 0) return;
    /* The runtime C bodies are in the unit only when the loader pulled `std::sys::rt` in. The
     * call sites (`exChanCall`, `exCellCall`) refuse to emit a call when the matching flag is off:
     * a module that failed to load would otherwise show up as a wall of C errors naming runtime
     * functions, which reads like a mistake in the program. */
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        const char *bn = f->cBody ? cBodyBaseName(f) : NULL;
        if (!bn) continue;
        if (strcmp(bn, "chanSend") == 0) g->sawChanRuntime = true;
        if (strcmp(bn, "cellPublish") == 0) g->sawCellRuntime = true;
        if (strcmp(bn, "thrDieTask") == 0) g->sawThrRuntime = true;
    }
    bufPuts(out, "\n/* ---------------------------------------------------------------- inline C */\n");
    /* A body is part of the unit but not of any function: the attribute and the trap macro are
     * spelled here rather than taken from the primitive block, whose membership the pruning pass
     * decides from the settled text. */
    bufPuts(out, "#if defined(__GNUC__) || defined(__clang__)\n");
    bufPuts(out, "#  define __extc_c_unused __attribute__((unused))\n");
    bufPuts(out, "#else\n");
    bufPuts(out, "#  define __extc_c_unused\n");
    bufPuts(out, "#endif\n");
    if (cBodyUsesTrap(m))
        bufPuts(out, "#define EXTC_C_TRAP(msg) extc_trapMsg(__FILE__, __LINE__, (msg))\n");
    for (size_t i = 0; i < m->cprologues.len; i++) {
        CBodyDecl *d = *(CBodyDecl **)vecAt(&m->cprologues, i);
        if (!d->cText) continue;
        bufPrintf(out, "\n/* inline_c: %s:%d */\n",
                  cgSourcePath(g, d->cPath), d->line);
        bufPuts(out, d->cText);
        bufPuts(out, "\n");
    }
    cBodyProtos(g, out, m);
    cBodyDefs(g, out, m);
}

/**
 * @brief Append every C body and file-level block as a machine-readable record.
 *
 * One header line, then the exact bytes it announces:
 *   <tt>##### body &lt;path&gt;:&lt;line&gt; function &lt;name&gt; &lt;signature bytes&gt; &lt;body bytes&gt;</tt>
 * followed by the signature (no newline of its own), a newline, the body, a newline.
 * A file-level block uses <tt>prologue - 0 &lt;body bytes&gt;</tt>: it has no signature.
 * The lengths are decimal byte counts, so a body may contain any byte and the reader never
 * has to guess where it ends. <tt>tools/check_inline_c.py</tt> is that reader.
 *
 * @param ctx    Diagnostic context (unused: nothing here can be ill-formed after checking).
 * @param arena  Arena for the generator state and the signatures.
 * @param tt     Type table.
 * @param m      The checked module.
 * @param out    Receives the records.
 */
void dumpCBodies(Ctx *ctx, Arena *arena, TypeTable *tt, Module *m, Buf *out) {
    (void)ctx;
    CG g;
    memset(&g, 0, sizeof g);
    g.arena = arena;
    initCGState(&g, m, tt, arena);
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f || !f->cBody) continue;
        Buf sig;
        bufInit(&sig, arena);
        cBodyProto(&g, f, &sig);
        bufPrintf(out, "##### body %s:%d function %s %zu %zu\n",
                  f->srcPath ? f->srcPath : "<stdin>", f->line,
                  cBodyBaseName(f), sig.len, strlen(f->cBody));
        bufPutn(out, sig.data, sig.len);
        bufPutc(out, 10);
        bufPuts(out, f->cBody);
        bufPutc(out, 10);
    }
    for (size_t i = 0; i < m->cprologues.len; i++) {
        CBodyDecl *d = *(CBodyDecl **)vecAt(&m->cprologues, i);
        if (!d || !d->cText) continue;
        bufPrintf(out, "##### body %s:%d prologue - 0 %zu\n",
                  d->cPath ? d->cPath : "<stdin>", d->line, strlen(d->cText));
        bufPutc(out, 10);   /* the empty signature, so every record has the same shape */
        bufPuts(out, d->cText);
        bufPutc(out, 10);
    }
}
