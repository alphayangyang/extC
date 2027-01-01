#include "emit_internal.h"

/** @brief Recognize operators emitted using C infix syntax. */
bool mcBinaryOp(const char *op) {
    static const char *const ops[] = {"+", "-", "*", "&", "|", "^", "<", ">", "<=", ">=", "==", "!="};
    for (size_t j = 0; j < sizeof ops / sizeof *ops; j++)
        if (!strcmp(op, ops[j])) return true;
    return false;
}

/** @brief Return the instruction supplying a numbered input. */
MirInst *mcInput(MirInst *i, size_t id) {
    return i->inputs.data[id];
}

/** @brief Encode arbitrary UTF-8 as unambiguous C string bytes. */
void mirCString(Buf *out, const char *path) {
    bufPutc(out, '"');
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (mcReadable && *p >= 32 && *p <= 126 && *p != '?' && *p != '"' && *p != '\\')
            bufPutc(out, (char)*p);
        else bufPrintf(out, "\\%03o", (unsigned)*p);
    }
    bufPutc(out, '"');
}

/** @brief A checked null guard refines loads without changing storage or mutability. */
static bool placeTypeMatches(MirModule *m, MirInst *i, MirTypeId declared, MirTypeId target) {
    if (declared == target) return true;
    const MirType *src = mirType(m, declared), *use = mirType(m, target);
    /* A loop cursor can be rebound while narrowed. The store checks
     * its RHS against the declared local type in instruction(). */
    bool refined = i->opcode == MIR_LOAD || (i->opcode == MIR_STORE && i->place.kind == MP_LOCAL);
    return refined && src && use && src->kind == MT_REF && use->kind == MT_REF &&
           src->nullable && !use->nullable && src->element == use->element &&
           src->writable == use->writable;
}

/* All three memory operations use the same lvalue. Only temporaries
 * and stable storage names appear here. Subscripts are evaluated once. */
/** @brief Resolve an addressable projection with its checked storage path. */
const char *mcLvalue(Buf *out, MirModule *m, Vec *locals, MirInst *i,
                          MirOrigins *o, const char *path, const OperandPlan *plan) {
    const MirPlace *p = &i->place;
    MirTypeId target = i->typeId;
    if (i->opcode == MIR_ADDR) target = mirType(m, target)->element;
    if (p->kind == MP_GLOBAL)
        return arenaPrintf(m->arena, "g%zu", p->globalId);
    if (p->kind == MP_LOCAL) {
        size_t slot = mcSlot(locals, i);
        if (slot == SIZE_MAX) return NULL;
        MirTypeId declared = ((Local *)vecAt(locals, slot))->typeId;
        if (!placeTypeMatches(m, i, declared, target)) return NULL;
        Local *local = vecAt(locals, slot);
        if (local->indirect && i->opcode == MIR_STORE) return NULL;
        return arenaPrintf(m->arena, local->indirect ? "(*x%zu)" : "x%zu", slot);
    }
    const MirType *base = mirType(m, p->base->typeId);
    if (!base) return NULL;
    size_t v = p->base->uid;
    bool pointer = base->kind == MT_REF;
    bool needsWrite = i->opcode == MIR_STORE ||
                      (i->opcode == MIR_ADDR && mirType(m, i->typeId)->writable);
    if (pointer && !base->writable && needsWrite) return NULL;
    if (p->kind == MP_DEREF)
        return pointer && base->element == target ? arenaPrintf(m->arena, "(*v%zu)", v) : NULL;
    if (pointer) base = mirType(m, base->element);
    if (!base) return NULL;
    const char *direct = plan[p->base->id].location;
    const char *op = pointer ? "->" : ".";
    if (p->kind == MP_FIELD) {
        if (mirIsView(base) && !strcmp(p->key, "data") && i->opcode == MIR_LOAD) {
            const MirType *result = mirType(m, target);
            if (!result || result->kind != MT_REF || result->element != base->element ||
                (result->writable && !base->writable) || mirSlotPayload(m, base->element)) return NULL;
            return arenaPrintf(m->arena, "v%zu%sdata", v, op);
        }
        /* Both Bytes and typed views store len as an addressable int64_t.
         * Borrow that exact field for ref i64 receivers, preserving identity
         * across later argument evaluation and whole-view replacement. */
        if (mirIsView(base) && !strcmp(p->key, "len")) {
            const MirType *result = mirType(m, target);
            if (needsWrite || !mirIntegerOperand(result) || result->nominal || strcmp(result->name, "i64"))
                return NULL;
            return arenaPrintf(m->arena, "v%zu%slen", v, op);
        }
        const MirType *original = mirType(m, p->base->typeId);
        MirTypeId owner = pointer ? original->element : p->base->typeId;
        const MirEnum *layout = mirEnum(m, owner);
        size_t tag = mirPayloadMember(layout, p->key);
        if (tag != SIZE_MAX && layout->variants[tag].payloadTypes[0] == target)
            return arenaPrintf(m->arena, "v%zu%sdata.v%zu.f0", v, op, tag);
        const MirRecord *r = mirRecord(m, owner);
        size_t k = mirFieldIndex(r, p->key);
        if (k != SIZE_MAX && placeTypeMatches(m, i, r->fields[k].type, target)) {
            if (mcReadable) {
                const char *member = mcReadableMember(r, k);
                return direct ? arenaPrintf(m->arena, "%s.%s", direct, member) :
                                arenaPrintf(m->arena, "v%zu%s%s", v, op, member);
            }
            return direct ? arenaPrintf(m->arena, "%s.m%zu", direct, k) :
                            arenaPrintf(m->arena, "v%zu%sm%zu", v, op, k);
        }
    }
    if (p->kind == MP_INDEX && (base->kind == MT_ARRAY || mirIsView(base)) && base->element == target) {
        if (mirIsView(base) && !base->writable && needsWrite) return NULL;
        size_t index = p->subscript->uid;
        if (plan[i->id].checked && !(plan[i->id].proven & MIR_PROVEN_BOUNDS)) {
            const char *length = base->kind == MT_ARRAY ?
                arenaPrintf(m->arena, "%lldLL", (long long)base->length) :
                arenaPrintf(m->arena, "v%zu%slen", v, op);
            bufPrintf(out, "    if ((uint64_t)v%zu >= (uint64_t)%s", index, length);
            if (m->freestanding) mcEmitTrap(out, path, mirLine(o, i->uid), "index out of range");
            else {
                bufPuts(out, ") { trap_begin(");
                mirCString(out, path);
                bufPrintf(out, ", %d); fprintf(stderr, \"index %%lld out of range (length %%lld)\", "
                          "(long long)v%zu, (long long)%s); trap_end(); }\n", mirLine(o, i->uid), index, length);
            }
        }
        if (direct) return arenaPrintf(m->arena, "%s.data[v%zu]", direct, index);
        return arenaPrintf(m->arena, "v%zu%sdata[v%zu]", v, op, index);
    }
    return NULL;
}

/** @brief Choose the standard library implementation statically. A formatted
 * view exists only inside this emission and cannot become a MIR operand. */
bool mcOutputCall(Buf *out, MirModule *m, MirInst *i, MirOutput op, bool checked, const char *path, int line) {
    MirInst *arg = i->inputs.len ? mcInput(i, i->inputs.len - 1) : NULL;
    if (op == MIR_IO_FLUSH || op == MIR_IO_FLUSH_ALL) {
        bufPuts(out, "    extc_cout_flush();\n");
        if (op == MIR_IO_FLUSH_ALL) bufPuts(out, "    fflush(NULL);\n");
        return true;
    }
    if (arg) {
        const MirType *t = mirType(m, arg->typeId);
        bool display = t && t->kind == MT_BUILTIN;
        size_t v = display ? i->uid : arg->uid;
        char prefix = display ? 'd' : 'v';
        if (display) {
            bool boolean = !strcmp(t->name, "bool");
            const char *name = boolean ? "bool" : mcFloatType(t) ? "f64" : t->name[0] == 'u' ? "u64" : "i64";
            bufPrintf(out, "    ExtcDisplay d%zu = extc_display_%s(%sv%zu);\n",
                      v, name, boolean ? "" : "fmt, ", arg->uid);
            if (checked && mcFloatType(t)) {
                bufPrintf(out, "    if ((unsigned)d%zu.len >= sizeof fmt) trap_text(", v);
                mirCString(out, path);
                bufPrintf(out, ", %d, \"scalar format error\");\n", line);
            }
        }
        if (op == MIR_IO_DIAGNOSTIC || op == MIR_IO_TRAP_PREFIX) {
            bufPrintf(out, "    if (%c%zu.len) fwrite(%c%zu.data, 1, (size_t)%c%zu.len, stderr);\n",
                      prefix, v, prefix, v, prefix, v);
        } else {
            bufPrintf(out, "    extc_cout_put(%c%zu.data, %c%zu.len);\n", prefix, v, prefix, v);
        }
        if (op == MIR_IO_BYTES)
            bufPrintf(out, "    int64_t v%zu = v%zu.len; (void)v%zu;\n", i->uid, v, i->uid);
    }
    return true;
}

/** @brief Select a precomputed term or a named instruction result. */
const char *mcOperand(MirModule *m, MirInst *i, size_t j, const char **terms) {
    MirInst *v = mcInput(i, j);
    return terms ? terms[v->id] : arenaPrintf(m->arena, "v%zu", v->uid);
}
