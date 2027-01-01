/** @file target_layout.inc
 * @brief Read constant expressions from a target object. No target program
 * is executed. The declarations are exactly those selected by the MIR backend.
 */

static bool layoutNumbers(Arena *a, const char *path, int64_t *values, size_t count) {
    static const unsigned char start[] = {0x45, 0x78, 0x54, 0x32, 0xc3, 0x89, 0x17, 0x92};
    static const unsigned char end[] = {0x17, 0x92, 0xc3, 0x89, 0x45, 0x78, 0x54, 0x32};
    size_t len = 0;
    const unsigned char *obj = (const unsigned char *)readWholeFile(a, path, &len);
    if (!obj || len < sizeof start + sizeof end || count > (len - sizeof start - sizeof end) / 8) return false;
    size_t bytes = 8 * count;
    bool found = false;
    for (size_t i = 0; i <= len - bytes - sizeof start - sizeof end; ++i) {
        if (memcmp(obj + i, start, sizeof start)) continue;
        const unsigned char *p = obj + i + sizeof start;
        if (memcmp(p + bytes, end, sizeof end)) continue;
        if (found) return false;
        for (size_t j = 0; j < count; ++j) {
            uint64_t x = 0;
            for (unsigned k = 0; k < 8; ++k) x |= (uint64_t)*p++ << (8 * k);
            if (x > INT64_MAX) return false;
            values[j] = (int64_t)x;
        }
        found = true;
    }
    if (!found || !values[0] || !values[1] || values[0] % values[1]) return false;
    for (size_t i = 2; i < count; ++i)
        if (values[i] >= values[0] || (i > 2 && values[i] <= values[i - 1])) return false;
    return true;
}

static bool measureTarget(TypeTable *tt, Ctx *ctx, DataLayout *shape) {
    forgeFactsUncached(ctx->editor);
    Arena *a = tt->arena;
    MirModule m;
    mirInitModule(&m, a);
    MirTypeId id = mirQueryType(tt, ctx, &m, shape->subject);
    Buf decls;
    bufInit(&decls, a);
    const char *name = mirLayoutType(&decls, &m, id);
    if (!name || ctx->hasError) return false;
    const MirRecord *r = mirRecord(&m, id);
    size_t n = r ? r->count : 0;
    const char **expr = arenaAlloc(a, (n + 2) * sizeof *expr);
    expr[0] = arenaPrintf(a, "sizeof(%s)", name);
    expr[1] = arenaPrintf(a, "_Alignof(%s)", name);
    for (size_t i = 0; i < n; ++i) expr[2 + i] = arenaPrintf(a, "offsetof(%s, m%zu)", name, i);

    Buf src;
    bufInit(&src, a);
    bufPuts(&src, "#include <stdint.h>\n#include <stdbool.h>\n#include <stddef.h>\n");
    bufPuts(&src, bufCstr(&decls));
    bufPuts(&src, "#define B(x,k) ((unsigned char)((uint64_t)(x)>>(k)))\n"
                  "#define Q(x) B(x,0),B(x,8),B(x,16),B(x,24),B(x,32),B(x,40),B(x,48),B(x,56)\n"
                  "const unsigned char extc_layout[] = {0x45,0x78,0x54,0x32,0xc3,0x89,0x17,0x92,\n");
    for (size_t i = 0; i < n + 2; ++i) bufPrintf(&src, "Q(%s),\n", expr[i]);
    bufPuts(&src, "0x17,0x92,0xc3,0x89,0x45,0x78,0x54,0x32};\n");

    char dir[4096];
    if (!hostTemp(dir, sizeof dir, "layout") || !hostTempDir(dir)) return false;
    char *input = arenaPrintf(a, "%s/layout.c", dir);
    char *object = arenaPrintf(a, "%s/layout.o", dir);
    Vec args;
    vecInit(&args, a, sizeof(char *));
    *(char **)vecPush(&args) = (char *)tt->native->target;
    appendArguments(&args, &tt->native->compileFlags);
    /* An LTO container need not contain the bytes of its constants. */
    for (size_t i = 1; i < args.len; ++i) {
        if (!strncmp(*(char **)vecAt(&args, i), "-flto", 5)) {
            *(char **)vecPush(&args) = "-fno-lto";
            break;
        }
    }
    *(char **)vecPush(&args) = "-c";
    *(char **)vecPush(&args) = input;
    *(char **)vecPush(&args) = "-o";
    *(char **)vecPush(&args) = object;
    *(char **)vecPush(&args) = NULL;
    int64_t *values = arenaAlloc(a, (n + 2) * sizeof *values);
    bool ok = writeFile(input, bufCstr(&src), src.len) && !runCmd((char **)args.data) &&
              layoutNumbers(a, object, values, n + 2);
    unlink(input);
    unlink(object);
    rmdir(dir);
    if (!ok) return false;
    shape->size = values[0];
    shape->alignment = values[1];
    shape->count = n;
    shape->offsets = values + 2;
    shape->fields = n ? arenaAlloc(a, n * sizeof *shape->fields) : NULL;
    for (size_t i = 0; i < n; ++i) shape->fields[i] = r->fields[i].name;
    /* Recheck the target even if this type existed only during selection. */
    for (size_t i = 0; i < n + 2; ++i)
        bufPrintf(&decls, "_Static_assert(%s == %lldULL, \"extC target layout changed\");\n",
                  expr[i], (long long)values[i]);
    shape->checks = bufCstr(&decls);
    return true;
}

static void appendLayoutChecks(Buf *out, TypeTable *tt) {
    if (!tt->layouts) return;
    bufPuts(out, "\n#include <stddef.h>\n#if defined(__GNUC__)\n__attribute__((unused))\n#endif\n"
                 "static inline void extc_layout_checks(void) {\n");
    for (DataLayout *p = tt->layouts; p; p = p->next)
        if (p->checks) bufPrintf(out, "{\n%s}\n", p->checks);
    bufPuts(out, "}\n");
}
