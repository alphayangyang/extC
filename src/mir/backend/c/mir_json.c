/* Target provider for std::json's two dynamic operations. The native type
 * dictionary supplies member names and tags. No host offsets or descriptors
 * escape into the target, including for recursive types. */
#include "emit_internal.h"
#include <string.h>

/** @brief Validate an imported encoder before defining its C symbol. */
static MirTypeId jsonFamily(MirModule *m, const MirDecl *d) {
    if (d->parameterTypes.len != 3) return 0;
    const MirTypeId *p = (const MirTypeId *)d->parameterTypes.data;
    const MirType *x = mirType(m, p[0]), *y = mirType(m, p[1]), *z = mirType(m, p[2]);
    if (!x || !y || !z || x->kind != MT_REF || y->kind != MT_REF || x->writable ||
        x->nullable || y->nullable || !y->writable || z->kind != MT_BUILTIN ||
        strcmp(z->name, "i64") || d->returnType != p[2]) return 0;
    const MirType *family = mirType(m, x->element), *byte = mirType(m, y->element);
    if (!family || family->kind != MT_ANY || !byte || byte->kind != MT_BUILTIN ||
        strcmp(byte->name, "u8")) return 0;
    return x->element;
}

/** @brief Return the user-visible name for a known payload. */
static const char *typeName(MirModule *m, MirTypeId id) {
    const MirType *t = mirType(m, id);
    if (mirIsView(t)) return arenaPrintf(m->arena, "slice<%s>", typeName(m, t->element));
    if (t->kind == MT_ARRAY)
        return arenaPrintf(m->arena, "[%lld]%s", (long long)t->length, typeName(m, t->element));
    const char *name = t->nominal ? t->nominal : t->name;
    if (!name) return "?";
    const char *end = strrchr(name, '$');
    return end && end[1] ? end + 1 : name;
}

/** @brief Select the active type without inspecting its value. */
static void emitTypeName(MirModule *m, Buf *out, const char **types, MirTypeId family) {
    const MirEnum *e = mirEnum(m, family);
    bufPrintf(out, "int64_t extc_any_type_name(const %s *v, uint8_t *out, int64_t cap) {\n"
                   "    const char *name = \"<none>\";\n    switch (%s) {\n",
              types[family], e->tagOnly ? "*v" : "v->tag");
    for (size_t k = 1; k < e->count; k++) {
        MirTypeId item = mirType(m, e->variants[k].payloadTypes[0])->element;
        bufPrintf(out, "    case %zu: name = ", k);
        mirCString(out, typeName(m, item));
        bufPuts(out, "; break;\n");
    }
    bufPuts(out, "    }\n    int64_t n = (int64_t)strlen(name);\n"
                 "    if (cap > 0) memcpy(out, name, (size_t)(n < cap ? n : cap));\n"
                 "    return n;\n}\n");
}

/** @brief Write a prefix into the supplied buffer while counting every byte. */
static void jsonWriter(Buf *out) {
    bufPuts(out,
        "#include <math.h>\n"
        "typedef struct { uint8_t *out; int64_t cap, len; } ExtcJson;\n"
        "static inline void json_put(ExtcJson *j, uint8_t c) {\n"
        "    if (j->len < j->cap) j->out[j->len] = c;\n"
        "    if (j->len < INT64_MAX) ++j->len;\n"
        "}\n"
        "static inline void json_raw(ExtcJson *j, const char *s) {\n"
        "    while (*s) json_put(j, (uint8_t)*s++);\n"
        "}\n"
        "static inline void json_string(ExtcJson *j, const uint8_t *s, int64_t n) {\n"
        "    static const char hex[] = \"0123456789abcdef\";\n"
        "    json_put(j, 34);\n"
        "    for (int64_t i = 0; i < n; ++i) {\n"
        "        uint8_t c = s[i];\n"
        "        if (c == 34 || c == 92) { json_put(j, 92); json_put(j, c); }\n"
        "        else if (c == 10) json_raw(j, \"\\\\n\");\n"
        "        else if (c == 9) json_raw(j, \"\\\\t\");\n"
        "        else if (c < 32) {\n"
        "            json_raw(j, \"\\\\u00\"); json_put(j, hex[c >> 4]); json_put(j, hex[c & 15]);\n"
        "        } else json_put(j, c);\n"
        "    }\n"
        "    json_put(j, 34);\n"
        "}\n");
}

/** @brief Discover the reachable public tree, stopping at ordinary refs. */
static void jsonVisit(MirModule *m, MirTypeId id, bool *needed) {
    if (needed[id]) return;
    needed[id] = true;
    const MirType *t = mirType(m, id);
    if (t->kind == MT_ANY) {
        const MirEnum *e = mirEnum(m, id);
        for (size_t k = 1; k < e->count; k++)
            jsonVisit(m, mirType(m, e->variants[k].payloadTypes[0])->element, needed);
    } else if (t->kind == MT_ARRAY || t->kind == MT_VIEW) jsonVisit(m, t->element, needed);
    else if (t->kind == MT_RECORD) {
        const MirRecord *r = mirRecord(m, id);
        for (size_t k = 0; r && k < r->count; k++)
            if (!r->privateFields || !r->privateFields[k]) jsonVisit(m, r->fields[k].type, needed);
    }
}

/** @brief Encode signed, unsigned, boolean and finite floating values. */
static void jsonNumber(Buf *out, const MirType *t) {
    if (!strcmp(t->name, "bool")) {
        bufPuts(out, "    json_raw(j, *v ? \"true\" : \"false\");\n");
        return;
    }
    bufPuts(out, "    char number[64];\n");
    if (*t->name == 'f') {
        bufPuts(out, "    if (!isfinite(*v)) { json_raw(j, \"null\"); return; }\n");
        bufPrintf(out, "    snprintf(number, sizeof number, \"%s\", (double)*v);\n",
                  !strcmp(t->name, "f32") ? "%.9g" : "%.17g");
    } else if (*t->name == 'u')
        bufPuts(out, "    snprintf(number, sizeof number, \"%llu\", (unsigned long long)*v);\n");
    else bufPuts(out, "    snprintf(number, sizeof number, \"%lld\", (long long)*v);\n");
    bufPuts(out, "    json_raw(j, number);\n");
}

/** @brief Emit a type-directed walk with one definition per reachable type. */
static void jsonValue(MirModule *m, Buf *out, MirTypeId id) {
    const MirType *t = mirType(m, id);
    const MirEnum *e = mirEnum(m, id);
    const MirRecord *r = mirRecord(m, id);
    bufPuts(out, "    (void)v;\n    if (depth > 128) { json_raw(j, \"null\"); return; }\n");
    if (t->hiddenRepresentation) bufPuts(out, "    json_raw(j, \"null\");\n");
    else if (t->kind == MT_BUILTIN) jsonNumber(out, t);
    else if (t->kind == MT_BYTES) bufPuts(out, "    json_string(j, v->data, v->len);\n");
    else if ((t->kind == MT_ANY || t->kind == MT_ENUM) && e) {
        bufPrintf(out, "    switch (%s) {\n", e->tagOnly ? "*v" : "v->tag");
        for (size_t k = 0; k < e->count; k++) {
            if (t->kind == MT_ANY) {
                if (!k) continue;
                MirTypeId item = mirType(m, e->variants[k].payloadTypes[0])->element;
                bufPrintf(out, "    case %zu: json_t%zu(j, v->data.v%zu.f0, depth+1); break;\n", k, item, k);
            } else {
                bufPrintf(out, "    case %zu: json_string(j, (const uint8_t *)", k);
                mirCString(out, e->variants[k].name);
                bufPrintf(out, ", %zu); break;\n", strlen(e->variants[k].name));
            }
        }
        bufPuts(out, "    default: json_raw(j, \"null\"); break;\n    }\n");
    } else if (t->kind == MT_RECORD && r) {
        bufPuts(out, "    json_put(j, '{');\n");
        bool first = true;
        for (size_t k = 0; k < r->count; k++) {
            if (r->privateFields && r->privateFields[k]) continue;
            if (!first) bufPuts(out, "    json_put(j, ',');\n");
            first = false;
            bufPuts(out, "    json_string(j, (const uint8_t *)");
            mirCString(out, r->fields[k].name);
            bufPrintf(out, ", %zu);\n    json_put(j, ':'); json_t%zu(j, &v->%s, depth+1);\n",
                      strlen(r->fields[k].name), r->fields[k].type, MC_MEMBER(r, k));
        }
        bufPuts(out, "    json_put(j, '}');\n");
    } else if (t->kind == MT_ARRAY || t->kind == MT_VIEW) {
        const char *len = t->kind == MT_ARRAY ? arenaPrintf(m->arena, "%lldLL", (long long)t->length) : "v->len";
        bufPrintf(out, "    json_put(j, '[');\n    for (int64_t k = 0; k < %s; k++) {\n"
                       "        if (k) json_put(j, ',');\n"
                       "        json_t%zu(j, &v->data[k], depth+1);\n    }\n    json_put(j, ']');\n",
                  len, t->element);
    } else bufPuts(out, "    json_raw(j, \"null\");\n");
}

/** @brief Define only the two requested target providers, never by bare symbol alone. */
const char *mirEmitJson(MirModule *m, Buf *out, const char **types) {
    MirTypeId family = 0;
    bool encode = false, name = false;
    for (size_t k = 0; k < m->declarations.len; k++) {
        const MirDecl *d = mirDecl(m, k);
        const MirBoundary *c = d->boundary;
        if (!c || !c->library || strcmp(c->library, "extc-runtime") || !c->symbol ||
            c->body || c->exported) continue;
        if (!strcmp(c->symbol, "extc_any_json")) encode = true;
        else if (!strcmp(c->symbol, "extc_any_type_name")) name = true;
        else continue;
        MirTypeId id = jsonFamily(m, d);
        if (!id || !types[id] || (family && family != id)) return "unsupported dynamic encoder signature";
        family = id;
    }
    if (name) emitTypeName(m, out, types, family);
    if (!encode) return NULL;
    jsonWriter(out);
    bool *needed = arenaAllocZero(m->arena, m->types.len * sizeof *needed);
    jsonVisit(m, family, needed);
    for (int body = 0; body < 2; body++) {
        for (size_t id = 1; id < m->types.len; id++) {
            if (!needed[id]) continue;
            if (!types[id]) return "unsupported dynamic encoder payload";
            bufPrintf(out, "static void json_t%zu(ExtcJson *j, %s const *v, int depth)", id, types[id]);
            if (!body) bufPuts(out, ";\n");
            else {
                bufPuts(out, " {\n");
                jsonValue(m, out, id);
                bufPuts(out, "}\n");
            }
        }
    }
    bufPrintf(out, "int64_t extc_any_json(const %s *v, uint8_t *out, int64_t cap) {\n"
                   "    ExtcJson j = {out, cap, 0}; json_t%zu(&j, v, 0); return j.len;\n}\n", types[family], family);
    return NULL;
}
