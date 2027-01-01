#include "emit_internal.h"

/** @brief Recognize division and remainder operations. */
bool mcDivision(const char *op) {
    return !strcmp(op, "/") || !strcmp(op, "%");
}

/** @brief Recognize bit shifts requiring a checked count. */
bool mcShift(const char *op) {
    return !strcmp(op, "<<") || !strcmp(op, ">>");
}

/** @brief Emit a fatal diagnostic with its source path and line. */
void mcEmitTrap(Buf *out, const char *path, int line, const char *message) {
    bufPuts(out, ") trap_text(");
    mirCString(out, path);
    bufPrintf(out, ", %d, \"%s\");\n", line, message);
}

/** @brief Cleanup is total. Retire only the intersection of the requested
 * range and the view, including for a negative or oversized endpoint. */
static const char *limitIndex(MirModule *m, MirInst *v) {
    const Integer *t = mcIntegerType(mirType(m, v->typeId));
    return t && t->isSigned ? arenaPrintf(m->arena, "(v%zu < 0 ? 0 : (uint64_t)v%zu)", v->uid, v->uid) :
                              arenaPrintf(m->arena, "(uint64_t)v%zu", v->uid);
}

/** @brief Lower both representations of an occupied slot. The Arena links
 * option payloads. A storage provider supplies activity bits for raw cells. */
static bool elementOperation(Buf *out, MirModule *m, const char *t, MirTypeId item, MirInst *i,
                             Primitive op, const MirValidity *access, bool checked, const char *path, int line, bool pins, bool trace) {
    bool slots = mirSlotPayload(m, item) != 0;
    bool managed = mirManagedElement(m, item) && access->external;
    if (!slots && mirManagedElement(m, item) && !managed) return false;
    size_t x = mcInput(i, 0)->uid, y = mcInput(i, 1)->uid, r = i->uid;
    if (op == PRIM_DROP) {
        const char *lo = limitIndex(m, mcInput(i, 1)), *hi = limitIndex(m, mcInput(i, 2));
        if (pins)
            bufPrintf(out, "    { uint64_t lo = %s, hi = %s; if (hi > (uint64_t)v%zu.len) hi = (uint64_t)v%zu.len;\n"
                           "      if (lo < hi) extc_rc_pinDropRange(v%zu.data + lo, v%zu.data + hi); }\n",
                      lo, hi, x, x, x, x);
        if (managed || trace)
            bufPrintf(out, "    %s(v%zu.slots, v%zu.data, %s, %s, (uint64_t)v%zu.len);\n",
                      trace ? "j_slots_clear" : "slot_clear", x, x, lo, hi, x);
        if (slots) {
            bufPrintf(out, "    if (v%zu.owner) { uint64_t end = %s; if (end > (uint64_t)v%zu.len) end = (uint64_t)v%zu.len;\n",
                      x, hi, x, x);
            bufPrintf(out, "      while (end > %s) { --end; if (v%zu.active[end]) { Live *s = &v%zu.cells[end].link;\n"
                           "          v%zu.active[end] = 0; unlink_live(s); s->run(s); } } }\n", lo, x, x, x);
        }
        return true;
    }
    if (checked) {
        bufPrintf(out, "    if ((uint64_t)v%zu >= (uint64_t)v%zu.len", y, x);
        mcEmitTrap(out, path, line, "element index out of range");
    }
    const char *loc = arenaPrintf(m->arena, "v%zu.data[v%zu]", x, y);
    const char *active = arenaPrintf(m->arena, "v%zu.active[v%zu]", x, y);
    const char *cell = arenaPrintf(m->arena, "v%zu.cells[v%zu]", x, y);
    if (op == PRIM_TAKE) {
        if (trace)
            bufPrintf(out, "    j_slots_clear(v%zu.slots, &%s, 0, 1, 1);\n", x, loc);
        if (managed) {
            if (slots) bufPrintf(out, "    if (!v%zu.owner) {\n", x);
            if (checked) {
                bufPrintf(out, "    if (!slot_live(v%zu.slots, &%s)", x, loc);
                mcEmitTrap(out, path, line, "unoccupied element");
            }
            bufPrintf(out, "    slot_end(v%zu.slots, slot_index(v%zu.slots, &%s), false);\n", x, x, loc);
            if (slots) bufPuts(out, "    }\n");
        }
        if (slots)
            bufPrintf(out, "    %s v%zu = !v%zu.owner || %s ? %s : (%s){0}; (void)v%zu;\n"
                           "    if (v%zu.owner && %s) { unlink_live(&%s.link); %s = 0; }\n",
                      t, r, x, active, loc, t, r, x, active, cell, active);
        else bufPrintf(out, "    %s v%zu = %s; (void)v%zu;\n", t, r, loc, r);
        if (pins) bufPrintf(out, "    gc_pin(&%s, NULL); %s = NULL;\n", loc, loc);
        return true;
    }
    size_t z = mcInput(i, 2)->uid;
    if (trace)
        bufPrintf(out, "    j_slots_set(v%zu.slots, &%s, 1);\n", x, loc);
    if (managed) {
        if (slots) bufPrintf(out, "    if (!v%zu.owner) {\n", x);
        if (checked) {
            bufPrintf(out, "    if (!v%zu.slots || slot_live(v%zu.slots, &%s)", x, x, loc);
            mcEmitTrap(out, path, line, "occupied element");
        }
        bufPrintf(out, "    slot_activate(v%zu.slots, &%s);\n", x, loc);
        if (slots) bufPuts(out, "    }\n");
    }
    if (slots) {
        if (checked) {
            bufPrintf(out, "    if (v%zu.owner && %s", x, active);
            mcEmitTrap(out, path, line, "occupied element");
        }
        bufPrintf(out, "    if (v%zu.owner && v%zu.tag) { %s = 1; %s.value = &%s;"
                       " link_live(&v%zu.owner->live, &%s.link, retire%zu); }\n", x, z, active, cell, loc, x, cell, item);
    }
    if (pins) bufPrintf(out, "    gc_pin(&%s, (void *)v%zu);\n", loc, z);
    bufPrintf(out, "    %s = v%zu;\n", loc, z);
    bufPrintf(out, "    bool v%zu = true; (void)v%zu;\n", r, r);
    return true;
}

/* Check before exposing a value or a pointer, and before the first
 * destination mutation of a bulk copy. Partial initialization is allowed
 * only through an address consumed by one direct field store. */
/** @brief Generate the required checks for an element access. */
void mcCheckElement(Buf *out, MirModule *m, MirTypeId item, const char *loc,
                         const char *path, int line) {
    const MirRecord *r = mirRecord(m, item);
    if (!r) bufPrintf(out, "    if (!(%s)", loc);
    else {
        bufPuts(out, "    if (");
        bool first = true;
        for (size_t k = 0; k < r->count; ++k) {
            const MirType *t = mirType(m, r->fields[k].type);
            if (t->kind != MT_REF || t->nullable) continue;
            bufPrintf(out, "%s!(%s).%s", first ? "" : " || ", loc, MC_MEMBER(r, k));
            first = false;
        }
    }
    mcEmitTrap(out, path, line, "uninitialized array element");
}

/** @brief Lower validated storage operations after evaluating their operands once. */
bool mcMemoryOperation(Buf *out, MirModule *m, const char **types, MirInst *i, Primitive op,
                            const MirReclamation *gc, const MirValidity *access, bool checked, const char *path, int line) {
    const MirDecl *d = mirDecl(m, mirCallSite(m, i)->declId);
    const MirInstance *inst = mirInstance(m, d->id);
    MirTypeId item = op == PRIM_BYTE_VIEW ? mirType(m, i->typeId)->element :
                     *(MirTypeId *)inst->arguments.data;
    const char *t = types[item];
    if (!t) return false;
    size_t r = i->uid;
    bool trace = gc->jointSlots && gc->jointSlots[item];
    if (access->required[item] && op != PRIM_SIZE && op != PRIM_COPY) return false;
    if (op == PRIM_SIZE) {
        bufPrintf(out, "    int64_t v%zu = (int64_t)sizeof(%s); (void)v%zu;\n", r, t, r);
        return true;
    }
    if (op >= PRIM_WEAK_ADDR && op <= PRIM_WEAK_GEN) {
        bufPrintf(out, "    int64_t v%zu = (int64_t)weak_word(v%zu, %zu, %u, ", r, mcInput(i, 0)->uid,
                  item, (unsigned)(op - PRIM_WEAK_ADDR));
        mirCString(out, path);
        bufPrintf(out, ", %d); (void)v%zu;\n", line, r);
        return true;
    }
    size_t x = mcInput(i, 0)->uid, y = mcInput(i, 1)->uid;
    if (op == PRIM_VIEW || op == PRIM_BYTE_VIEW) {
        bool bounded = mirType(m, mcInput(i, 0)->typeId)->kind == MT_BYTES;
        const char *p = arenaPrintf(m->arena, "v%zu%s", x, bounded ? ".data" : "");
        if (checked) {
            bufPrintf(out, "    if ((uint64_t)v%zu > INT64_MAX || (uint64_t)v%zu > SIZE_MAX / sizeof(%s)"
                           " || (v%zu && (!%s || (uintptr_t)%s %% _Alignof(%s)))",
                      y, y, t, y, p, p, t);
            if (bounded)
                bufPrintf(out, " || (uint64_t)v%zu > (uint64_t)v%zu.len / sizeof(%s)", y, x, t);
            mcEmitTrap(out, path, line, "invalid typed view");
        }
        bufPrintf(out, "    %s v%zu = {.data = (%s *)(uintptr_t)%s, .len = (int64_t)v%zu}; (void)v%zu;\n",
                  types[i->typeId], r, t, p, y, r);
        if (mirManagedElement(m, item) || trace) {
            if (!access->external || !bounded) return false;
            const char *drop = mirSlotPayload(m, item) ? arenaPrintf(m->arena, "drop_choice%zu", item) :
                               mirValueObligations(m, item).effective & MIR_VALUE_RELEASE ?
                               arenaPrintf(m->arena, "drop_element%zu", item) : "NULL";
            bufPrintf(out, "    v%zu.slots = lease_slots(v%zu.data, (size_t)v%zu.len, sizeof(%s), %zu, %s);\n",
                      r, r, r, t, item, drop);
            /* Plain typed views may also point into ordinary non-lease
             * storage. They keep their existing initialization semantics. */
            if (checked && !trace) {
                bufPrintf(out, "    if (!v%zu.slots && v%zu.len", r, r);
                mcEmitTrap(out, path, line, "resource view requires independent typed storage");
            }
        }
        if (access->tracked[item]) {
            if (access->external)
                bufPrintf(out, "    v%zu.epoch = lease_epoch(%s, %s);\n", r, p,
                          op == PRIM_VIEW ? "true" : "false");
            if (bounded && access->tracked[mirType(m, mcInput(i, 0)->typeId)->element])
                bufPrintf(out, "    if (!v%zu.epoch) v%zu.epoch = v%zu.epoch;\n", r, r, x);
            bufPrintf(out, "    if (v%zu.epoch) v%zu.stamp = *v%zu.epoch;\n", r, r, r);
        }
        return true;
    }
    if (op == PRIM_PUT && gc->jointTypes && gc->jointTypes[item])
        bufPrintf(out, "    j_write(%zu, &v%zu);\n", item, mcInput(i, 2)->uid);
    if (op == PRIM_DROP || op == PRIM_TAKE || op == PRIM_PUT)
        return elementOperation(out, m, t, item, i, op, access, checked, path, line, gc->externalOption != 0, trace);
    if (op == PRIM_COPY) {
        if (mirValueObligations(m, item).effective & MIR_VALUE_RESOURCE) return false;
        size_t n = mcInput(i, 2)->uid;
        if (checked) {
            bufPrintf(out, "    if ((uint64_t)v%zu > (uint64_t)v%zu.len || (uint64_t)v%zu > (uint64_t)v%zu.len"
                           " || (uint64_t)v%zu > SIZE_MAX / sizeof(%s)", n, x, n, y, n, t);
            mcEmitTrap(out, path, line, "copyInto: the count is beyond a slice length");
            bufPrintf(out, "    if (v%zu && (!v%zu.data || !v%zu.data)", n, x, y);
            mcEmitTrap(out, path, line, "the view has no storage");
            if (access->required[item]) {
                bufPrintf(out, "    for (size_t j = 0; j < (size_t)v%zu; ++j)\n", n);
                mcCheckElement(out, m, item, arenaPrintf(m->arena, "v%zu.data[j]", y), path, line);
            }
        }
        if (trace) bufPrintf(out, "    j_slots_set(v%zu.slots, v%zu.data, (size_t)v%zu);\n", x, x, n);
        if (access->external && mirManagedElement(m, item)) {
            if (checked) {
                /* Check the whole input before changing even the first bit:
                 * the ranges can overlap and include a dormant reference. */
                bufPrintf(out, "    if (v%zu.slots) for (size_t k=0; k<(size_t)v%zu; k++)"
                               " if (!slot_live(v%zu.slots, v%zu.data+k)", y, n, y, y);
                mcEmitTrap(out, path, line, "unoccupied element");
            }
            bufPrintf(out, "    if (v%zu.slots) for (size_t k=0; k<(size_t)v%zu; k++)"
                           " slot_activate(v%zu.slots, v%zu.data+k);\n", x, n, x, x);
        }
        if (gc->jointTypes && gc->jointTypes[item])
            bufPrintf(out, "    if (!j_busy(j_heap()) && j_heap()->marking) for (size_t k=0; k<(size_t)v%zu; ++k)"
                           " j_write(%zu, v%zu.data + k);\n", n, item, y);
        if (gc->ops && gc->ops[i->uid] == MIR_GC_COPY)
            mcCopyBarriers(out, &gc->layouts[item], x, y, n);
        bufPrintf(out, "    int64_t v%zu = (int64_t)v%zu; if (v%zu) memmove(v%zu.data, v%zu.data,"
                       " (size_t)v%zu * sizeof(%s));\n", r, n, r, x, y, r, t);
        return true;
    }
    return false;
}

/** @brief Check integer and conversion operands before computing a value. */
bool mcArithmeticChecks(Buf *out, MirModule *m, MirInst *i, MirOrigins *o, const char *path, MirCheckProof proven) {
    if (i->opcode == MIR_CAST && i->data.checkedCast && !(proven & MIR_PROVEN_CAST)) {
        const Integer *dst = mcIntegerType(mirType(m, i->typeId));
        const MirType *src = mirType(m, mcInput(i, 0)->typeId);
        size_t v = mcInput(i, 0)->uid;
        if (dst && mcFloatType(src)) {
            /* The largest 64-bit integers round up to powers of two in double.
             * Reject those endpoints, infinities and NaNs before the C cast. */
            bufPrintf(out, "    if (!((double)v%zu >= ", v);
            if (dst->isSigned) bufPrintf(out, "(double)INT%d_MIN", dst->bits);
            else bufPuts(out, "0.0");
            bufPrintf(out, " && (double)v%zu ", v);
            if (dst->bits == 64) bufPrintf(out, "< 0x1p%d)", dst->isSigned ? 63 : 64);
            else bufPrintf(out, "<= (double)%sINT%d_MAX)", dst->isSigned ? "" : "U", dst->bits);
            mcEmitTrap(out, path, mirLine(o, i->uid), "float does not fit in the target integer type");
            return true;
        }
        if (!dst || !mcIntegerType(src)) return false;
        /* Narrowing tests use the target signedness and its 64-bit carrier. */
        if (dst->bits == 64) return true;
        if (dst->isSigned)
            bufPrintf(out, "    if ((int64_t)v%zu < INT%d_MIN || (int64_t)v%zu > INT%d_MAX",
                      v, dst->bits, v, dst->bits);
        else
            bufPrintf(out, "    if ((uint64_t)v%zu > UINT%d_MAX", v, dst->bits);
        mcEmitTrap(out, path, mirLine(o, i->uid), "value does not fit in the target type");
    }
    if (i->opcode != MIR_BINARY || (!mcDivision(i->name) && !mcShift(i->name))) return true;
    MirInst *x = mcInput(i, 0), *y = mcInput(i, 1);
    const Integer *lhs = mcIntegerType(mirType(m, x->typeId));
    if (mcFloatType(mirType(m, i->typeId))) return !strcmp(i->name, "/");
    if (!lhs || !mcIntegerType(mirType(m, y->typeId))) return false;
    if (i->data.uncheckedBinary) return true;
    int line = mirLine(o, i->uid);
    if (mcShift(i->name)) {
        if (proven & MIR_PROVEN_SHIFT) return true;
        bufPrintf(out, "    if ((uint64_t)v%zu >= %d", y->uid, lhs->bits);
        mcEmitTrap(out, path, line, "shift count out of range");
    } else {
        if (!(proven & MIR_PROVEN_NONZERO)) {
            bufPrintf(out, "    if (v%zu == 0", y->uid);
            mcEmitTrap(out, path, line, "division by zero");
        }
        if (lhs->isSigned && lhs->bits == 64 && !(proven & MIR_PROVEN_DIV_FITS)) {
            bufPrintf(out, "    if (v%zu == INT64_MIN && (int64_t)v%zu == -1", x->uid, y->uid);
            mcEmitTrap(out, path, line, "integer overflow in division");
        }
    }
    return true;
}
