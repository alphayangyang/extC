/* Build-time results have a canonical wire format. Every product object
 * is initialized by the target compiler or from an exact-layout array. */
#include "emit_internal.h"
#include <string.h>

/** @brief Stream large static byte tables without decimal conversion or long C lines. */
static void frozenBytes(Buf *out, const unsigned char *bytes, size_t count) {
    bufPuts(out, "\"");
    for (size_t k = 0; k < count; k++) {
        unsigned v = bytes[k];
        if (k && k % 80 == 0) bufPuts(out, "\"\n\"");
        char octal[] = {'\\', '0' + (char)(v >> 6), '0' + (char)((v >> 3) & 7), '0' + (char)(v & 7)};
        bufPutn(out, octal, 4);
    }
    bufPuts(out, "\"");
}

/** @brief A transport symbol is not necessarily laid out like a C object. */
static const char *externalSymbol(const MirGlobal *g, const MirCProduct *product) {
    return g->buildSlot && g->buildSlot <= product->symbolCount ? product->symbols[g->buildSlot - 1] : NULL;
}

/** @brief Emit from the verified transport stream, without allocating a
 * second constant tree or treating a host address as a target pointer. */
static void initializer(Buf *out, MirModule *m, const char **types,
                        MirTypeId id, const unsigned char *bytes, const unsigned char **tail) {
    const MirType *t = mirType(m, id);
    const MirRecord *record = mirRecord(m, id);
    const MirEnum *en = mirEnum(m, id);
    if (mirPackedBlob(m, id)) {
        uint32_t n = 0;
        for (unsigned j = 0; j < 4; ++j) n |= (uint32_t)bytes[j] << (8*j);
        bufPuts(out, "{.m0={.data=(uint8_t *)");
        frozenBytes(out, *tail, n);
        bufPrintf(out, ",.len=%u}}", n);
        *tail += n;
    } else if (t->kind == MT_ARRAY) {
        size_t stride = mirPackedWidth(m, t->element);
        const MirType *elem = mirType(m, t->element);
        bufPuts(out, "{.data=");
        if (elem->kind == MT_BUILTIN && (!strcmp(elem->name, "u8") || !strcmp(elem->name, "i8"))) {
            frozenBytes(out, bytes, (size_t)t->length);
        } else {
            bufPuts(out, "{");
            for (int64_t j = 0; j < t->length; j++, bytes += stride) {
                if (j) bufPuts(out, j % 32 ? "," : ",\n");
                initializer(out, m, types, t->element, bytes, tail);
            }
            bufPuts(out, "}");
        }
        bufPuts(out, "}");
    } else if (record) {
        bufPuts(out, record->count ? "{" : "{0");
        for (size_t j = 0; j < record->count; j++) {
            MirTypeId field = record->fields[j].type;
            bufPrintf(out, "%s.%s=", j ? "," : "", MC_MEMBER(record, j));
            initializer(out, m, types, field, bytes, tail);
            bytes += mirPackedWidth(m, field);
        }
        bufPuts(out, "}");
    } else if (en && !en->tagOnly) {
        uint32_t tag = 0;
        for (unsigned j = 0; j < 4; j++) tag |= (uint32_t)bytes[j] << (8*j);
        const MirVariant *v = &en->variants[tag];
        bufPrintf(out, "{.tag=%u", tag);
        bytes += 4;
        for (size_t j = 0; j < v->count; j++) {
            bufPrintf(out, ",.data.v%u.f%zu=", tag, j);
            initializer(out, m, types, v->payloadTypes[j], bytes, tail);
            bytes += mirPackedWidth(m, v->payloadTypes[j]);
        }
        bufPuts(out, "}");
    } else {
        MirConstant scalar = mirPackedScalar(m, id, bytes);
        mcStaticData(out, m, types, id, &scalar);
    }
}

/** @brief Only anonymous expressions with the same type may share a constant. */
static size_t sameData(MirModule *m, size_t j) {
    const MirGlobal *g = vecAt(&m->globals, j);
    if (!g->anonymousValue) return j;
    for (size_t k = 0; k < j; k++) {
        const MirGlobal *earlier = vecAt(&m->globals, k);
        if (earlier->anonymousValue && earlier->typeId == g->typeId && earlier->packedBytes && earlier->byteCount == g->byteCount &&
            !memcmp(g->packedBytes, earlier->packedBytes, g->byteCount)) return k;
    }
    return j;
}

/** @brief Transfer one field or array, advancing a byte cursor. */
static void transfer(Buf *out, MirModule *m, MirTypeId id, const char *expr, size_t depth) {
    const MirRecord *record = mirRecord(m, id);
    const MirType *t = mirType(m, id);
    const MirEnum *layout = mirEnum(m, id);
    if (mirPackedBlob(m, id)) {
        bufPrintf(out, "{ uint32_t n = (uint32_t)%s.m0.len; "
                       "for (int j=0;j<4;j++) *p++=(uint8_t)(n>>(8*j)); } ", expr);
    } else if (layout && !layout->tagOnly) {
        size_t payload = mirPackedWidth(m, id) - 4;
        bufPrintf(out, "{ uint32_t tag = %s.tag; for (int k=0;k<4;k++) *p++=(uint8_t)(tag>>(8*k)); "
                       "memset(p,0,%zu); unsigned char *limit=p+%zu; ", expr, payload, payload);
        bufPuts(out, "switch(tag) { ");
        for (size_t k = 0; k < layout->count; ++k) {
            const MirVariant *v = &layout->variants[k];
            if (!v->count) continue;
            bufPrintf(out, "case %zu: ", k);
            for (size_t j = 0; j < v->count; ++j)
                transfer(out, m, v->payloadTypes[j],
                         arenaPrintf(m->arena, "%s.data.v%zu.f%zu", expr, k, j), depth + 1);
            bufPuts(out, "break; ");
        }
        bufPuts(out, "} p=limit; } ");
    } else if (record) {
        if (!record->count) bufPuts(out, "*p++ = 0; ");
        for (size_t k = 0; k < record->count; k++)
            transfer(out, m, record->fields[k].type, arenaPrintf(m->arena, "%s.%s", expr, MC_MEMBER(record, k)), depth + 1);
    } else if (t->kind == MT_ARRAY) {
        if (mirPackedWidth(m, t->element) == 1 && mirType(m, t->element)->kind == MT_BUILTIN) {
            bufPrintf(out, "memcpy(p, %s.data, %lld); ",
                      expr, (long long)t->length);
            bufPrintf(out, "p += %lld; ", (long long)t->length);
            return;
        }
        bufPrintf(out, "for (size_t k%zu=0; k%zu<%lld; k%zu++) { ", depth, depth, (long long)t->length, depth);
        transfer(out, m, t->element, arenaPrintf(m->arena, "%s.data[k%zu]", expr, depth), depth + 1);
        bufPuts(out, "} ");
    } else {
        size_t width = mirPackedWidth(m, id);
        bufPrintf(out, "{ uint%zu_t bits = 0; _Static_assert(sizeof bits == sizeof %s, "
                       "\"unsupported scalar layout\"); ", width * 8, expr);
        bufPrintf(out, "memcpy(&bits, &%s, sizeof bits); for (size_t k=0; k<sizeof bits; k++) "
                       "*p++ = (uint8_t)(bits >> (8*k)); } ", expr);
    }
}

/** @brief Emit typed constants or a host result writer. No target decoder. */
const char *mirEmitBuildValues(MirModule *m, Buf *out, const char **types,
                               bool state, bool *needed, const MirCProduct *product) {
    *needed = false;
    for (size_t j = 0; j < m->globals.len; j++) {
        const MirGlobal *g = vecAt(&m->globals, j);
        if (!g->buildSlot) continue;
        if (m->runnerSlots) {
            *needed = true;
            if (mirPackedVariable(m, g->typeId))
                bufPrintf(out, "static uint8_t *tail%zu;\nstatic uint32_t bytes%zu;\n", j, j);
            continue;
        }
        if (!g->packedBytes) return "missing frozen build-time value";
        bool writable = mcInstanceGlobal(g);
        *needed |= writable && state;
        size_t first = sameData(m, j);
        if (first == j) {
            const char *type = types[g->typeId];
            const char *symbol = externalSymbol(g, product);
            if (symbol && (!writable || state)) {
                /* Reject any disagreement about an external array shape. */
                const MirType *t = mirType(m, g->typeId);
                if (t->kind != MT_ARRAY) return "expected an external array";
                while (t->kind == MT_ARRAY) t = mirType(m, t->element);
                if (t->kind != MT_BUILTIN || (t->name[0] != 'u' && t->name[0] != 'i'))
                    return "unsupported external array element";
                bufPrintf(out, "extern const %s %s;\n_Static_assert(sizeof(%s) == %zu && "
                               "_Alignof(%s) <= 16, \"external array layout\");\n",
                          type, symbol, type, g->byteCount, type);
                bufPrintf(out, "#define frozen%zu %s\n", j, symbol);
            } else {
                Buf *dst = out;
                if (product->constantData && g->byteCount > product->constantThreshold) {
                    dst = product->constantData;
                    if (!dst->len) bufPuts(out, "#include \"prog.ct.inc\"\n");
                }
                /* A library has no program startup hook. Its mutable globals
                 * have static storage and receive the initial value here. */
                if (writable && !state) bufPrintf(dst, "static %s g%zu = ", type, j);
                else bufPrintf(dst, "static const %s frozen%zu = ", type, j);
                const unsigned char *tail = g->packedBytes + mirPackedWidth(m, g->typeId);
                initializer(dst, m, types, g->typeId, g->packedBytes, &tail);
                bufPuts(dst, ";\n");
            }
        }
        if (!writable) bufPrintf(out, "#define g%zu frozen%zu\n", j, first);
    }
    if (!*needed) return m->runnerSlots ? "missing runner output" : NULL;
    bufPuts(out, "#include <string.h>\nstatic void build_values(void) {\n");
    if (m->runnerSlots)
        bufPuts(out, "const char *path = getenv(\"EXTC_COMPTIME_OUT\");\n"
                     "FILE *file = path ? fopen(path, \"wb\") : NULL;\n"
                     "if (!file || fwrite(\"EXTCCMP1\", 1, 8, file) != 8) exit(1);\n");
    size_t count = 0;
    for (size_t j = 0; j < m->globals.len; j++) {
        const MirGlobal *g = vecAt(&m->globals, j);
        if (!g->buildSlot) continue;
        count++;
        const char *var = arenaPrintf(m->arena, "g%zu", j);
        if (m->runnerSlots) {
            size_t n = mirPackedWidth(m, g->typeId);
            if (!n || n > UINT32_MAX || g->buildSlot - 1 > UINT32_MAX) return "invalid build-time value type";
            bufPrintf(out, "{ uint32_t header[] = {%zu, %zu}; unsigned char *b = malloc(%zu), *p = b; "
                           "if (!b) exit(1); ", g->buildSlot - 1, n, n);
            transfer(out, m, g->typeId, var, 0);
            if (mirPackedVariable(m, g->typeId)) {
                bufPrintf(out, "header[1] += bytes%zu; "
                               "if (fwrite(header, 4, 2, file)!=2 || fwrite(b, 1, %zu, file)!=%zu || "
                               "(bytes%zu && fwrite(tail%zu,1,bytes%zu,file)!=bytes%zu)) exit(1); "
                               "free(b); }\n", j, n, n, j, j, j, j);
            } else {
                bufPuts(out, "if (fwrite(header, 4, 2, file)!=2 || fwrite(b, 1, header[1], file)!=header[1]) exit(1); "
                             "free(b); }\n");
            }
        } else if (mcInstanceGlobal(g)) {
            bufPrintf(out, "%s = frozen%zu;\n", var, sameData(m, j));
        }
    }
    if (m->runnerSlots) {
        if (count != m->runnerSlots) return "incomplete build-time result list";
        bufPuts(out, "if (fclose(file)) exit(1);\n");
#ifdef __linux__
        bufPuts(out, "extc_ct_check_peak();\n");
#endif
    }
    bufPuts(out, "}\n");
    return NULL;
}

/** @brief Visit only the active byte sequences, in the same order in
 * which initializer consumes their bytes. Each site owns one flat copy. */
static void snapshotPart(Buf *out, MirModule *m, MirTypeId id, const char *expr,
                         size_t depth, const bool *tracked, const char *path, int line) {
    if (!mirPackedVariable(m, id)) return;
    const MirRecord *r = mirRecord(m, id);
    const MirType *t = mirType(m, id);
    const MirEnum *en = mirEnum(m, id);
    if (mirPackedBlob(m, id)) {
        bufPrintf(out, "{ Bytes *part = &%s.m0; if (!pass) { ", expr);
        if (tracked[mirType(m, r->fields[0].type)->element]) {
            bufPuts(out, "if (part->epoch && *part->epoch != part->stamp");
            mcEmitTrap(out, path, line, "invalidated view");
        }
        bufPuts(out, "if (part->len < 0 || (uint64_t)part->len > limit - offset");
        mcEmitTrap(out, path, line, "build-time byte sequence is too large");
        bufPuts(out, "} else { if (part->len) memcpy(copy+offset, part->data, (size_t)part->len); "
                     "*part = (Bytes){.data=copy+offset, .len=part->len}; } "
                     "offset += (uint32_t)part->len; } ");
    } else if (r) {
        for (size_t j = 0; j < r->count; ++j)
            snapshotPart(out, m, r->fields[j].type, arenaPrintf(m->arena, "%s.%s", expr, MC_MEMBER(r, j)),
                         depth+1, tracked, path, line);
    } else if (t->kind == MT_ARRAY) {
        bufPrintf(out, "for (size_t j%zu=0; j%zu<%lld; ++j%zu) { ", depth, depth, (long long)t->length, depth);
        snapshotPart(out, m, t->element, arenaPrintf(m->arena, "%s.data[j%zu]", expr, depth),
                     depth+1, tracked, path, line);
        bufPuts(out, "} ");
    } else if (en) {
        bufPrintf(out, "switch (%s.tag) { ", expr);
        for (size_t k = 0; k < en->count; ++k) {
            const MirVariant *v = &en->variants[k];
            if (!v->count) continue;
            bufPrintf(out, "case %zu: ", k);
            for (size_t j = 0; j < v->count; ++j)
                snapshotPart(out, m, v->payloadTypes[j], arenaPrintf(m->arena, "%s.data.v%zu.f%zu", expr, k, j),
                             depth+1, tracked, path, line);
            bufPuts(out, "break; ");
        }
        bufPuts(out, "default: break; } ");
    }
}

/** @brief Detach read-only bytes as soon as the host publishes a result.
 * Later jobs may write aliases of the source. No target allocation or
 * pointer relocation code is needed at startup. */
void mcSnapshotBytes(Buf *out, MirModule *m, size_t global, const char *loc,
                     const bool *tracked, const char *path, int line) {
    const MirGlobal *g = vecAt(&m->globals, global);
    bufPrintf(out, " { uint32_t limit = UINT32_MAX - %zu; uint8_t *copy = NULL; "
                   "for (int pass=0; pass<2; ++pass) { uint32_t offset = 0; ",
              mirPackedWidth(m, g->typeId));
    snapshotPart(out, m, g->typeId, loc, 0, tracked, path, line);
    bufPrintf(out, "if (!pass) { bytes%zu = offset; tail%zu = copy = extc_record(offset ? offset : 1, false, ",
              global, global);
    mirCString(out, path);
    bufPrintf(out, ", %d); } } } ", line);
}
