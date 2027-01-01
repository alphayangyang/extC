/* Readable C is a presentation of the production C lowering. Only this
 * entry point creates a spelling environment. In particular, names never
 * become MIR identities or alter a cached analysis. */
#include "emit_internal.h"
#include <stdlib.h>
#include <ctype.h>

/* Scoped to a single synchronous emission, like driver fact capture. */
_Thread_local McReadable *mcReadable;

typedef struct RcWord {
    const char *name;
    struct RcWord *next;
} RcWord;

typedef struct {
    Arena *arena;
    RcWord **buckets;
    size_t count;
} RcSet;

/** @brief Allocate a set owned by the current emission. */
static RcSet rcSet(Arena *a, size_t count) {
    return (RcSet){a, arenaAllocZero(a, count * sizeof(RcWord *)), count};
}

/** @brief Look up a complete identifier and optionally reserve it. */
static bool rcKnown(RcSet *set, const char *s, bool insert) {
    if (!set) return false;
    size_t hash = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) hash = hash * 31 + *p;
    RcWord **list = &set->buckets[hash % set->count];
    for (RcWord *w = *list; w; w = w->next) if (!strcmp(w->name, s)) return true;
    if (insert) {
        RcWord *w = arenaAlloc(set->arena, sizeof *w);
        *w = (RcWord){s, *list};
        *list = w;
    }
    return false;
}

/** @brief Test an ASCII identifier lead byte. */
static bool rcAlpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

/** @brief Test an ASCII decimal digit. */
static bool rcDigit(char c) { return c >= '0' && c <= '9'; }

/* Collapse module and specialization separators, keeping useful components
 * within C11's 63 significant internal identifier characters. */
/** @brief Build the common stem of a source-derived identifier. */
static const char *rcStem(Arena *a, const char *s) {
    Buf b;
    bufInit(&b, a);
    bool sep = false;
    for (; s && *s && b.len < 48; ++s) {
        if (!rcAlpha(*s) && !rcDigit(*s)) { sep = true; continue; }
        if (*s == '_') { sep = true; continue; }
        if (b.len && sep) bufPutc(&b, '_');
        sep = false;
        bufPutc(&b, *s);
    }
    return b.len ? bufCstr(&b) : "value";
}

/** @brief Select an unused spelling, qualifying duplicates deterministically. */
static const char *rcUnique(RcSet *set, const char *base) {
    if (strlen(base) > 52) base = arenaStrndup(set->arena, base, 52);
    const char *s = base;
    for (size_t i = 2; rcKnown(set, s, true); ++i)
        s = arenaPrintf(set->arena, "%s_%zu", base, i);
    return s;
}

/** @brief Keep keywords, platform macros and compiler-private namespaces separate. */
static bool rcReserved(const char *s) {
    static const char *const words[] = {
        "auto","break","case","char","const","continue","default","do","double","else",
        "enum","extern","float","for","goto","if","inline","int","long","register","restrict",
        "return","short","signed","sizeof","static","struct","switch","typedef","union","unsigned",
        "void","volatile","while","bool","true","false","alignas","alignof","typeof","nullptr",
        "static_assert","constexpr","thread_local","asm","errno","stdin","stdout","stderr",
        "linux","unix","near","far","max","min","major","minor","index","assert","complex",
        "imaginary","signbit","isnan","isinf","isfinite","fpclassify","alloca","va_arg",
        "st_mtime","st_atime","st_ctime","s6_addr","s6_addr16","s6_addr32",
        "sa_handler","sa_sigaction","si_addr","si_pid","si_uid","si_status","si_value",
        "h_addr","environ","timezone","daylight","signgam",
        "activation","handle","unit","fmt","home","borrowed","spare","result","state","wide"
    };
    if (!*s || !islower((unsigned char)*s) || !strncmp(s, "extc_", 5) ||
        !strncmp(s, "generation", 10) || !strncmp(s, "rc_", 3)) return true;
    if (strchr("bftgvxmaq", *s) && rcDigit(s[1])) return true;
    for (size_t i = 0; i < sizeof words / sizeof *words; ++i)
        if (!strcmp(s, words[i])) return true;
    return false;
}

/** @brief Allocate names by field identity while preserving native protocols. */
static void rcFields(McReadable *rc, const MirReclamation *gc) {
    MirModule *m = rc->module;
    Arena *a = m->arena;
    rc->memberNames = arenaAllocZero(a, m->records.len * sizeof *rc->memberNames);
    /* Trace paths consist of field numbers and array extents. Keep the
     * canonical spelling on those layouts and on fixed native protocols. */
    bool *fixed = arenaAllocZero(a, m->types.len * sizeof(bool));
    for (size_t b = 0; b < m->bodies.len; ++b) {
        MirBody *fn = vecAt(&m->bodies, b);
        for (size_t j = 0; j < fn->blocks.len; ++j) {
            MirBlock *block = *(MirBlock **)vecAt(&fn->blocks, j);
            for (size_t k = 0; k < block->code.len; ++k) {
                MirInst *op = *(MirInst **)vecAt(&block->code, k);
                if (mirFullProduct(op)) fixed[op->typeId] = true;
            }
        }
    }
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirRecord *r = mirRecord(m, id);
        if (!r || !r->count) continue;
        bool raw = fixed[id] || mirPackedBlob(m, id) || r->role != PROVIDER_DATA ||
                   (gc->layouts && gc->layouts[id].width);
        const char **fields = arenaAlloc(a, r->count * sizeof *fields);
        rc->memberNames[id] = fields;
        RcSet used = rcSet(a, r->count * 2 + 1);
        for (size_t k = 0; k < r->count; ++k) {
            const char *name = rcStem(a, r->fields[k].name);
            if (rcReserved(name) || m->prologues.len) name = arenaPrintf(a, "field_%s", name);
            fields[k] = raw ? arenaPrintf(a, "m%zu", k) : rcUnique(&used, name);
        }
    }
}

/** @brief Resolve one field of the current typed record. */
const char *mcReadableMember(const MirRecord *r, size_t k) {
    size_t id = (size_t)(r - (const MirRecord *)mcReadable->module->records.data);
    return mcReadable->memberNames[id][k];
}

typedef struct {
    McReadable *rc;
    RcSet used;
    const char **typeNames, **functions, **globalNames;
    const char **locals, **results;
    bool inBody;
    size_t slots;
    const char *source;
} RcNames;

/* Skip pp-numbers (including exponents), comments and escaped literals.
 * Only an entire identifier in a generated section is a possible reference. */
/** @brief Advance over one complete token within an emitter section. */
static const char *rcToken(const char *p, const char *end) {
    char c = *p++;
    if (c == '"' || c == '\'') {
        while (p < end) {
            if (*p == '\\' && p+1 < end) p += 2;
            else if (*p++ == c) break;
        }
    } else if (c == '/' && p < end && *p == '/') {
        while (p < end && *p != '\n') ++p;
    } else if (c == '/' && p < end && *p == '*') {
        for (++p; p < end; ++p)
            if (p+1 < end && *p == '*' && p[1] == '/') return p+2;
    } else if (rcDigit(c) || rcAlpha(c)) {
        while (p < end && (rcDigit(*p) || rcAlpha(*p) ||
               (rcDigit(c) && (*p == '.' || ((*p == '+' || *p == '-') && strchr("EePp", p[-1])))))) ++p;
    }
    return p;
}

/** @brief Parse a canonical decimal id with a checked upper bound. */
static size_t rcIndex(const char *p, const char *end) {
    size_t id = 0;
    if (p == end || (*p == '0' && p+1 < end)) return SIZE_MAX;
    for (; p < end; ++p) {
        if (!rcDigit(*p) || id > (SIZE_MAX-9)/10) return SIZE_MAX;
        id = 10 * id + (size_t)(*p - '0');
    }
    return id;
}

/** @brief Collect names already used in the designated scope. */
static void rcReserve(RcSet *set, const char *p, const char *end) {
    const char *start = p;
    while (p < end) {
        const char *q = rcToken(p, end);
        bool field = (p > start && p[-1] == '.') || (p-start >= 2 && p[-2] == '-' && p[-1] == '>');
        if (!field && rcAlpha(*p) && q-p <= 63) {
            char word[64];
            memcpy(word, p, q-p);
            word[q-p] = 0;
            if (!rcKnown(set, word, false)) rcKnown(set, arenaStrndup(set->arena, p, q-p), true);
        }
        p = q;
    }
}

/** @brief Assign names to types, bodies and globals after scanning the product. */
static void rcAllocate(RcNames *n, const char *text, size_t length) {
    McReadable *rc = n->rc;
    MirModule *m = rc->module;
    Arena *a = m->arena;
    n->source = text;
    n->results = arenaAllocZero(a, (m->instructionCount + 1) * sizeof(char *));
    n->used = rcSet(a, 4093);
    rcReserve(&n->used, text, text+length);
    RcSet native = rcSet(a, 509);
    rcReserve(&native, text, text+rc->typeOffset);
    rcReserve(&native, text+rc->imports, text+rc->helpers);
    for (size_t j = 0; j < m->declarations.len; ++j) {
        const MirBoundary *c = mirDecl(m, j)->boundary;
        if (c && c->symbol) rcKnown(&native, c->symbol, true);
    }
    n->typeNames = arenaAllocZero(a, m->types.len * sizeof(char *));
    n->functions = arenaAllocZero(a, m->bodies.len * sizeof(char *));
    n->globalNames = arenaAllocZero(a, m->globals.len * sizeof(char *));
    for (size_t i = 1; i < m->types.len; ++i) {
        const MirType *t = mirType(m, i);
        if (rcKnown(&native, arenaPrintf(a, "t%zu", i), false)) continue;
        const char *name = NULL;
        if (t->kind == MT_ARRAY) {
            const MirType *item = mirType(m, t->element);
            name = arenaPrintf(a, "Array_%s_%lld", rcStem(a, item->name), (long long)t->length);
        } else if (mirRecord(m, i) || mirEnum(m, i)) {
            name = arenaPrintf(a, "Type_%s", rcStem(a, t->name));
        }
        if (name) n->typeNames[i] = rcUnique(&n->used, name);
    }
    for (size_t i = 0; i < m->bodies.len; ++i) {
        MirBody *fn = vecAt(&m->bodies, i);
        if (rcKnown(&native, arenaPrintf(a, "f%zu", i), false)) continue;
        const char *name = arenaPrintf(a, "app_%s", rcStem(a, fn->decl->name));
        n->functions[i] = rcUnique(&n->used, name);
    }
    for (size_t i = 0; i < m->globals.len; ++i) {
        const MirGlobal *g = vecAt(&m->globals, i);
        if (rcKnown(&native, arenaPrintf(a, "g%zu", i), false)) continue;
        n->globalNames[i] = rcUnique(&n->used, arenaPrintf(a, "global_%s", rcStem(a, g->name)));
    }
}

/** @brief Name actual local slots, taking account of lowered binding identities. */
static void rcLocals(RcNames *n, size_t id) {
    McReadable *rc = n->rc;
    MirModule *m = rc->module;
    MirBody *fn = vecAt(&m->bodies, id);
    Vec *locals = &rc->functions[id].locals;
    n->slots = locals->len;
    n->locals = arenaAlloc(m->arena, (1+n->slots) * sizeof *n->locals);
    RcSet local = rcSet(m->arena, 2*n->slots + 67);
    const McFunction *part = &rc->functions[id];
    rcReserve(&local, n->source + part->begin, n->source + part->end);
    /* Saved coroutine/GC slots are #define aliases. Keep their namespace
     * disjoint from member tokens, including state->busy and wide->fieldN. */
    const char *head = n->source + part->begin;
    bool *alias = arenaAllocZero(m->arena, (1+n->slots) * sizeof *alias);
    const char *end = n->source + part->end;
    for (const char *q = head; q < end && (q = memchr(q, '#', end-q)); ++q) {
        if (end-q <= 9 || strncmp(q, "#define x", 9)) continue;
        const char *start = q+9;
        size_t slot = rcIndex(start, rcToken(start, end));
        if (slot < n->slots) alias[slot] = true;
    }
    for (size_t i = 0; i < n->slots; ++i) {
        const char *key = ((Local *)vecAt(locals, i))->name;
        const char *s = i < fn->params.len ? ((MirParam *)vecAt(&fn->params, i))->name : key;
        for (size_t k = 0; k < rc->origins->bindings.len; ++k) {
            const MirBindingOrigin *o = vecAt(&rc->origins->bindings, k);
            if (o->body == id && !strcmp(o->key, key)) { s = o->spelling; break; }
        }
        if (s && !strncmp(s, "__extc_", 7)) s += 7;
        s = rcStem(m->arena, s);
        if (rcReserved(s) || m->prologues.len || !strncmp(s, "app_", 4) || !strncmp(s, "global_", 7)) s = arenaPrintf(m->arena, "local_%s", s);
        if (alias[i]) s = arenaPrintf(m->arena, "rc_slot_%zu_%s", i, s);
        n->locals[i] = rcUnique(&local, s);
    }
    /* Ordered calls often have to remain separate statements. Give their
     * results and record constructors names even when there is no binding. */
    if (!n->inBody) return;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *op = *(MirInst **)vecAt(&b->code, k);
            const char *stem = NULL;
            if (op->opcode == MIR_CALL) {
                MirBodyId target = mirCallee(m, op);
                if (target < m->bodies.len)
                    stem = ((MirBody *)vecAt(&m->bodies, target))->decl->name;
            } else if (op->opcode == MIR_AGGREGATE && mirRecord(m, op->typeId)) {
                stem = mirType(m, op->typeId)->name;
            }
            if (!stem) continue;
            const char *method = strrchr(stem, '.');
            if (method) stem = method+1;
            const char *base = arenaPrintf(m->arena, "%s_%s", op->opcode == MIR_CALL ? "call" : "value",
                                           rcStem(m->arena, stem));
            n->results[op->uid] = rcUnique(&local, base);
        }
    }
}

/* Enum payloads and frozen-layout witnesses also have fN *members*.
 * They are not references to functions. Never edit native text. */
/** @brief Render token references in one typed section. */
static void rcWrite(Buf *out, RcNames *n, const char *p, size_t length, bool layout) {
    MirModule *m = n->rc->module;
    const char *start = p, *end = p + length, *chunk = p;
    for (const char *q; p < end; p = q) {
        q = rcToken(p, end);
        if (q-p < 2 || !rcDigit(p[1]) || !strchr("xtfgv", *p)) continue;
        if ((p > start && p[-1] == '.') || (p-start >= 2 && p[-2] == '-' && p[-1] == '>')) continue;
        size_t i = rcIndex(p+1, q);
        const char *name = NULL;
        if (*p == 't' && i < m->types.len) name = n->typeNames[i];
        if (*p == 'v' && n->inBody && i <= m->instructionCount) name = n->results[i];
        if (*p == 'x' && i < n->slots) name = n->locals[i];
        if (*p == 'f' && !layout && i < m->bodies.len) name = n->functions[i];
        if (*p == 'g' && i < m->globals.len) name = n->globalNames[i];
        if (name) {
            bufPutn(out, chunk, p-chunk);
            bufPuts(out, name);
            chunk = q;
        }
    }
    bufPutn(out, chunk, end-chunk);
}

/** @brief Emit a comment-safe input location without changing C diagnostics. */
static void rcOrigin(Buf *out, McReadable *rc, size_t id) {
    const char *file = rc->functions[id].sourcePath;
    MirBody *fn = vecAt(&rc->module->bodies, id);
    int line = 0;
    for (size_t j = 0; !line && j < fn->blocks.len; ++j) {
        const MirBlock *block = *(MirBlock **)vecAt(&fn->blocks, j);
        if (block->code.len) line = mirLine(rc->origins, (*(MirInst **)block->code.data)->uid);
    }
    bufPuts(out, "\n/* ");
    for (const char *p = file ? file : "generated"; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        bufPutc(out, c < 32 || c > 126 || c == '*' || c == '?' || c == '\\' ? '_' : (char)c);
    }
    bufPrintf(out, ":%d */\n", line);
}

#include "readable_project.inc"
#include "readable_expr.inc"
#include "readable_arith.inc"
#include "readable_flow.inc"
#include "readable_locals.inc"
#include "readable_format.inc"

/** @brief Render a single translation unit and optional project from the same plan. */
void mcRenderReadable(McReadable *rc, Buf *out, MirCProduct *product) {
    if (!rc->module->bodies.len) return;
    RcNames n = {.rc = rc};
    const char *s = bufCstr(out);
    rcAllocate(&n, s, out->len);
    McProject *proj = rc->project;
    RcProjectPlan *plan = proj ? rcProjectPlan(rc, s, out->len) : NULL;
    Buf result;
    bufInit(&result, out->arena);
    bufPutn(&result, s, rc->typeOffset);
    size_t offset = result.len;
    bufPuts(&result, "\n/* Value layouts */\n");
    rcWrite(&result, &n, s+rc->typeOffset, rc->layouts-rc->typeOffset, true);
    if (proj) {
        McFile *types = rcFile(proj, "include/types.h");
        bufPuts(&types->content, "#include <stdbool.h>\n#include <stdint.h>\n#include <stddef.h>\n");
        bufPutn(&types->content, result.data+offset, result.len-offset);
        rcInclude(&proj->driver, types);
        offset = result.len;
    }
    rcWrite(&result, &n, s+rc->layouts, rc->imports-rc->layouts, false);
    bufPutn(&result, s+rc->imports, rc->helpers-rc->imports);
    rcWrite(&result, &n, s+rc->helpers, rc->functions[0].prototype-rc->helpers, false);
    if (proj) rcSection(proj, "native.h", result.data+offset, result.len-offset);
    bufPuts(&result, "\n/* Forward declarations */\n");
    for (size_t i = 0; i < rc->module->bodies.len; ++i) {
        size_t pos = rc->functions[i].prototype;
        size_t stop = i+1 < rc->module->bodies.len ? rc->functions[i+1].prototype : rc->data;
        rcLocals(&n, i);
        offset = result.len;
        Arena scratch;
        arenaInit(&scratch, 1024);
        rcFormat(&result, &scratch, &n, s+pos, stop-pos);
        arenaReset(&scratch);
        if (proj) rcProjectPrototype(plan, i, result.data+offset, result.len-offset);
    }
    n.slots = 0;
    offset = result.len;
    rcWrite(&result, &n, s+rc->data, rc->functions[0].begin-rc->data, false);
    if (proj) rcProjectSources(proj, plan, result.data+offset, result.len-offset);
    if (product->constantData && product->constantData->len) {
        Buf renamed;
        bufInit(&renamed, out->arena);
        rcWrite(&renamed, &n, product->constantData->data, product->constantData->len, false);
        *product->constantData = renamed;
    }
    n.inBody = true;
    for (size_t i = 0; i < rc->module->bodies.len; ++i) {
        McFunction *fn = &rc->functions[i];
        rcLocals(&n, i);
        offset = result.len;
        rcOrigin(&result, rc, i);
        size_t signature = result.len + fn->signature - fn->begin;
        rcWrite(&result, &n, s+fn->begin, fn->signature-fn->begin, false);
        Arena scratch;
        arenaInit(&scratch, 4096);
        const char *body = arenaStrndup(&scratch, s+fn->signature, fn->end-fn->signature);
        body = rcFold(&scratch, body);
        body = rcFlow(&scratch, body);
        body = rcArithmetic(&scratch, body);
        body = rcLocalize(&scratch, body);
        rcFormat(&result, &scratch, &n, body, strlen(body));
        arenaReset(&scratch);
        if (proj) {
            RcModule *mod = plan->owner[i];
            Buf *dst = &mod->code->content;
            if (mod->closed && plan->external[i]) {
                bufPutn(dst, result.data+offset, signature-offset);
                offset = signature + strlen("EXTC_MIR_LOCAL ");
            }
            bufPutn(dst, result.data+offset, result.len-offset);
        }
    }
    n.inBody = false;
    n.slots = 0;
    offset = result.len;
    bufPuts(&result, "\n/* C ABI and process entry */\n");
    rcWrite(&result, &n, s+rc->adapters, out->len-rc->adapters, false);
    if (proj) {
        rcSection(proj, "runtime/entry.c", result.data+offset, result.len-offset);
        proj->length = result.len;
    }
    *out = result;
}

/** @brief Scope the optional name table to a single production lowering. */
const char *mirEmitReadableC(MirModule *m, MirOrigins *o, MirAnalyses *a, Buf *out, MirCProduct *product, McProject *project) {
    /* A native macro can silently redirect a field access after its layout
     * has been declared. An include can also depend on __FILE__ or order.
     * Preserve this unit verbatim, including its original static linkage. */
    if (m->prologues.len) return mirEmitC(m, o, a, out, product);
    for (size_t i = 0; i < m->declarations.len; ++i) {
        const MirBoundary *c = mirDecl(m, i)->boundary;
        if (!c) continue;
        if (project && (c->exported || c->untrackedInput)) project->nativeLink = true;
        if (c->body && (strchr(c->body, '#') || strstr(c->body, "%:") || strstr(c->body, "?" "?=")))
            return mirEmitC(m, o, a, out, product);
    }
    McReadable rc = {.module=m, .origins=o, .project=project};
    rc.functions = arenaAllocZero(m->arena, (1+m->bodies.len) * sizeof *rc.functions);
    rcFields(&rc, mirReclamation(a));
    McReadable *saved = mcReadable;
    mcReadable = &rc;
    const char *error = mirEmitC(m, o, a, out, product);
    mcReadable = saved;
    if (!error) {
        if (project && product->externalNative) project->nativeLink = true;
        mcRenderReadable(&rc, out, product);
    }
    return error;
}
