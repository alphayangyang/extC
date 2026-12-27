#include "emit_internal.h"

/* A structured execution group can outlive a block that registered work.
 * Every queued argument has its resolved native type. The queue itself
 * belongs to the invocation, including across a suspended domain. */

/** @brief Declare only the group state actually present in this body. */
void mcGroupLocals(Buf *out, MirBody *fn, bool frame) {
    for (size_t k = 0; k < fn->groups.len; k++) {
        const MirGroup *g = vecAt(&fn->groups, k);
        if (g->kind == MIR_GROUP_NURSERY)
            bufPrintf(out, "    Nursery group%zu = {0}; (void)group%zu;\n", g->scope, g->scope);
        if (g->kind == MIR_GROUP_DOMAIN) {
            if (frame) bufPrintf(out, "    Domain group%zu;\n", g->scope);
            else bufPrintf(out, "    Domain group%zu = {0}; (void)group%zu;\n", g->scope, g->scope);
        }
    }
}

/** @brief Build a native thread entry whose signature matches the checked
 * function, including hidden storage and indirect value arguments. */
static const char *taskAdapter(Buf *out, MirModule *m, const char **types, MirAnalyses *a,
                               const MirCallSite *site, size_t k) {
    const MirDecl *d = mirDecl(m, site->declId);
    const MirAbiLayout *abi = mirAbiLayout(a, d->id);
    if (!abi || abi->ownerHomes || abi->reuse || abi->blocked)
        return "unsupported threaded output storage";
    bool unit = mirType(m, d->returnType)->kind == MT_VOID;
    MirTypeId result = d->returnType;
    if (unit) {
        for (size_t n = 1; n < m->types.len; n++) {
            const MirRecord *r = mirRecord(m, n);
            if (r && r->role == MIR_ROLE_UNIT) { result = n; break; }
        }
    }
    if (!types[result] || !strcmp(types[result], "void")) return "invalid task result";
    bufPrintf(out, "typedef struct { Task task; %s out;", types[result]);
    for (size_t n = 0; n < d->parameterTypes.len; n++) {
        const char *type = types[((const MirTypeId *)d->parameterTypes.data)[n]];
        if (!type) return "invalid task argument";
        bufPrintf(out, " %s arg%zu;", type, n);
    }
    bufPrintf(out, " } Work%zu;\nstatic inline void work%zu(Task *raw) {\n"
                   "    Work%zu *w = (Work%zu *)raw; (void)w;\n    %sf%zu(",
              k, k, k, k, unit ? "" : "w->out = ", d->bodyId);
    if (abi->home != SIZE_MAX) bufPuts(out, "&raw->memory->owned");
    for (size_t n = 0; n < d->parameterTypes.len; n++) {
        if (n || abi->home != SIZE_MAX) bufPuts(out, ", ");
        bufPrintf(out, "%sw->arg%zu", mirAbiIndirect(abi, n) ? "&" : "", n);
    }
    bufPuts(out, ");\n}\n");
    bufPrintf(out, "EXTC_ARENA_OPTIONAL static inline void abandon%zu(Task *raw) {\n"
                   "    Work%zu *w = (Work%zu *)raw; (void)w;\n", k, k, k);
    for (size_t n = d->parameterTypes.len; n; n--) {
        MirTypeId arg = ((const MirTypeId *)d->parameterTypes.data)[n - 1];
        if (mirReceives(m, d, n - 1) && (mirValueObligations(m, arg).effective & MIR_VALUE_RELEASE))
            bufPrintf(out, "    drop_element%zu(&w->arg%zu);\n", arg, n - 1);
    }
    bufPuts(out, "}\n");
    return NULL;
}

/** @brief Materialize one FIFO per lexical use of the single-thread policy.
 * The called procedure contains its own MIR loop over resume operations. */
const char *mcEmitGroups(Buf *out, MirModule *m, const char **types, MirAnalyses *a) {
    bool domain = false;
    for (size_t k = 0; k < m->bodies.len; k++) {
        MirBody *fn = vecAt(&m->bodies, k);
        for (size_t n = 0; n < fn->groups.len; n++)
            domain |= ((MirGroup *)vecAt(&fn->groups, n))->kind == MIR_GROUP_DOMAIN;
    }
    if (domain) bufPuts(out,
        "typedef struct Job Job;\n"
        "struct Job { Job *next; void (*run)(Job *); };\n"
        "typedef struct { Job *first, *last; } Domain;\n"
        "static inline void domain_add(Domain *d, Job *j) {\n"
        "    if (d->last) d->last->next = j; else d->first = j;\n"
        "    d->last = j;\n}\n"
        "static inline void domain_wait(Domain *d, bool cancel) {\n"
        "    while (d->first) { Job *j = d->first; d->first = j->next;\n"
        "        if (!cancel) j->run(j);\n"
        "        extc_disown(j);\n    }\n"
        "    d->last = NULL;\n}\n");
    for (size_t k = 0; k < m->calls.len; k++) {
        const MirCallSite *site = vecAt(&m->calls, k);
        if (!site->group && !site->partition) continue;
        MirBody *fn = vecAt(&m->bodies, site->caller);
        if (site->partition || mirGroup(fn, site->group) == MIR_GROUP_NURSERY) {
            const char *problem = taskAdapter(out, m, types, a, site, k);
            if (problem) return problem;
            continue;
        }
        if (mirGroup(fn, site->group) != MIR_GROUP_DOMAIN) continue;
        const MirDecl *d = mirDecl(m, site->declId);
        const MirAbiLayout *abi = mirAbiLayout(a, d->id);
        if (abi->firstParam) return "invalid domain activation layout";
        const char *byRef = mirAbiIndirect(abi, 0) ? "&" : "";
        const char *value = types[*(MirTypeId *)d->parameterTypes.data];
        if (!value) return "missing domain payload type";
        bufPrintf(out, "typedef struct { Job link; %s arg; } Job%zu;\n"
                       "static inline void drive%zu(Job *j) { f%zu(%s((Job%zu *)j)->arg); }\n",
                  value, k, k, d->bodyId, byRef, k);
    }
    return NULL;
}

/** @brief Save captured arguments, or finish work before the owner's cleanup. */
bool mcGroupOperation(Buf *out, MirModule *m, const char **types, MirBody *fn, MirInst *i,
                           const MirStorage *storage, const char *path, int line) {
    const MirCallSite *call = mirCallSite(m, i);
    const char *prefix = fn->decl->resumes ? "state->" : "";
    if (i->opcode == MIR_ARENA_ENTER && mirGroup(fn, i->data.arenaId) == MIR_GROUP_NURSERY)
        bufPrintf(out, "    nursery_open(&%sgroup%zu);\n", prefix, i->data.arenaId);
    if (i->opcode == MIR_QUIESCE && mirGroup(fn, i->data.arenaId) == MIR_GROUP_NURSERY)
        bufPrintf(out, "    if (!nursery_close(&%sgroup%zu, %s)) task_abort();\n",
                  prefix, i->data.arenaId, i->data.cancel ? "true" : "false");
    if (i->opcode == MIR_AWAIT) {
        const char *type = types[i->typeId];
        bool once = mirValueObligations(m, i->typeId).effective & MIR_VALUE_RESOURCE;
        bufPrintf(out, "    %s v%zu = *(%s *)task_value(v%zu.handle, %s, ",
                  type, i->uid, type, mcInput(i, 0)->uid, once ? "true" : "false");
        mirCString(out, path);
        bufPrintf(out, ", %d); (void)v%zu;\n", line, i->uid);
        return true;
    }
    if (call && call->group && mirGroup(fn, call->group) == MIR_GROUP_NURSERY) {
        const char *dest = mcArenaOperands(m, storage->operands[i->uid]);
        bufPrintf(out, "    %s v%zu;\n    { Work%zu *w = extc_record(sizeof *w, true, ",
                  types[i->typeId], i->uid, i->callId);
        mirCString(out, path);
        bufPrintf(out, ", %d);\n", line);
        for (size_t n = 0; n < i->inputs.len; n++)
            bufPrintf(out, "      w->arg%zu = v%zu;\n", n, mcInput(i, n)->uid);
        bufPrintf(out, "      w->task.out = &w->out; w->task.run = work%zu;\n", i->callId);
        bufPrintf(out, "      w->task.abandon = abandon%zu;\n", i->callId);
        MirTypeId result = mirHandleElement(m, i->typeId, MIR_ROLE_TASK);
        if (mirValueObligations(m, result).effective & MIR_VALUE_RELEASE)
            bufPrintf(out, "      w->task.release = drop_element%zu;\n", result);
        bufPrintf(out, "      v%zu = (%s){.handle=&w->task}; (void)v%zu;\n"
                       "      task_start(&%sgroup%zu, &w->task, %s, ",
                  i->uid, types[i->typeId], i->uid, prefix, call->group, dest ? dest : "NULL");
        mirCString(out, path);
        bufPrintf(out, ", %d);\n    }\n", line);
        return true;
    }
    if (i->opcode == MIR_QUIESCE && mirGroup(fn, i->data.arenaId) == MIR_GROUP_DOMAIN) {
        bufPrintf(out, "    domain_wait(&%sgroup%zu, %s);\n", prefix, i->data.arenaId,
                  i->data.cancel ? "true" : "false");
    }
    if (!call || !call->group || mirGroup(fn, call->group) != MIR_GROUP_DOMAIN) return false;
    bufPrintf(out, "    { Job%zu *j = extc_record(sizeof *j, true, ", i->callId);
    mirCString(out, path);
    bufPrintf(out, ", %d);\n", line);
    bufPrintf(out, "      j->arg = v%zu; j->link.run = drive%zu; domain_add(&%sgroup%zu, &j->link); }\n",
              mcInput(i, 0)->uid, i->callId, prefix, call->group);
    return true;
}
