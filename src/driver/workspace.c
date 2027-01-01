/**
 * @file workspace.c
 * @brief A request-local overlay for the module loader and the editor's dependency index.
 *
 * Path spelling and search order are owned by the driver. Buffers only replace a
 * candidate at its normal position, so an open file never adds a new search root.
 */
#include "workspace.h"
#include "editor.h"
#include "modules.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

typedef struct {
    const char *path;
    char *source;
    size_t length;
} OpenFile;

struct EditorInputs {
    Arena *arena;
    Vec files;       /* OpenFile, sorted by path */
    Vec candidates;  /* const char *, in resolver probe order */
};

static EditorInputs *sortedInputs(EditorInputs *in);

/** @brief Use exactly the same path ordering for sorting, duplicates and lookups. */
static int byPath(const void *x, const void *y) {
    const OpenFile *a = x, *b = y;
    return strcmp(a->path, b->path);
}

/** @brief Consume a complete NUL-terminated field without copying the input. */
static char *readField(char **next, const char *end) {
    char *field = *next;
    char *zero = memchr(field, 0, (size_t)(end - field));
    if (!zero) return NULL;
    *next = zero + 1;
    return field;
}

/** @brief Split NUL-delimited UTF-8 path/source pairs in one arena-owned buffer.
 * An empty source is valid. A missing terminator or an empty path is not. */
EditorInputs *editorRead(Arena *a) {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1) return NULL;
#endif
    Buf raw;
    bufInit(&raw, a);
    char block[8192];
    size_t n;
    while ((n = fread(block, 1, sizeof block, stdin)) > 0) bufPutn(&raw, block, n);
    if (ferror(stdin) || !raw.len) return NULL;
    EditorInputs *in = arenaAlloc(a, sizeof *in);
    in->arena = a;
    vecInit(&in->files, a, sizeof(OpenFile));
    vecInit(&in->candidates, a, sizeof(const char *));
    char *next = raw.data, *end = next + raw.len;
    while (next < end) {
        const char *path = readField(&next, end);
        if (!path || !*path) return NULL;
        char *source = readField(&next, end);
        if (!source) return NULL;
        *(OpenFile *)vecPush(&in->files) = (OpenFile){path, source, (size_t)(next - source - 1)};
    }
    return sortedInputs(in);
}

/** @brief Sort overlays by path and reject duplicate names. */
static EditorInputs *sortedInputs(EditorInputs *in) {
    qsort(in->files.data, in->files.len, sizeof(OpenFile), byPath);
    for (size_t i = 1; i < in->files.len; ++i)
        if (!byPath(vecAt(&in->files, i - 1), vecAt(&in->files, i))) return NULL;
    return in;
}

/** @brief Copy immutable overlays so the driver can use its ordinary source lifetime. */
EditorInputs *editorBuffers(Arena *a, const ExtcRequest *request) {
    EditorInputs *in = arenaAlloc(a, sizeof *in);
    in->arena = a;
    vecInit(&in->files, a, sizeof(OpenFile));
    vecInit(&in->candidates, a, sizeof(const char *));
    for (size_t i = 0; i < request->count; ++i) {
        ExtcBuffer b = request->files[i];
        if (!b.path || !*b.path || !b.text) return NULL;
        size_t n = strlen(b.text);
        char *text = arenaAlloc(a, n+1);
        memcpy(text, b.text, n+1);
        *(OpenFile *)vecPush(&in->files) = (OpenFile){b.path, text, n};
    }
    return sortedInputs(in);
}

/** @brief Look up a candidate by its compiler path. The optional length excludes the terminator. */
char *editorSource(EditorInputs *inputs, const char *path, size_t *length) {
    OpenFile key = {.path = path};
    const OpenFile *f = bsearch(&key, inputs->files.data, inputs->files.len, sizeof key, byPath);
    if (!f) return NULL;
    if (length) *length = f->length;
    return f->source;
}

/** @brief Keeping failed probes makes a newly opened module visible to existing importers. */
void editorCandidate(EditorInputs *inputs, const char *path) {
    *(const char **)vecPush(&inputs->candidates) = path;
}

/** @brief Discard internal module prefixes and diagnostic qualifiers for lookup. */
static const char *localName(const char *name) {
    const char *base = name;
    for (const char *p = name; *p; ++p)
        if (*p == '$' || *p == ':') base = p + 1;
    return base;
}

/** @brief A root request selects declarations by file. A direct import already
 * owns an unmerged declaration list, and exposes only its public members. */
static void declarations(Buf *out, Module *m, Ctx *ctx) {
    bool first = true;
    bufPutc(out, '[');
    for (size_t i = 0; i < vecLen(&m->funcs); i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f || funcIsMethod(f) || (ctx ? f->ctx != ctx : f->isPrivate)) continue;
        bufPrintf(out, "%s{\"kind\":\"fn\",\"name\":\"%s\",\"line\":%d,\"params\":%zu}",
                first ? "" : ",", localName(f->name), f->line, f->params.len);
        first = false;
    }
    for (size_t i = 0; i < vecLen(&m->structs); i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        if (!sd || (ctx ? sd->ctx != ctx : sd->isPrivate)) continue;
        bufPrintf(out, "%s{\"kind\":\"struct\",\"name\":\"%s\",\"line\":%d,\"fields\":%zu}",
                first ? "" : ",", localName(sd->name), sd->line, sd->fields.len);
        first = false;
        if (!ctx) continue;  /* methods are not module-level completions */
        for (size_t k = 0; k < vecLen(&sd->methods); k++) {
            FuncDef *md = *(FuncDef **)vecAt(&sd->methods, k);
            if (!md || md->ctx != ctx) continue;
            bufPrintf(out, "%s{\"kind\":\"method\",\"name\":\"%s\",\"line\":%d,\"container\":\"%s\"}",
                    first ? "" : ",", md->name, md->line, sd->name);
            first = false;
        }
    }
    for (size_t i = 0; i < vecLen(&m->types); i++) {
        TypeDef *td = *(TypeDef **)vecAt(&m->types, i);
        if (!td || (ctx ? td->ctx != ctx : td->isPrivate)) continue;
        bufPrintf(out, "%s{\"kind\":\"type\",\"name\":\"%s\",\"line\":%d,\"variants\":%zu}",
                first ? "" : ",", localName(td->srcName ? td->srcName : td->name), td->line, td->variants.len);
        first = false;
    }
    for (size_t i = 0; i < vecLen(&m->globals); i++) {
        GlobalDef *gd = *(GlobalDef **)vecAt(&m->globals, i);
        if (!gd || (ctx ? gd->ctx != ctx : gd->isPrivate)) continue;
        bufPrintf(out, "%s{\"kind\":\"global\",\"name\":\"%s\",\"line\":%d}", first ? "" : ",",
                localName(gd->name), gd->line);
        first = false;
    }
    for (size_t i = 0; i < vecLen(&m->traits); i++) {
        TraitDef *tr = *(TraitDef **)vecAt(&m->traits, i);
        if (!tr || (ctx && tr->modName)) continue;
        bufPrintf(out, "%s{\"kind\":\"trait\",\"name\":\"%s\",\"line\":%d,\"methods\":%zu}",
                first ? "" : ",", localName(tr->name), tr->line, tr->methods.len);
        first = false;
    }
    bufPutc(out, ']');
}

/** @brief Keep the single-file JSON schema independent of workspace metadata. */
void editorOutline(Module *m, Ctx *ctx) {
    Buf json;
    bufInit(&json, ctx->arena);
    bufPuts(&json, "{\"symbols\":");
    declarations(&json, m, ctx);
    bufPutc(&json, '}');
    puts(bufCstr(&json));
}

/** @brief Print the candidates and the loader's direct imports even on a failed check.
 * Plain diagnostic queries retain their original one-diagnostic-per-line format. */
void editorReport(EditorInputs *inputs, Module *root, Ctx *ctx) {
    const ExtcRequest *r = ctx->editor;
    if (r) {
        for (size_t i = 0; i < inputs->candidates.len; ++i)
            r->emit(r->user, &(ExtcFact){.kind=EC_INPUT,
                .site.path=*(const char **)vecAt(&inputs->candidates, i)});
        for (size_t i = 0; i < root->uses.len; ++i) {
            UseDecl *u = *(UseDecl **)vecAt(&root->uses, i);
            if (!u->file) continue;
            ExtcFact f = {.kind=EC_IMPORT, .site.path=ctx->path, .definition.path=u->file,
                          .name=u->shortName, .detail=u->importPath};
            r->emit(r->user, &f);
            f.kind = EC_OPEN_NAME;
            for (size_t k = 0; k < u->names.len; ++k) {
                f.name = *(const char **)vecAt(&u->names, k);
                r->emit(r->user, &f);
            }
            if (u->wildcard) { f.name = "*"; r->emit(r->user, &f); }
        }
        return;
    }
    Buf json;
    bufInit(&json, inputs->arena);
    bufPuts(&json, "{\"kind\":\"workspace\",\"inputs\":[");
    for (size_t i = 0; i < inputs->candidates.len; ++i) {
        bufPuts(&json, i ? ",\"" : "\"");
        bufJsonEscape(&json, *(const char **)vecAt(&inputs->candidates, i));
        bufPutc(&json, '"');
    }
    bufPuts(&json, "],\"imports\":[");
    bool first = true;
    for (size_t i = 0; i < root->uses.len; ++i) {
        UseDecl *u = *(UseDecl **)vecAt(&root->uses, i);
        if (!u->file) continue;
        if (!first) bufPutc(&json, ',');
        first = false;
        bufPuts(&json, "{\"name\":\"");
        bufJsonEscape(&json, u->shortName);
        bufPuts(&json, "\",\"module\":\"");
        bufJsonEscape(&json, u->importPath);
        bufPuts(&json, "\",\"file\":\"");
        bufJsonEscape(&json, u->file);
        bufPrintf(&json, "\",\"wildcard\":%s,\"names\":[", u->wildcard ? "true" : "false");
        for (size_t k = 0; k < u->names.len; ++k) {
            bufPuts(&json, k ? ",\"" : "\"");
            bufJsonEscape(&json, *(const char **)vecAt(&u->names, k));
            bufPutc(&json, '"');
        }
        bufPuts(&json, "],\"symbols\":");
        Module *imported = loadedDeclarations(u);
        if (imported) declarations(&json, imported, NULL);
        else bufPuts(&json, "[]");
        bufPutc(&json, '}');
    }
    bufPuts(&json, "],\"symbols\":");
    declarations(&json, root, ctx);
    bufPutc(&json, '}');
    puts(bufCstr(&json));
}

/** @brief An unfinished qualified selector may stop loading before type checking.
 * Supply public declarations from resolved imports only. Never synthesize a use. */
void editorPartialImports(Module *root, Ctx *c) {
    const ExtcRequest *r=c->editor;
    for (size_t i=0; i<root->uses.len; ++i) {
        UseDecl *u=*(UseDecl **)vecAt(&root->uses,i);
        Module *m=loadedDeclarations(u);
        if (!m) continue;
        for (size_t k=0; k<m->funcs.len; ++k) {
            FuncDef *f=*(FuncDef **)vecAt(&m->funcs,k);
            if (!f || f->isPrivate || funcIsMethod(f)) continue;
            const char *name=localName(f->name);
            ExtcLocation loc=editorLocation(f->ctx,f->nameSpan,name);
            if (loc.path) r->emit(r->user,&(ExtcFact){.kind=EC_FUNCTION,.name=name,
                .site=loc,.definition=loc,.detail="fn",.flags=EC_DECL});
        }
        for (size_t k=0; k<m->structs.len; ++k) {
            StructDef *s=*(StructDef **)vecAt(&m->structs,k);
            if (!s || s->isPrivate) continue;
            const char *name=localName(s->name);
            ExtcLocation loc=editorLocation(s->ctx,s->nameSpan,name);
            if (loc.path) r->emit(r->user,&(ExtcFact){.kind=EC_STRUCT,.name=name,
                .site=loc,.definition=loc,.detail="struct",.flags=EC_DECL});
        }
        for (size_t k=0; k<m->types.len; ++k) {
            TypeDef *t=*(TypeDef **)vecAt(&m->types,k);
            if (!t || t->isPrivate) continue;
            const char *name=localName(t->name);
            ExtcLocation loc=editorLocation(t->ctx,t->nameSpan,name);
            if (loc.path) r->emit(r->user,&(ExtcFact){.kind=EC_TYPE,.name=name,
                .site=loc,.definition=loc,.detail="type",.flags=EC_DECL});
        }
        for (size_t k=0; k<m->globals.len; ++k) {
            GlobalDef *g=*(GlobalDef **)vecAt(&m->globals,k);
            if (!g || g->isPrivate) continue;
            const char *name=localName(g->name);
            ExtcLocation loc=editorLocation(g->ctx,g->nameSpan,name);
            if (loc.path) r->emit(r->user,&(ExtcFact){.kind=EC_GLOBAL,.name=name,
                .site=loc,.definition=loc,.detail="global",.flags=EC_DECL});
        }
    }
}
