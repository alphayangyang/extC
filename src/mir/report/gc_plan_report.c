#include "mir_report.h"
#include "analysis_internal.h"
#include <inttypes.h>

static const char *const label[] = {
    "-", "scalar", "clear", "static", "empty",
    "slot", "stack", "global", "projection", "backing", "read-position",
    "result", "compose", "literal", "publish", "copy-range", "external-slots",
    "direct", "output", "foreign", "intrinsic", "handoff", "retire",
    "length", "dispatch", "active-tag", "weak", "predecessor",
    "missing-home", "unknown-operation", "missing-target", "missing-type"
};

typedef struct {
    FILE *out;
    size_t counts[4], allocations, origins, effects, polls;
} Report;

_Static_assert(sizeof label / sizeof *label == GP_NO_TYPE + 1, "incomplete GC rule labels");

/** @brief Render a plan rule with its proof status and increment that status's counter. */
static void rule(Report *r, const char *kind, GcRule v) {
    if (!v) return;
    static const char *const status[] = {"PROVED", "SPECIALIZED", "DYNAMIC", "UNRESOLVED"};
    size_t s = v <= GP_EMPTY ? 0 : v < GP_REPEAT ? 1 : v < GP_NO_HOME ? 2 : 3;
    ++r->counts[s];
    fprintf(r->out, " %s=%s/%s", kind, status[s], label[v]);
}

/** @brief Print bindings and temporaries with distinct identifiers on either side of the slot
 * offset. */
static void ids(FILE *out, const char *kind, MirSet set, size_t offset) {
    fprintf(out, " %s=[", kind);
    for (; set; set = set->rest) {
        if (set->id >= offset) fprintf(out, "v%zu", set->id-offset);
        else fprintf(out, "%zu", set->id);
        if (set->rest) fputc(',', out);
    }
    fputc(']', out);
}

/** @brief Record a poll site and print the slots described by its live root set. */
static void roots(Report *r, GcBodyPlan *b, MirSet set) {
    ++r->polls;
    rule(r, "frame", set || b->pinned ? GP_PUBLISH : GP_EMPTY);
    ids(r->out, "roots", set, b->bindings.len);
}

/** @brief Report the origin, effect, placement and applicable root obligations for a planned
 * instruction. */
static void instruction(Report *r, GcPlan *p, GcBodyPlan *body, MirInst *i) {
    GcInstruction *row = &p->instructions[i->uid];
    if (!(row->effect || row->origin || row->allocation || row->poll)) return;
    FILE *out = r->out;
    MirModule *m = p->analysis->moduleIR;
    fprintf(out, "  L%d v%zu T%zu", mirLine(p->analysis->origins, i->uid), i->uid, i->typeId);
    if (row->allocation) {
        ++r->allocations;
        rule(r, "alloc", row->allocation);
        const MirType *t = mirType(m, i->typeId);
        fprintf(out, " layout=T%zu mode=%s", t ? t->element : 0, i->data.reuse ? "reuse" :
                i->data.upgrade ? "upgrade" : i->data.payload ? "payload" : "zero");
        if (i->data.payload) fprintf(out, " family=T%zu", i->data.payload);
        if (i->inputs.len && !i->data.upgrade) {
            MirInst *n = *(MirInst **)vecAt(&i->inputs, 0);
            if (n->opcode == MIR_INT) fprintf(out, " count=%lld", (long long)n->data.integer);
            else fprintf(out, " count=v%zu", n->uid);
        }
        if (row->allocation != GP_NO_HOME)
            fprintf(out, " home=S%zu/owner%zu", row->home.scope, row->home.ownerSlot);
    }
    if (row->origin) {
        ++r->origins;
        rule(r, "origin", row->origin);
        if (row->base) fprintf(out, " base=v%zu", row->base->uid);
        if (row->sources) {
            ids(out, row->sources->exact ? "exact" : row->sources->opaque ? "partial" : "may",
                row->sources->sources, SIZE_MAX);
            if (row->sources->gaps) fprintf(out, " provenance-gaps=%x", row->sources->gaps);
        }
    }
    if (row->effect) {
        ++r->effects;
        rule(r, "effect", row->effect);
        if (i->opcode == MIR_UNKNOWN) fprintf(out, " reason=%s", i->name ? i->name : "-");
        if (i->opcode == MIR_SYNC) fprintf(out, " sync=%s", mirSyncName(i->data.sync));
        if (i->value) fprintf(out, " from=v%zu", i->value->uid);
    }
    if (i->place.kind == MP_LOCAL || i->place.kind == MP_FIELD) fprintf(out, " place=%s", i->place.key);
    if (i->place.kind == MP_GLOBAL) fprintf(out, " global=%zu", i->place.globalId);
    if (i->place.base) fprintf(out, " owner=v%zu", i->place.base->uid);
    if (i->place.subscript) fprintf(out, " index=v%zu", i->place.subscript->uid);
    if (row->call) {
        const MirCallContract *c = row->call;
        const MirBoundary *b = c->site->slot ? c->site->slot : c->declaration ? c->declaration->boundary : NULL;
        fprintf(out, " C%zu target=%s operations=%x external=%x gaps=%x", i->callId,
                c->declaration ? c->declaration->name : "-", c->operations, c->external, c->gaps);
        if (b && b->specified) fprintf(out, " addr=%" PRIx64 " cont=%" PRIx64, b->addresses, b->contents);
        else if (c->site->nonRetainingLeaves) fputs(" retain=none/closed-leaves", out);
        else if (c->target == MIR_TARGET_FOREIGN) fputs(" retain=exposed-closure", out);
        for (size_t k = 0; k < c->count; k++)
            fprintf(out, " arg%zu=v%zu/access%x", k, (*(MirInst **)vecAt(&i->inputs,k))->uid,
                    c->args[k].passing.observed);
        if (!body->storage->blocked) {
            MirArenaOperands o = body->storage->operands[i->uid];
            for (size_t k = 0; k < o.count; k++)
                fprintf(out, " arena%zu=S%zu/owner%zu", k, o.args[k].scope, o.args[k].ownerSlot);
        }
    }
    if (body->validity->epoch && body->validity->epoch[i->uid]) fputs(" epoch", out);
    if (body->validity->guard && body->validity->guard[i->uid]) fputs(" validity-guard", out);
    if (row->poll) roots(r, body, row->roots);
    fputc('\n', out);
}

/** @brief Validate lifetimes and construct the report using a separate model of GC boundaries. */
bool mirPrintGcPlan(FILE *out, MirAnalyses *a, const char *incomplete) {
    const char *lifetime = mirBorrowError(a);
    if (lifetime) {
        fprintf(stderr, "--dump-mir-gc-plan: %s\n", lifetime);
        return false;
    }
    /* Keep placement assumptions local to this report and its verifier. */
    MirModule model = *a->moduleIR;
    model.modelGcBoundaries = true;
    a = mirAnalyses(&model, a->origins);
    GcPlan *p = mirGcPlan(a);
    if (!mirVerifyGcPlan(a, p)) {
        fputs("invalid MIR GC plan\n", stderr);
        return false;
    }
    Report r = {.out = out};
    MirModule *m = a->moduleIR;
    fprintf(out, "mir-gc-plan revision=%zu verified=1\n", p->revision);
    if (incomplete) {
        rule(&r, "protocol", GP_UNKNOWN);
        fprintf(out, " %s\n", incomplete);
    }
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirType *t = mirType(m,id);
        const MirRecord *record = mirRecord(m,id);
        const MirEnum *en = mirEnum(m,id);
        fprintf(out, "type T%zu %s", id, t->name ? t->name : "-");
        rule(&r, "trace", p->layouts[id]);
        if (t->element) fprintf(out, " element=T%zu", t->element);
        if (t->kind == MT_ARRAY) fprintf(out, " repeat=%lld", (long long)t->length);
        for (size_t n = 0; record && n < record->count; ++n)
            if (gcRootType(p,record->fields[n].type))
                fprintf(out, " field%zu=T%zu", n, record->fields[n].type);
        for (size_t n = 0; en && n < en->count; ++n) {
            const MirVariant *v = &en->variants[n];
            for (size_t q = 0; q < v->count; ++q)
                if (gcRootType(p,v->payloadTypes[q]))
                    fprintf(out, " tag%zu.%zu=T%zu", n, q, v->payloadTypes[q]);
        }
        fputc('\n',out);
    }
    for (size_t g = 0; g < m->globals.len; ++g) {
        const MirGlobal *v = vecAt(&m->globals, g);
        fprintf(out, "global %zu T%zu %s", g, v->typeId, v->name);
        rule(&r, "root", p->globals[g]);
        fputc('\n', out);
    }
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        GcBodyPlan *body = &p->bodies[j];
        fprintf(out, "fn %zu %s", j, fn->decl->name);
        if (body->storage->blocked) {
            rule(&r, "storage", GP_NO_HOME);
            fprintf(out, " reason=%s", body->storage->blocked);
        }
        ids(out, "guarded", body->pinned, SIZE_MAX);
        if (body->suspension) ids(out, "saved", body->suspension->saved, SIZE_MAX);
        fputc('\n', out);
        const MirFacts *facts = mirFacts(a, j);
        if (!facts->limit) for (size_t n = 0; n < facts->siteCount; ++n) {
            const MirSite *site = facts->sites + n;
            fprintf(out, " source %zu", n);
            if (n < fn->params.len) fprintf(out, " param=%zu", n);
            else if (mirHas(facts->projectionSites, n))
                fprintf(out, " projection=%zu.%s", facts->projections[n].parent, facts->projections[n].field);
            else if (site->uid != SIZE_MAX) fprintf(out, " v%zu", site->uid);
            if (mirHas(facts->program, n)) fputs(" program", out);
            fputc('\n', out);
        }
        const char *blocked[] = {body->execution->blocked, body->validity->blocked};
        for (size_t n = 0; n < 2; ++n) if (blocked[n]) {
            rule(&r, n ? "validity" : "execution", GP_UNKNOWN);
            fprintf(out, " reason=%s\n",blocked[n]);
        }
        for (size_t n = 0; n < body->execution->edgeCount; ++n) {
            const MirProcessEdge *edge = body->execution->edges + n;
            fprintf(out, " bb%zu process=%d group=%zu", edge->block->id, edge->kind, edge->group);
            if (edge->instruction) fprintf(out, " v%zu", edge->instruction->uid);
            rule(&r, "transfer", GP_HANDOFF);
            fputc('\n',out);
        }
        for (size_t n = 0; n < body->transfers->count; ++n) {
            const MirTransfer *t = body->transfers->items + n;
            if (!t->gap && !gcRootType(p,t->to) && !gcRootType(p,t->from)) continue;
            fprintf(out," L%d bb%zu.%zu %s mode=%d old=%d", t->line, t->block, t->instruction,
                    mirUseName(t->kind), t->mode, t->old);
            rule(&r, "transfer", t->gap ? GP_UNKNOWN : GP_HANDOFF);
            if (t->gap) fprintf(out," reason=%s",t->gap);
            fputc('\n',out);
        }
        for (size_t n = 0; n < body->bindings.len; ++n) {
            MirField *field = vecAt(&body->bindings,n);
            if (gcRootType(p, field->type)) fprintf(out, " binding %zu T%zu %s\n", n, field->type, field->name);
        }
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < b->code.len; ++n)
                instruction(&r, p, body, *(MirInst **)vecAt(&b->code, n));
            fprintf(out, " bb%zu term=%d", b->id, (int)b->term);
            roots(&r, body, body->blocks[b->id].exit);
            fputc('\n', out);
        }
    }
    fprintf(out, "summary allocations=%zu origins=%zu effects=%zu points=%zu PROVED=%zu "
            "SPECIALIZED=%zu DYNAMIC=%zu UNRESOLVED=%zu\n", r.allocations, r.origins,
            r.effects, r.polls, r.counts[0], r.counts[1], r.counts[2], r.counts[3]);
    return !ferror(out);
}
