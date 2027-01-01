/* Emission boundaries and declaration ids come directly from mirEmitC.
 * Never search for braces, signatures, line directives or filenames in C. */
typedef struct {
    const char *source, *slug;
    McFile *header, *code;
    Buf privateDecls;
    bool closed;
} RcModule;

typedef struct {
    Vec modules; /* RcModule* */
    RcModule **owner;
    bool *external;
} RcProjectPlan;

static McFile *rcFile(McProject *proj, const char *path) {
    McFile *file = arenaAllocZero(proj->files.arena, sizeof *file);
    file->path = path;
    bufInit(&file->content, proj->files.arena);
    *(McFile **)vecPush(&proj->files) = file;
    return file;
}

static void rcInclude(Buf *dst, McFile *file) {
    bufPrintf(dst, "#include \"%s\"\n", file->path);
}

static void rcSection(McProject *proj, const char *path, const char *s, size_t n) {
    if (!n) return;
    McFile *file = rcFile(proj, path);
    bufPutn(&file->content, s, n);
    rcInclude(&proj->driver, file);
}

static const char *rcSlug(Arena *a, RcSet *used, const char *path) {
    const char *stem = path;
    for (const char *p = path; *p; ++p)
        if (*p == '/' || *p == '\\') stem = p+1;
    const char *dot = strrchr(stem, '.');
    if (dot) stem = arenaStrndup(a, stem, dot-stem);
    const char *name = rcStem(a, stem);
    char *lower = arenaStrndup(a, name, strlen(name));
    for (char *p = lower; *p; ++p) *p = (char)tolower((unsigned char)*p);
    /* Case-insensitive uniqueness and DOS device basenames. */
    if (!strcmp(lower,"con") || !strcmp(lower,"nul") || !strcmp(lower,"prn") ||
        !strcmp(lower,"aux") || !strncmp(lower,"com",3) || !strncmp(lower,"lpt",3))
        return rcUnique(used, arenaPrintf(a,"mod_%s", lower));
    return rcUnique(used, lower);
}

static bool rcPureToken(const char *p, const char *q) {
    static const char *const allowed[] = {
        "EXTC_MIR_LOCAL","EXTC_MIR_INLINE","EXTC_MIR_SEPARATE","static","inline","const",
        "void","int8_t","uint8_t","int16_t","uint16_t","int32_t","uint32_t","int64_t","uint64_t",
        "bool","true","false","int","float","double","size_t","return","if","else","goto","NULL",
        "sizeof","_Alignof"
    };
    if (strchr("btxv", *p) && rcIndex(p+1, q) != SIZE_MAX) return true;
    for (size_t i = 0; i < sizeof allowed / sizeof *allowed; ++i)
        if (strlen(allowed[i]) == (size_t)(q-p) && !memcmp(p, allowed[i], q-p)) return true;
    return false;
}

/* Prove closure over the emitted dependency set, including synthetic calls
 * absent from source-level call graphs. An unknown provider, private data
 * access, inline C, or cross-module inline edge keeps the module in prog.c.
 * This test can only exclude a unit from separate compilation. */
static void rcDependencies(RcProjectPlan *plan, RcModule *from, const char *s, size_t n, size_t count) {
    const char *end = s+n;
    for (const char *p = s, *q; p < end; p = q) {
        q = rcToken(p, end);
        if (from && *p == '#') from->closed = false;
        if (!rcAlpha(*p)) continue;
        if ((p > s && p[-1] == '.') || (p-s >= 2 && p[-2] == '-' && p[-1] == '>')) continue;
        size_t id = *p == 'f' ? rcIndex(p+1, q) : SIZE_MAX;
        if (id < count) {
            if (from != plan->owner[id]) {
                plan->external[id] = true;
                if (from) from->closed = false;
            }
        } else if (from && !rcPureToken(p, q)) from->closed = false;
    }
}

static RcProjectPlan *rcProjectPlan(McReadable *rc, const char *s, size_t length) {
    McProject *proj = rc->project;
    Arena *a = rc->module->arena;
    MirModule *m = rc->module;
    size_t count = m->bodies.len;
    RcProjectPlan *plan = arenaAllocZero(a, sizeof *plan);
    vecInit(&plan->modules, a, sizeof(RcModule *));
    vecInit(&proj->files, a, sizeof(McFile *));
    bufInit(&proj->driver, a);
    bufPuts(&proj->driver, "/* Build with the supplied Makefile. Included modules share this\n"
                           " * translation unit's runtime, private state and inline helpers. */\n");
    plan->external = arenaAllocZero(a, count * sizeof(bool));
    plan->owner = arenaAlloc(a, count * sizeof(RcModule *));
    RcSet names = rcSet(a, 127);
    rcKnown(&names, "types", true);
    rcKnown(&names, "compiler", true);
    /* The shared layout header must stand alone with C11 scalar headers. */
    bool simple = !proj->nativeLink && !m->prologues.len && !m->freestanding;
    for (size_t i = 1; i < m->types.len && simple; ++i) {
        const MirType *t = mirType(m, i);
        const MirRecord *r = mirRecord(m, i);
        if (t->kind == MT_VIEW || t->kind == MT_FUNCTION || (r && r->role != PROVIDER_DATA))
            simple = false;
    }
    for (const char *p = s+rc->typeOffset, *q; simple && p < s+rc->layouts; p = q) {
        q = rcToken(p, s+rc->layouts);
        if (q-p == 5 && !memcmp(p, "Bytes", 5)) simple = false;
    }
    for (size_t i = 0; i < count; ++i) {
        const char *file = *(const char **)vecAt(&rc->origins->files, i);
        if (!file) file = "generated";
        RcModule *mod = NULL;
        for (size_t j = 0; j < plan->modules.len; ++j) {
            RcModule *prev = *(RcModule **)vecAt(&plan->modules, j);
            if (!strcmp(prev->source, file)) { mod = prev; break; }
        }
        if (!mod) {
            mod = arenaAllocZero(a, sizeof *mod);
            *(RcModule **)vecPush(&plan->modules) = mod;
            mod->source = file;
            mod->slug = rcSlug(a, &names, file);
            mod->closed = simple;
            mod->header = rcFile(proj, arenaPrintf(a, "include/%s.h", mod->slug));
            mod->code = rcFile(proj, arenaPrintf(a, "src/%s.c", mod->slug));
            bufInit(&mod->privateDecls, a);
        }
        plan->owner[i] = mod;
        const MirBody *fn = vecAt(&m->bodies, i);
        if (!strcmp(fn->decl->name, "main") || fn->decl->boundary || fn->decl->command)
            mod->closed = false;
    }
    if (simple) {
        rcDependencies(plan, NULL, s+rc->data, rc->functions[0].begin-rc->data, count);
        rcDependencies(plan, NULL, s+rc->adapters, length-rc->adapters, count);
        for (size_t i = 0; i < count; ++i) {
            McFunction *fn = &rc->functions[i];
            rcDependencies(plan, plan->owner[i], s+fn->begin, fn->end-fn->begin, count);
        }
        for (size_t i = 0; i < count; ++i) {
            McFunction *fn = &rc->functions[i];
            if (plan->external[i] && strncmp(s+fn->signature, "EXTC_MIR_LOCAL ", strlen("EXTC_MIR_LOCAL ")))
                plan->owner[i]->closed = false;
        }
    }
    for (size_t i = 0; i < plan->modules.len; ++i) {
        RcModule *mod = *(RcModule **)vecAt(&plan->modules, i);
        mod->code->separate = mod->closed;
        if (mod->closed) {
            bufPrintf(&mod->code->content, "#include \"../include/compiler.h\"\n"
                      "#include \"../include/types.h\"\n#include \"../%s\"\n\n", mod->header->path);
        } else bufPuts(&mod->code->content, "/* Included by prog.c for shared state or private linkage. */\n");
    }
    /* Quoted includes in a native prologue resolve next to prog.c. */
    rcSection(proj, m->prologues.len ? "native_base.h" : "runtime/base.h", s, rc->attributes);
    rcSection(proj, "include/compiler.h", s+rc->attributes, rc->attributesEnd-rc->attributes);
    rcSection(proj, "runtime/services.h", s+rc->attributesEnd, rc->typeOffset-rc->attributesEnd);
    return plan;
}

static void rcProjectPrototype(RcProjectPlan *plan, size_t id, const char *s, size_t len) {
    RcModule *mod = plan->owner[id];
    if (mod->closed && !plan->external[id]) bufPutn(&mod->privateDecls, s, len);
    else {
        size_t skip = mod->closed ? strlen("EXTC_MIR_LOCAL ") : 0;
        bufPutn(&mod->header->content, s+skip, len-skip);
    }
}

static void rcProjectSources(McProject *proj, RcProjectPlan *plan, const char *data, size_t len) {
    for (size_t j = 0; j < plan->modules.len; ++j) {
        RcModule *mod = *(RcModule **)vecAt(&plan->modules, j);
        if (!mod->header->content.len) bufPuts(&mod->header->content, "/* Private functions only. */\n");
        rcInclude(&proj->driver, mod->header);
        if (mod->privateDecls.len) bufPutn(&mod->code->content, mod->privateDecls.data, mod->privateDecls.len);
    }
    /* Keep relative #include "prog.ct.inc" next to its actual data file. */
    rcSection(proj, "program_data.h", data, len);
    bufPuts(&proj->driver, "\n");
    for (size_t j = 0; j < plan->modules.len; ++j) {
        RcModule *mod = *(RcModule **)vecAt(&plan->modules, j);
        if (!mod->closed) rcInclude(&proj->driver, mod->code);
    }
}
