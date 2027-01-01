#include "analysis_internal.h"
#include <string.h>

/** @brief Certify at most one issue per physical activation.
 *
 * Follow both successors, cutting only an actual exit of this precise
 * lexical home. Caller-owned homes can survive an arbitrary number of
 * invocations, even when the allocating function has no loops.
 */
static bool oncePerHome(MirBody *fn, const MirStorage *s, const MirInst *site,
                        MirBlock *start, MirArenaArg home, bool *seen, MirBlock **todo) {
    if (!home.scope || home.ownerSlot || s->scopes[home.scope] != MIR_STORAGE_LOCAL) return false;
    memset(seen, 0, fn->blocks.len * sizeof *seen);
    size_t count = 0;
    MirBlock *b = start;
    for (;;) {
        bool exit = false;
        for (size_t n = b == start ? site->id + 1 : 0; n < b->code.len; ++n) {
            MirInst *i = *(MirInst **)vecAt(&b->code, n);
            if (mirScopeExit(i) && i->data.arenaId == home.scope) {
                exit = true;
                break;
            }
        }
        if (!exit) {
            MirBlock *edges[] = { b->yes, b->no };
            for (size_t n = 0; n < 2; ++n) {
                MirBlock *to = edges[n];
                if (to == start) return false;
                if (!to || seen[to->id]) continue;
                seen[to->id] = true;
                todo[count++] = to;
            }
        }
        if (!count) return true;
        b = todo[--count];
    }
}

/* A batch needs no per-object metadata if its entire storage is reachable
 * together during construction and this construction cannot repeat in the
 * same physical home. Only immutable self-links can leave these builders,
 * so a batch can never acquire an outgoing edge into the traced heap. */

/** @brief Fetch an instruction at a verified block-local index. */
static MirInst *at(MirBlock *b, size_t k) {
    return *(MirInst **)vecAt(&b->code, k);
}

/** @brief Require a direct read from the given resolved local binding. */
static bool reads(const MirInst *i, const char *name) {
    return i && i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL && !strcmp(i->place.key, name);
}

/** @brief Recognize instructions which cannot publish or replace a node. */
static bool valueOp(const MirInst *i) {
    switch (i->opcode) {
    case MIR_SCOPE_EVENT: return !mirScopeDrain(i);
    case MIR_INT: case MIR_FLOAT:
    case MIR_BOOL: case MIR_BINARY: case MIR_UNARY:
        return true;
    case MIR_LOAD:
        return i->place.kind == MP_LOCAL;
    default:
        return false;
    }
}

/** @brief All roots of a recursive construction are issued once in
 * their respective caller homes. No indirect, deferred or task entry. */
static bool rootsOnce(MirAnalyses *a, MirBody *builder) {
    MirModule *m = a->moduleIR;
    bool found = false;
    for (size_t j = 0; j < m->calls.len; ++j) {
        const MirCallSite *c = vecAt(&m->calls, j);
        if (c->declId != builder->decl->id) continue;
        if (c->kind != MIR_CALL_DIRECT || c->group || c->deferScope || c->partition) return false;
        if (c->caller == builder->id) continue;
        MirBody *fn = vecAt(&m->bodies, c->caller);
        const MirStorage *s = mirStorage(a, fn->id);
        if (s->blocked || fn->decl->resumes || mirInlineAdvice(a, fn->id)->recursive) return false;
        MirArenaOperands row = s->operands[c->uid];
        if (row.count != 1) return false;
        bool once = false;
        for (size_t k = 0; k < fn->blocks.len && !once; ++k) {
            MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < b->code.len; ++n) {
                MirInst *i = at(b, n);
                if (i->uid != c->uid) continue;
                bool *seen = arenaAlloc(m->arena, fn->blocks.len * sizeof *seen);
                MirBlock **todo = arenaAlloc(m->arena, fn->blocks.len * sizeof *todo);
                once = oncePerHome(fn, s, i, b, row.args[0], seen, todo);
                break;
            }
        }
        if (!once) return false;
        found = true;
    }
    return found;
}

/** @brief Induct over direct recursive calls. The fresh parent is
 * returned on every normal exit. Each child is attached immediately
 * and no field can receive a second child, even on another path. */
static bool tree(MirAnalyses *a, MirBody *fn, const MirStorage *s, MirInst *site,
                 const MirRecord *r, const char *fresh) {
    MirModule *m = a->moduleIR;
    const MirDecl *d = fn->decl;
    const MirType *result = mirType(m, d->returnType);
    const MirInlineAdvice *graph = mirInlineAdvice(a, fn->id);
    if (result->kind != MT_REF || result->writable || result->element != mirType(m, site->typeId)->element ||
        !graph->recursive || graph->hasLoop || d->addressed || d->boundary || d->command || d->resourceHook ||
        d->closure || d->abi != MIR_ABI_NATIVE || d->dispatch) return false;
    for (size_t j = 0; j < fn->params.len; ++j)
        if (mirType(m, ((MirParam *)vecAt(&fn->params, j))->typeId)->kind != MT_BUILTIN) return false;
    bool *written = arenaAllocZero(m->arena, r->count * sizeof *written);
    bool returned = false;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (mirFinalReturn(b)) {
            if (!reads(b->value, fresh)) return false;
            returned = true;
        }
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            if (i == site || valueOp(i)) continue;
            if (i->opcode == MIR_CALL) {
                if (mirCallee(m, i) != fn->id || k + 1 >= b->code.len) return false;
                MirArenaOperands row = s->operands[i->uid];
                if (row.count != 1 || row.args[0].ownerSlot || row.args[0].scope) return false;
                MirInst *link = at(b, ++k);
                if (link->opcode != MIR_STORE || link->place.kind != MP_FIELD ||
                    link->value != i || !reads(link->place.base, fresh)) return false;
                size_t field = mirFieldIndex(r, link->place.key);
                if (field >= r->count || written[field]) return false;
                written[field] = true;
                continue;
            }
            if (i->opcode != MIR_STORE) return false;
            if (i->place.kind == MP_LOCAL && i->value == site) continue;
            if (i->place.kind != MP_FIELD || !reads(i->place.base, fresh) ||
                mirType(m, i->typeId)->kind != MT_BUILTIN) return false;
        }
    }
    return returned && rootsOnce(a, fn);
}

/** @brief A straight-line push of a fresh node onto a read-only head.
 * The null initializer executes once per home. Between two issues the
 * head cannot be reset, aliased by address, or published as writable. */
static bool chain(MirModule *m, MirBody *fn, const MirStorage *s, MirBlock *body,
                  MirArenaArg home, const char *fresh, bool *seen, MirBlock **todo) {
    if (s->scopes[home.scope] != MIR_STORAGE_LOCAL || body->scope == home.scope ||
        body->term != MIR_JUMP) return false;
    const char *head = NULL;
    bool installed = false;
    for (size_t k = 2; k < body->code.len; ++k) {
        MirInst *i = at(body, k);
        if (mirScopeExit(i) && !installed) return false;
        if (valueOp(i)) continue;
        if (i->opcode != MIR_STORE) return false;
        if (i->place.kind == MP_FIELD && reads(i->place.base, fresh)) {
            if (mirType(m, i->typeId)->kind == MT_BUILTIN) continue;
            const MirInst *old = i->value;
            if (head || old->opcode != MIR_LOAD || old->place.kind != MP_LOCAL ||
                old->typeId != i->typeId) return false;
            head = old->place.key;
        } else if (i->place.kind == MP_LOCAL && mirType(m, i->typeId)->kind == MT_BUILTIN) {
            continue;
        } else if (i->place.kind == MP_LOCAL && head && !installed && !i->declaration && !i->data.join &&
                   !strcmp(i->place.key, head) && reads(i->value, fresh)) installed = true;
        else return false;
    }
    if (!installed) return false;
    bool initialized = false;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        if (b == body) continue;
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = at(b, k);
            if (i->place.kind != MP_LOCAL) continue;
            if (!strcmp(i->place.key, fresh)) return false;
            if (strcmp(i->place.key, head) || i->opcode == MIR_LOAD) continue;
            if (initialized || i->opcode != MIR_STORE || !i->declaration || i->data.join ||
                i->value->opcode != MIR_NULL || !oncePerHome(fn, s, i, b, home, seen, todo)) return false;
            initialized = true;
        }
    }
    return initialized;
}

/** @brief Choose lexical release only with a proof of one issue or an anchored batch. */
MirGcRoute mirBatchRoute(MirAnalyses *a, MirBody *fn, const MirStorage *s, MirInst *site,
                         MirBlock *start, MirArenaArg home, bool *seen, MirBlock **todo) {
    if (oncePerHome(fn, s, site, start, home, seen, todo)) return MIR_ROUTE_SCOPE;
    if (home.ownerSlot || site->id || site->inputs.len || site->data.payload || start->code.len < 2 ||
        fn->groups.len || fn->decl->unchecked || fn->decl->resumes || fn->decl->yieldType) return MIR_ROUTE_NONE;
    MirModule *m = a->moduleIR;
    const MirType *ref = mirType(m, site->typeId);
    const MirRecord *r = mirRecord(m, ref->element);
    MirInst *bind = at(start, 1);
    if (ref->kind != MT_REF || !r || r->role != PROVIDER_DATA || r->activation || r->closureEnv ||
        r->ownsStorage || r->nominalWrapper || mirValueObligations(m, ref->element).effective ||
        bind->opcode != MIR_STORE || bind->place.kind != MP_LOCAL || !bind->declaration ||
        bind->data.join || bind->value != site) return MIR_ROUTE_NONE;
    for (size_t j = 0; j < r->count; ++j) {
        const MirType *t = mirType(m, r->fields[j].type);
        if (t->kind != MT_BUILTIN && !(t->kind == MT_REF && t->nullable && !t->writable &&
                                      t->element == ref->element)) return MIR_ROUTE_NONE;
    }
    bool ok = home.scope ? chain(m, fn, s, start, home, bind->place.key, seen, todo) :
                           tree(a, fn, s, site, r, bind->place.key);
    return ok ? MIR_ROUTE_ANCHORED : MIR_ROUTE_NONE;
}
