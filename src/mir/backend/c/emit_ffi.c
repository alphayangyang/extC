#include "emit_internal.h"
#include "console_import.h"

/* C boundary declarations. All types and names come from MIR. */

/** @brief Inline C receives one pair for each view and retains its parameter names. */
static bool inlineSignature(Buf *out, MirModule *m, const char **types, const MirDecl *d) {
    const MirBoundary *c = d->boundary;
    if (!c->symbol || !types[d->returnType]) return false;
    bufPuts(out, d->inlinePolicy == MIR_INLINE_ALWAYS ? "EXTC_MIR_INLINE " :
                 d->inlinePolicy == MIR_INLINE_NEVER ? "EXTC_MIR_SEPARATE " : "static inline ");
    bufPrintf(out, "%s extc_%s(", types[d->returnType], c->symbol);
    if (!d->parameterTypes.len) bufPuts(out, "void");
    for (size_t k = 0; k < d->parameterTypes.len; k++) {
        MirTypeId id = ((const MirTypeId *)d->parameterTypes.data)[k];
        const MirType *t = mirType(m, id);
        const char *name = c->parameters[k];
        if (!name || !types[id]) return false;
        if (k) bufPuts(out, ", ");
        if (mirIsView(t)) {
            if (!types[t->element] || mirSlotPayload(m, t->element)) return false;
            bufPrintf(out, "%s%s *%s_data, int64_t %s_len", t->writable ? "" : "const ",
                      types[t->element], name, name);
        } else bufPrintf(out, "%s %s", types[id], name);
    }
    bufPuts(out, ")");
    return true;
}

/** @brief Restore the defining source for diagnostics, including EXTC_C_TRAP. */
void mcCSourceLine(Buf *out, const char *file, int line) {
    if (!file || line <= 0) return;
    bufPrintf(out, "#line %d ", line);
    mirCString(out, file);
    bufPutc(out, '\n');
}

/** @brief Emit an imported provider at the C boundary. */
static bool providerImport(Buf *out, const MirBoundary *c, size_t id) {
    const char *name = c->symbol;
    if (!c->library) return false;
    /* Search is embedded in each translation unit. Bind the two source
     * declarations to one local function, never to a linker-visible alias. */
    if (!strcmp(c->library, "extc-mem") &&
        (!strcmp(name, "extc_preludeFind") || !strcmp(name, "extc_memFind") || !strcmp(name, "extc_memEq"))) {
        bufPrintf(out, "#define extc_import_%zu %s\n", id,
                  !strcmp(name, "extc_memEq") ? "extc_memEq" : "extc_memFind");
        return true;
    }
    if (!strcmp(c->library, "libc") &&
        (!strcmp(name, "tcgetattr") || !strcmp(name, "tcsetattr") || !strcmp(name, "cfmakeraw"))) {
        const char *operation = !strcmp(name, "tcgetattr") ? "get" :
                                !strcmp(name, "tcsetattr") ? "set" : "raw";
        bufPrintf(out, "#define extc_import_%zu extc_terminal_%s\n", id, operation);
        return true;
    }
    if (mcConsoleImport(c) || (!strcmp(c->library, "extc-runtime") &&
        (!strcmp(name, "extc_raw_enter") || !strcmp(name, "extc_raw_leave")))) {
        bufPrintf(out, "#define extc_import_%zu %s\n", id, name);
        return true;
    }
    if (!strcmp(c->library, "extc-vm")) {
        if (!strcmp(name, "extc_plate_protect"))
            bufPrintf(out, "static inline int32_t extc_import_%zu(const uint8_t *p, uint64_t n, int32_t mode) { "
                           "return extc_plate_protect((uint8_t *)p, n, mode); }\n", id);
        else if (!strcmp(name, "extc_plate_commit") || !strcmp(name, "extc_plate_release"))
            bufPrintf(out, "static inline int32_t extc_import_%zu(const uint8_t *p, uint64_t n) { "
                           "return %s((uint8_t *)p, n); }\n", id,
                           !strcmp(name, "extc_plate_release") ? "extc_release_mapping" : name);
        else if (!strcmp(name, "extc_plate_page") || !strcmp(name, "extc_plate_reserve"))
            bufPrintf(out, "#define extc_import_%zu %s\n", id,
                      !strcmp(name, "extc_plate_reserve") ? "extc_reserve_mapping" : name);
        else return false;
        return true;
    }
    if (strcmp(c->library, "extc-buf")) return false;
    /* The pool owns the allocation. Its private provider takes a mutable
     * address even when the source only holds a read capability. */
    if (!strcmp(name, "extc_buf_release") || !strcmp(name, "extc_buf_discard"))
        bufPrintf(out, "static inline int32_t extc_import_%zu(const uint8_t *p, uint64_t n) { "
                       "return %s((uint8_t *)p, n); }\n", id, name);
    else if (!strcmp(name, "extc_buf_span"))
        bufPrintf(out, "static inline int64_t extc_import_%zu(const uint8_t *p) { "
                       "return extc_buf_span((uint8_t *)p); }\n", id);
    else if (!strcmp(name, "extc_buf_releaseRefs"))
        bufPrintf(out, "static inline int32_t extc_import_%zu(const uint8_t *p, int64_t n, int64_t l, int64_t h) { "
                       "return extc_buf_releaseRefs((uint8_t *)p, n, l, h); }\n", id);
    else return false;
    return true;
}

/** @brief Import prototypes use an internal C identifier so a system header's
 * declaration cannot collide with an ABI-compatible extC declaration. */
const char *mcCImports(Buf *out, MirModule *m, const char **types, bool events, CSourceOptions source) {
    bool bodies = false;
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirDecl *d = mirDecl(m, j);
        const MirBoundary *c = d->boundary;
        if (!c || c->exported) continue;
        if (c->body) {
            bodies = true;
            if (!inlineSignature(out, m, types, d)) return "unsupported inline C signature";
            bufPuts(out, ";\n");
            continue;
        }
        if (!c->symbol || !types[d->returnType]) return "unsupported foreign result";
        if (providerImport(out, c, j)) continue;
        if (events && c->library && !strcmp(c->library, "libc") && !strcmp(c->symbol, "close")) {
            bufPrintf(out, "#define extc_import_%zu extc_endpoint_close\n", j);
            continue;
        }
        bufPrintf(out, "#if !defined(__GNUC__) && !defined(__clang__)\n"
                       "#define extc_import_%zu %s\n#endif\nextern %s extc_import_%zu(",
                  j, c->symbol, types[d->returnType], j);
        if (!d->parameterTypes.len) bufPuts(out, "void");
        for (size_t k = 0; k < d->parameterTypes.len; k++) {
            MirTypeId id = ((const MirTypeId *)d->parameterTypes.data)[k];
            if (!types[id]) return "unsupported foreign parameter";
            bufPrintf(out, "%s%s", k ? ", " : "", types[id]);
        }
        bufPrintf(out, ")\n#if defined(__GNUC__) || defined(__clang__)\n"
                       "#if defined(__APPLE__) || (defined(_WIN32) && defined(__i386__))\n"
                       "__asm__(\"_%s\")\n#else\n__asm__(\"%s\")\n#endif\n#endif\n;\n", c->symbol, c->symbol);
    }
    if (!bodies) return NULL;
    bufPuts(out, "#define EXTC_C_TRAP(msg) trap_text(__FILE__,__LINE__,(msg))\n");
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirDecl *d = mirDecl(m, j);
        const MirBoundary *c = d->boundary;
        if (!c || !c->body) continue;
        if (!inlineSignature(out, m, types, d)) return "unsupported inline C signature";
        bufPuts(out, " {\n");
        for (size_t k = 0; k < d->parameterTypes.len; k++) {
            const char *name = c->parameters[k];
            MirTypeId id = ((const MirTypeId *)d->parameterTypes.data)[k];
            if (mirIsView(mirType(m, id))) bufPrintf(out, "    (void)%s_data; (void)%s_len;\n", name, name);
            else bufPrintf(out, "    (void)%s;\n", name);
        }
        if (!source.omitLines)
            mcCSourceLine(out, productSourcePath(m->arena, source.rules, c->sourceFile), c->line);
        bufPuts(out, c->body);
        bufPuts(out, "\n}\n");
        if (!source.omitLines) bufPuts(out, "#line 1 \"<generated>\"\n");
    }
    bufPuts(out, "#undef EXTC_C_TRAP\n");
    return NULL;
}

/** @brief Emit exactly the public value parameters, never Native Arena operands. */
bool mcForeignCall(Buf *out, MirModule *m, MirInst *i, const char **terms) {
    const MirBoundary *c = mirForeign(m, i);
    const MirCallSite *site = mirCallSite(m, i);
    if (!c) return false;
    if (site->kind == MIR_CALL_INDIRECT) bufPrintf(out, "v%zu(", i->calleeValue->uid);
    else if (c->body) bufPrintf(out, "extc_%s(", c->symbol);
    else bufPrintf(out, "extc_import_%zu(", site->declId);
    for (size_t k = 0; k < i->inputs.len; k++) {
        if (k) bufPuts(out, ", ");
        const char *v = mcOperand(m, i, k, terms);
        if (c->body && mirIsView(mirType(m, mcInput(i, k)->typeId)))
            bufPrintf(out, "%s.data, %s.len", v, v);
        else bufPuts(out, v);
    }
    bufPuts(out, ")");
    return true;
}

/** @brief Export a checked concrete signature under the requested C symbol.
 * Empty modules may be built as libraries with no synthetic main. */
const char *mcCExports(Buf *out, MirModule *m, const char **types, MirAnalyses *a, bool console, bool state) {
    for (size_t j = 0; j < m->bodies.len; j++) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirDecl *d = fn->decl;
        const MirBoundary *c = d->boundary;
        if (!c || !c->exported) continue;
        if ((m->freestanding && !strcmp(c->symbol, "extc_start")) || !strcmp(c->symbol, "extc_program_main") || !strcmp(c->symbol, "extc_target_platform"))
            return "reserved program entry symbol";
        if (state) {
            const MirGlobalEffects *effects = mirGlobalEffects(a, j);
            for (size_t k = 0; k < m->globals.len; ++k) {
                const MirGlobal *g = vecAt(&m->globals, k);
                if (effects->access && effects->access[k] && mcInstanceGlobal(g))
                    return "an exported function cannot require a program instance";
            }
        }
        const char *error = mirExportError(a, fn);
        if (error) return error;
        const MirAbiLayout *layout = mirAbiLayout(a, d->id);
        bool returns = strcmp(types[d->returnType], "void") != 0;
        bufPuts(out, "#ifdef _WIN32\n__declspec(dllexport)\n#endif\n");
        bufPrintf(out, "%s %s(", types[d->returnType], c->symbol);
        if (!fn->params.len) bufPuts(out, "void");
        for (size_t k = 0; k < fn->params.len; k++) {
            MirParam *p = vecAt(&fn->params, k);
            bufPrintf(out, "%s%s x%zu", k ? ", " : "", types[p->typeId], k);
        }
        bufPuts(out, ") { ");
        if (returns) bufPrintf(out, "%s r = ", types[d->returnType]);
        bufPrintf(out, "f%zu(", j);
        for (size_t k = 0; k < fn->params.len; k++)
            bufPrintf(out, "%s%sx%zu", k ? ", " : "", mirAbiIndirect(layout, k) ? "&" : "", k);
        bufPuts(out, "); ");
        if (console && (mirFacts(a, j)->effects.external & MIR_EXT_STDOUT)) bufPuts(out, "extc_cout_flush(); ");
        bufPuts(out, returns ? "return r; }\n" : "}\n");
    }
    return NULL;
}

/** @brief Construct an adapter for each declaration used as a code pointer.
 * Native indirect reads consume the address of an adapter argument. A
 * non-capturing lambda receives an empty environment for this activation. */
const char *mcCAdapters(Buf *out, MirModule *m, const char **types, MirAnalyses *a, bool console) {
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirDecl *d = mirDecl(m, j);
        if (!d->addressed) continue;
        const MirAbiLayout *layout = mirAbiLayout(a, j);
        bool local = d->bodyId < m->bodies.len;
        if (local && (layout->blocked || layout->firstParam))
            return arenaPrintf(m->arena, "%s: a function pointer cannot supply hidden Arena operands", d->name);
        if (!local && !d->boundary) return "missing function pointer target";
        const MirTypeId *params = (const MirTypeId *)d->parameterTypes.data;
        size_t first = d->emptyEnvironment;
        const char *ret = types[d->returnType];
        if (!ret) return "unsupported function pointer result";
        bool returns = strcmp(ret, "void") != 0;
        bufPrintf(out, "static inline %s extc_target%zu(", ret, j);
        if (first == d->parameterTypes.len) bufPuts(out, "void");
        for (size_t n = first; n < d->parameterTypes.len; n++) {
            if (!types[params[n]]) return "unsupported function pointer argument";
            bufPrintf(out, "%s%s x%zu", n == first ? "" : ", ", types[params[n]], n);
        }
        bufPuts(out, ") { ");
        if (first) {
            const MirType *self = mirType(m, params[0]);
            bufPrintf(out, "%s env = {0}; ", types[self->element]);
        }
        if (returns) bufPrintf(out, "%s result = ", ret);
        if (local) bufPrintf(out, "f%zu(", d->bodyId);
        else if (d->boundary->body) bufPrintf(out, "extc_%s(", d->boundary->symbol);
        else bufPrintf(out, "extc_import_%zu(", j);
        if (first) bufPuts(out, "&env");
        for (size_t n = first; n < d->parameterTypes.len; n++) {
            if (n) bufPuts(out, ", ");
            if (!local && d->boundary->body && mirIsView(mirType(m, params[n])))
                bufPrintf(out, "x%zu.data, x%zu.len", n, n);
            else bufPrintf(out, "%sx%zu", local && mirAbiIndirect(layout, n) ? "&" : "", n);
        }
        bufPuts(out, "); ");
        if (local && console && (mirFacts(a, d->bodyId)->effects.external & MIR_EXT_STDOUT))
            bufPuts(out, "extc_cout_flush(); ");
        bufPuts(out, returns ? "return result; }\n" : "}\n");
    }
    return NULL;
}
