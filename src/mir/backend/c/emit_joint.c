#include "emit_internal.h"

/** @brief All offsets come from the same C representation as the mutator. Neither
 * padding, scalar bit patterns nor inactive variant arms are pointers. */
void mcJointLayouts(Buf *out, MirModule *m, const char **types, const MirReclamation *gc,
                    const MirRuntime *rt, bool state) {
    bufPuts(out, "static void j_visit(JHeap *h, size_t t, const void *value, bool pin) {\n"
                 "    const unsigned char *p = value; (void)p; (void)h; (void)pin;\n    switch (t) {\n");
    for (size_t id = 1; id < m->types.len; ++id) {
        if (!gc->jointTypes[id] || !types[id]) continue;
        const MirType *t = mirType(m, id);
        const MirRecord *r = mirRecord(m, id);
        const MirEnum *e = mirEnum(m, id);
        bufPrintf(out, "    case %zu: {\n", id);
        if (t->kind == MT_REF) bufPuts(out, "        j_edge(h, p, pin);\n");
        else if (mirIsView(t))
            bufPrintf(out, "        j_edge(h, p + offsetof(%s, data), pin);\n", types[id]);
        else if (t->kind == MT_ARRAY)
            bufPrintf(out, "        for (size_t k=0; k<%lld; ++k) j_visit(h, %zu, p + k*sizeof(%s), pin);\n",
                      (long long)t->length, t->element, types[t->element]);
        else if (e && !e->tagOnly) {
            bufPuts(out, "        uint32_t tag; memcpy(&tag, p, sizeof tag);\n        switch (tag) {\n");
            for (size_t j = 0; j < e->count; ++j) {
                const MirVariant *v = &e->variants[j];
                bool arm = false;
                for (size_t k = 0; k < v->count; ++k) {
                    if (!gc->jointTypes[v->payloadTypes[k]]) continue;
                    if (!arm) bufPrintf(out, "        case %zu:\n", j);
                    arm = true;
                    bufPrintf(out, "            j_visit(h, %zu, p + offsetof(t%zu, data.v%zu.f%zu), pin);\n",
                              v->payloadTypes[k], id, j, k);
                }
                if (arm) bufPuts(out, "            break;\n");
            }
            bufPuts(out, "        default: break;\n        }\n");
        } else if (r) {
            for (size_t k = 0; k < r->count; ++k)
                if (gc->jointTypes[r->fields[k].type])
                    bufPrintf(out, "        j_visit(h, %zu, p + offsetof(t%zu, %s), pin);\n",
                              r->fields[k].type, id, MC_MEMBER(r, k));
        }
        bufPuts(out, "        break;\n    }\n");
    }
    bufPuts(out, "    default: break;\n    }\n}\nstatic void j_globals(JHeap *h) {\n    (void)h;\n");
    for (size_t j = 0; j < m->globals.len; ++j) {
        const MirGlobal *g = vecAt(&m->globals, j);
        if (mcInstanceGlobal(g) && gc->jointTypes[g->typeId] && (state || !g->buildSlot))
            bufPrintf(out, "    %sj_visit(h, %zu, &g%zu, false);\n", state ? "if (extc_current) " : "", g->typeId, j);
    }
    if (rt->leases)
        bufPuts(out, "    for (size_t k=0; k<=1024; ++k) for (Lease *l=k==1024 ? leases->draining : leases->buckets[k]; l; l=l->next)\n"
                     "        for (size_t j=0; j<l->high; ++j) if (slot_test(l,j))\n"
                     "            j_visit(h,l->type,(const unsigned char *)l->base+j*l->width,false);\n");
    bufPuts(out, "}\n");
    if (rt->leases)
        bufPuts(out, "static void j_drop(Lease *l, void *value) {\n"
                     "    JRoot root = {value,l->type}; JFrame f = {j_stack,&root,1};\n"
                     "    j_stack = &f; l->drop(value); j_stack = f.prev;\n}\n");
}

/** @brief An address-unexposed reference parameter and an unchanged load
 * of its pointer represent the same edge. Require a separately live parameter,
 * direct storage and no intervening rebinding. Never merge equal-looking
 * pointers read through aliases or held in resumable frames. Bound the
 * backward distance to keep the per-load store check cheap in long blocks. */
static bool coveredParameter(MirModule *m, const MirReclamation *gc, MirBody *fn,
                             MirBlock *b, size_t stop, Vec *locals, MirSet live, const MirInst *v) {
    if (v->opcode != MIR_LOAD || v->place.kind != MP_LOCAL || fn->decl->resumes ||
        fn->groups.len || mirType(m, v->typeId)->kind != MT_REF || stop - v->id > 64) return false;
    for (size_t n = 0; n < fn->params.len; ++n) {
        const Local *x = vecAt(locals, n);
        if (x->indirect || x->typeId != v->typeId || strcmp(x->name, v->place.key)) continue;
        if (!mirHas(live, n) || mirHas(gc->jointPins[fn->id], n)) return false;
        for (size_t k = v->id + 1; k < stop; ++k) {
            const MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind == MP_LOCAL && i->opcode != MIR_LOAD &&
                !strcmp(i->place.key, x->name)) return false;
        }
        return true;
    }
    return false;
}

/** @brief A caller publishes only the positions live before the call. This also
 * includes arguments, but never the (still uninitialized) returned value. */
bool mcJointPush(Buf *out, MirModule *m, const MirReclamation *gc, MirBody *fn, MirBlock *b,
                 MirInst *site, Vec *locals, const OperandPlan *plan, McJointMap *map) {
    const MirBoundary *c = site->opcode == MIR_CALL ? mirForeign(m, site) : NULL;
    for (size_t k = 0; c && k < site->inputs.len; ++k) {
        MirInst *arg = mcInput(site, k);
        if (!gc->jointTypes[arg->typeId]) continue;
        if (!c->specified || k >= 64 || (((c->addresses | c->contents) >> k) & 1))
            bufPrintf(out, "    j_expose(%zu, &v%zu);\n", arg->typeId, arg->uid);
    }
    if (!gc->jointPoll[site->uid]) return false;
    MirSet live = mirJointRoots(gc, fn->id, site->uid);
    if (!live) return false;
    /* A straight-line sequence can publish the same local addresses many
     * times. Keep their descriptors in the activation after popping the
     * frame. Always refresh the SSA tail, including borrowed addresses.
     * Never carry a table across a label, suspension or an edge cleanup. */
    bool same = map && map->live;
    bool fixed = !fn->decl->resumes;
    Buf list, updates;
    bufInit(&list, m->arena);
    bufInit(&updates, m->arena);
    size_t count = 0;
    for (size_t n = 0; n < locals->len; ++n) {
        Local *x = vecAt(locals, n);
        if (!gc->jointTypes[x->typeId]) continue;
        bool used = mirHas(live, n);
        if (same && used != mirHas(map->live, n)) same = false;
        if (!used) continue;
        if (x->indirect) fixed = false;
        bufPrintf(&list, "%s{%sx%zu,%zu}", count++ ? "," : "", x->indirect ? "" : "&", n, x->typeId);
    }
    /* Keep small frames as compound literals. Only direct slots guarantee
     * that every prefix entry is the stable address of a local cell. */
    if (!fixed || count < 4) map = NULL;
    if (!map) same = false;
    for (size_t k = 0; k < site->id; ++k) {
        const MirInst *v = *(MirInst **)vecAt(&b->code, k);
        if (!mirHas(live, locals->len + v->uid) || !gc->jointTypes[v->typeId]) continue;
        if (coveredParameter(m, gc, fn, b, site->id, locals, live, v)) continue;
        if (same && count < map->capacity)
            bufPrintf(&updates, "    jr%zu[%zu] = (JRoot){%sv%zu,%zu};\n",
                      map->uid, count, plan[k].borrow ? "" : "&", v->uid, v->typeId);
        bufPrintf(&list, "%s{%sv%zu,%zu}", count++ ? "," : "", plan[k].borrow ? "" : "&", v->uid, v->typeId);
    }
    if (map) {
        if (same && count <= map->capacity) {
            if (updates.len) bufPuts(out, bufCstr(&updates));
        } else {
            bufPrintf(out, "    JRoot jr%zu[] = {%s};\n", site->uid, bufCstr(&list));
            *map = (McJointMap){live, site->uid, count};
        }
        bufPrintf(out, "    JFrame jf%zu = {j_stack,jr%zu,%zu}; j_stack = &jf%zu;\n",
                  site->uid, map->uid, count, site->uid);
    } else if (count)
        bufPrintf(out, "    JFrame jf%zu = {j_stack,(const JRoot[]){%s},%zu}; j_stack = &jf%zu;\n",
                  site->uid, bufCstr(&list), count, site->uid);
    return count != 0;
}

/** @brief Register lexical reference storage through its actual home exit. */
void mcJointWatch(Buf *out, MirModule *m, const MirReclamation *gc, const MirStorage *storage, MirInst *i) {
    const MirType *t = mirType(m, i->typeId);
    MirGcRoute route = gc->routes[i->uid];
    if (route == MIR_ROUTE_TRACE || route == MIR_ROUTE_WEAK ||
        route == MIR_ROUTE_ANCHORED || !gc->jointTypes[t->element]) return;
    const char *arena = mcArenaOperands(m, storage->operands[i->uid]);
    const char *data = t->kind == MT_REF ? "" : ".data";
    const char *n = i->inputs.len ? arenaPrintf(m->arena, "(size_t)v%zu", mcInput(i, 0)->uid) : "1";
    bufPrintf(out, "    j_watch(%s, v%zu%s, %s, sizeof(*v%zu%s), %zu, %s);\n",
              arena, i->uid, data, n, i->uid, data, t->element, route == MIR_ROUTE_REUSE ? "true" : "false");
}
