/* Path witnesses, never optimization permissions. Follow direct calls with
 * straight-line bodies. Persistent bindings keep branch snapshots separate. */
#include "analysis_internal.h"
#include <string.h>

typedef struct Object {
    const char *name;
    bool parameter;
    int level; /* placement relative to the function being reported */
} Object;

typedef struct Entry {
    Object *owner; /* NULL denotes a local binding */
    const char *key;
    Object *target; /* NULL denotes a scalar or null */
    int line;
    struct Entry *prev;
} Entry;

typedef struct {
    MirModule *moduleIR;
    MirOrigins *origins;
    Vec events;
    size_t fuel;
    Arena scratch;
    struct Visit **visits;
} Analysis;

/** @brief Append a diagnostic path event in traversal order. */
static void record(Analysis *a, MirEvent event) {
    *(MirEvent *)vecPush(&a->events) = event;
}

typedef struct {
    Entry *locals, *heap, *addresses;
    const char *unknown;
    bool stopped;
    int line, home;
} State;

/* Persistent lists give an exact identity for a witness state. Only reuse
 * completed suffixes that did not depend on the active ancestors outside that suffix. */
typedef struct Visit {
    Entry *locals, *heap, *addresses;
    struct Visit *next;
} Visit;

/** @brief Find the newest matching local or object-field binding in a persistent snapshot. */
static Entry *lookup(Entry *e, Object *owner, const char *key) {
    for (; e; e = e->prev)
        if (e->owner == owner && !strcmp(e->key, key)) return e;
    return NULL;
}

/** @brief Prepend a binding without changing the snapshots held by other paths. */
static void put(Arena *a, Entry **list, Object *owner, const char *key, Object *v, int line) {
    Entry *e = arenaAlloc(a, sizeof *e);
    *e = (Entry){owner, key, v, line, *list};
    *list = e;
}

/** @brief Preserve the first explanation for stopping a diagnostic path. */
static void unknown(State *s, const char *reason, int line) {
    if (s->unknown) return;
    s->unknown = reason;
    s->line = line;
}

/** @brief Initialize a path's formal bindings from call arguments or entry objects. */
static void bindParams(Arena *a, State *s, MirBody *f, Object **args) {
    for (size_t j = 0; j < f->params.len; j++) {
        MirParam *p = vecAt(&f->params, j);
        Object *v = NULL;
        if (args) v = args[j];
        else if (p->kind == MIR_PARAM_REF || p->kind == MIR_PARAM_VIEW || p->kind == MIR_PARAM_FIELDS) {
            v = arenaAlloc(a, sizeof *v);
            *v = (Object){p->name, true, 0};
        } else if (p->kind != MIR_PARAM_SCALAR)
            unknown(s, "aggregate-parameter", p->line);
        put(a, &s->locals, NULL, p->binding, v, p->line);
    }
}

/** @brief Evaluate one diagnostic call with the caller's temporary values and depth budget. */
static Object *call(Analysis *, State *, MirInst *, Object **, unsigned);

/** @brief Follow a private record slot in a path witness. Copy only the
 * traversed containers so updates leave earlier value copies intact. */
static Object *recordAddress(Analysis *a, State *s, MirInst *i, Object *base) {
    Arena *mem = a->moduleIR->arena;
    int line = mirLine(a->origins, i->uid);
    Entry **bindings = base ? &s->heap : &s->locals;
    Entry *binding = lookup(*bindings, base, i->place.key);
    Object *old = binding ? binding->target : NULL;
    if (!old && !base) {
        unknown(s, "unknown-base", line);
        return NULL;
    }
    Object *copy = arenaAlloc(mem, sizeof *copy);
    if (old) {
        *copy = *old;
        for (Entry *e = s->heap; e; e = e->prev) {
            if (!a->fuel) {
                unknown(s, "analysis-limit", line);
                return NULL;
            }
            a->fuel--;
            if (e->owner == old && !lookup(s->heap, copy, e->key))
                put(mem, &s->heap, copy, e->key, e->target, e->line);
        }
    } else {
        *copy = (Object){arenaPrintf(mem, "%s.%s", base->name, i->place.key),
                         base->parameter, base->level};
    }
    put(mem, bindings, base, i->place.key, copy, line);
    return copy;
}

/** @brief Simulate a block for path diagnostics within the remaining traversal budget. */
static Object *execute(Analysis *a, State *s, MirBody *fn, MirBlock *p, unsigned depth) {
    Arena *mem = a->moduleIR->arena;
    if (p->code.len + 1 > a->fuel) {
        unknown(s, "analysis-limit", p->line);
        a->fuel = 0;
        return NULL;
    }
    a->fuel -= p->code.len + 1;
    Object **values = arenaAllocZero(mem, (p->code.len + 1) * sizeof *values);
    for (size_t k = 0; k < p->code.len && !s->unknown; k++) {
        MirInst *i = *(MirInst **)vecAt(&p->code, k);
        Object *base = i->place.base ? values[i->place.base->id] : NULL;
        Object *v = i->value ? values[i->value->id] : NULL;
        if (i->place.kind == MP_GLOBAL) continue;
        if (i->place.kind == MP_LOCAL && i->opcode != MIR_ADDR) {
            Entry *binding = lookup(s->locals, NULL, i->place.key);
            if (!binding && !i->declaration)
                unknown(s, i->opcode == MIR_LOAD ? "nonlocal-read" : "nonlocal-write", mirLine(a->origins, i->uid));
            else if (i->opcode == MIR_LOAD) values[k] = binding->target;
            else if (!binding || binding->target != v)
                put(mem, &s->locals, NULL, i->place.key, v, mirLine(a->origins, i->uid));
            continue;
        }
        switch (i->opcode) {
        case MIR_AWAIT:
        case MIR_VIEW:
            values[k] = values[(*(MirInst **)vecAt(&i->inputs, 0))->id];
            break;
        case MIR_SYNC: /* No references cross with a self-contained message. */
        case MIR_FORMAT: /* verified immediate byte consumer */
        case MIR_STRING:
        case MIR_INT: case MIR_FLOAT: case MIR_BOOL:
        case MIR_UNARY: case MIR_BINARY: case MIR_CAST:
        case MIR_ARENA_ENTER: case MIR_ARENA_EXIT: case MIR_QUIESCE:
        case MIR_IS_VARIANT:
        case MIR_SCALAR: case MIR_NULL: break;
        case MIR_VARIANT: {
            const char *const *keys = mirPayloadKeys(a->moduleIR, i);
            if (!keys) break;
            int line = mirLine(a->origins, i->uid);
            values[k] = arenaAlloc(mem, sizeof(Object));
            *values[k] = (Object){arenaPrintf(mem, "%s@%s:L%d", i->name, fn->decl->name, line), false, 0};
            for (size_t n = 0; n < i->inputs.len; n++)
                if (keys[n]) put(mem, &s->heap, values[k], keys[n],
                                 values[(*(MirInst **)vecAt(&i->inputs, n))->id], line);
            break;
        }
        case MIR_PAYLOAD: {
            const char *const *keys = mirPayloadKeys(a->moduleIR, i);
            const char *key = keys ? keys[i->data.payloadIndex] : NULL;
            if (!key) break;
            Object *owner = values[(*(MirInst **)i->inputs.data)->id];
            Entry *entry = owner ? lookup(s->heap, owner, key) : NULL;
            if (entry) values[k] = entry->target;
            else if (owner && owner->parameter) {
                values[k] = arenaAlloc(mem, sizeof(Object));
                *values[k] = (Object){arenaPrintf(mem, "%s.%s", owner->name, key), true, 0};
            }
            break;
        }
        case MIR_ADDR:
            if (mirShape(a->moduleIR, mirType(a->moduleIR, i->typeId)->element) == MIR_REFS &&
                (i->place.kind == MP_LOCAL || (i->place.kind == MP_FIELD && base &&
                                              i->place.base->opcode == MIR_ADDR))) {
                values[k] = recordAddress(a, s, i, base);
                break;
            }
            if (i->place.base) {
                if (!base) unknown(s, "unknown-address", mirLine(a->origins, i->uid));
                values[k] = base;
                break;
            }
            if (!lookup(s->locals, NULL, i->place.key)) {
                unknown(s, "nonlocal-address", mirLine(a->origins, i->uid));
                break;
            }
            {
                Entry *slot = lookup(s->addresses, NULL, i->place.key);
                if (slot) {
                    values[k] = slot->target;
                    break;
                }
            }
            /* fall through */
        case MIR_AGGREGATE: case MIR_ENV: case MIR_ALLOC:
            values[k] = arenaAlloc(mem, sizeof(Object));
            *values[k] = (Object){arenaPrintf(mem, "%s@%s:L%d", i->place.key ? i->place.key : i->name ? i->name : "aggregate",
                                              fn->decl->name, mirLine(a->origins, i->uid)), false,
                                  mirLevel(a->origins, i->uid) == MIR_HOME ? s->home : mirLevel(a->origins, i->uid)};
            if (i->opcode == MIR_ADDR)
                put(mem, &s->addresses, NULL, i->place.key, values[k], mirLine(a->origins, i->uid));
            break;
        case MIR_LOAD: {
            if (i->isRef && i->place.kind != MP_FIELD) unknown(s, "indirect-reference", mirLine(a->origins, i->uid));
            else if (!base) unknown(s, "unknown-base", mirLine(a->origins, i->uid));
            else if (i->isRef) {
                Entry *e = lookup(s->heap, base, mirPlaceKey(&i->place));
                if (e) values[k] = e->target;
                else if (base->parameter) {
                    MirTypeId id = i->place.base->typeId;
                    const MirType *t = mirType(a->moduleIR, id);
                    if (t && t->kind == MT_REF) id = t->element;
                    if (mirShape(a->moduleIR, id) != MIR_REFS) {
                        unknown(s, "incoming-field", mirLine(a->origins, i->uid));
                        break;
                    }
                    values[k] = arenaAlloc(mem, sizeof(Object));
                    *values[k] = (Object){arenaPrintf(mem, "%s.%s", base->name, i->place.key), true, 0};
                }
            }
            break;
        }
        case MIR_STORE:
            if (i->isRef && i->place.kind != MP_FIELD) unknown(s, "indirect-reference", mirLine(a->origins, i->uid));
            else if (!base) unknown(s, "unknown-base", mirLine(a->origins, i->uid));
            else put(mem, &s->heap, base, mirPlaceKey(&i->place), v, mirLine(a->origins, i->uid));
            break;
        case MIR_CALL:
            if (!mirCallSite(a->moduleIR, i)->output && !mirForeign(a->moduleIR, i) && !mirMemoryOp(a->moduleIR, i))
                values[k] = call(a, s, i, values, depth);
            if (s->stopped) return NULL;
            break;
        case MIR_RESERVE: case MIR_ACTIVE: case MIR_END: break;
        case MIR_UNKNOWN: unknown(s, i->name, mirLine(a->origins, i->uid)); break;
        }
    }
    return p->value ? values[p->value->id] : NULL;
}

/** @brief Follow a direct straight-line callee while preserving the caller's local bindings. */
static Object *call(Analysis *a, State *s, MirInst *i, Object **values, unsigned depth) {
    MirBodyId target = mirCallee(a->moduleIR, i);
    MirBody *callee = target < a->moduleIR->bodies.len ?
        vecAt(&a->moduleIR->bodies, target) : NULL;
    if (!callee || i->inputs.len != callee->params.len || depth >= 8) {
        unknown(s, depth >= 8 ? "call-depth" : "opaque-call", mirLine(a->origins, i->uid));
        return NULL;
    }
    Arena *mem = a->moduleIR->arena;
    Object **args = arenaAlloc(mem, (1 + i->inputs.len) * sizeof *args);
    for (size_t j = 0; j < i->inputs.len; j++)
        args[j] = values[(*(MirInst **)vecAt(&i->inputs, j))->id];
    State inner = {.heap = s->heap, .home = mirLevel(a->origins, i->uid) == MIR_HOME ? s->home : mirLevel(a->origins, i->uid)};
    bindParams(mem, &inner, callee, args);
    MirBlock *p = *(MirBlock **)vecAt(&callee->blocks, 0);
    for (size_t steps = 0; steps < callee->blocks.len; steps++) {
        Object *result = execute(a, &inner, callee, p, depth + 1);
        if (inner.stopped) {
            s->stopped = true;
            return NULL;
        }
        if (inner.unknown || p->term == MIR_BRANCH || p->term == MIR_SUSPEND) {
            unknown(s, inner.unknown ? inner.unknown : "branching-call", mirLine(a->origins, i->uid));
            return NULL;
        }
        if (p->term == MIR_RETURN) {
            s->heap = inner.heap;
            return result;
        }
        if (!p->yes) {
            s->stopped = true;
            return NULL;
        }
        p = p->yes;
    }
    unknown(s, "loop", mirLine(a->origins, i->uid));
    return NULL;
}

/* Traverse the latest write to each field. A cycle is a witnessed edge,
 * but revisiting its target cannot reveal a new reachable object. */
typedef struct Seen { Object *obj; struct Seen *prev; } Seen;

/** @brief Enumerate retention witnesses from an object while avoiding cyclic paths. */
static void paths(Analysis *a, Entry *heap, Object *obj, const char *path, Seen *seen) {
    if (!obj || !a->fuel) return;
    for (Seen *t = seen; t; t = t->prev) if (t->obj == obj) return;
    Seen here = {obj, seen};
    for (Entry *e = heap; e; e = e->prev) {
        if (!a->fuel) return;
        a->fuel--;
        if (e->owner != obj || !e->target || lookup(heap, obj, e->key) != e) continue;
        const char *next = arenaPrintf(a->moduleIR->arena, "%s.%s -> %s", path, e->key, e->target->name);
        record(a, (MirEvent){PATH_EDGE, .line = e->line, .detail = next});
        if (e->target->level > 0)
            record(a, (MirEvent){PATH_REVIEW, .level = e->target->level, .detail = next});
        paths(a, heap, e->target, next, &here);
    }
}

/** @brief Compare persistent binding sequences, including heap write locations. */
static bool sameBindings(Entry *x, Entry *y) {
    while (x != y) {
        if (!x || !y || x->owner != y->owner || x->target != y->target ||
            (x->owner && x->line != y->line) || strcmp(x->key, y->key)) return false;
        x = x->prev;
        y = y->prev;
    }
    return true;
}

/* A loop cut depends on the active ancestor it targeted. Cache a completed
 * suffix only when all of its loop cuts are internal to that suffix. */
typedef struct {
    MirBlock *block;
    State state;
    Visit input;
    size_t dependency;
    enum { ENTER_BLOCK, VISIT_YES, VISIT_NO, FINISH_BLOCK } next;
} Frame;

/** @brief Recognize a visited snapshot within a bounded lookup. */
static bool visited(Visit *head, State s) {
    /* Bound lookup work on joins with many genuinely different heaps.
     * A cache miss always explores the path. */
    unsigned probes = 0;
    for (Visit *v = head; v && probes++ < 32; v = v->next)
        if (sameBindings(v->locals, s.locals) && sameBindings(v->heap, s.heap) &&
            sameBindings(v->addresses, s.addresses)) return true;
    return false;
}

/** @brief Explore branch snapshots iteratively, reporting unsupported or cyclic paths. */
static void walk(Analysis *a, MirBody *fn, State initial) {
    size_t n = fn->blocks.len;
    size_t *active = arenaAllocZero(&a->scratch, n * sizeof *active);
    Frame *stack = arenaAlloc(&a->scratch, n * sizeof *stack);
    size_t depth = 1;
    stack[0] = (Frame){.block = *(MirBlock **)vecAt(&fn->blocks, 0), .state = initial};
    while (depth && a->fuel) {
        Frame *f = &stack[depth - 1];
        MirBlock *p = f->block;
        Visit **head = &a->visits[p->id];
        if (f->next == ENTER_BLOCK) {
            if (visited(*head, f->state)) {
                depth--;
                continue;
            }
            active[p->id] = depth;
            f->dependency = SIZE_MAX;
            f->input = (Visit){f->state.locals, f->state.heap, f->state.addresses, *head};
            Object *v = execute(a, &f->state, fn, p, 0);
            State s = f->state;
            f->next = FINISH_BLOCK;
            if (s.stopped) {
                /* No normal successor. */
            } else if (s.unknown) {
                record(a, (MirEvent){PATH_UNKNOWN, .blockId = p->id, .line = s.line, .detail = s.unknown});
            } else if (p->term == MIR_RETURN) {
                record(a, (MirEvent){PATH_EXIT, .blockId = p->id, .line = p->line});
                if (v) {
                    record(a, (MirEvent){PATH_RETURN, .detail = v->name});
                    if (v->level > 0) record(a, (MirEvent){PATH_LOCAL, .level = v->level});
                    paths(a, s.heap, v, v->name, NULL);
                }
                for (Entry *e = initial.locals; e; e = e->prev)
                    if (e->target) paths(a, s.heap, e->target, e->target->name, NULL);
            } else if (p->yes) f->next = VISIT_YES;
        }
        if (f->next != FINISH_BLOCK) {
            MirBlock *child = f->next == VISIT_YES ? p->yes : p->no;
            f->next = f->next == VISIT_YES ? VISIT_NO : FINISH_BLOCK;
            if (!child) continue;
            size_t ancestor = active[child->id];
            if (ancestor) {
                record(a, (MirEvent){PATH_TRUNCATED, .blockId = child->id, .detail = "loop"});
                if (ancestor < f->dependency) f->dependency = ancestor;
            } else {
                /* Only distinct blocks can be active, so depth never exceeds n. */
                stack[depth++] = (Frame){.block = child, .state = f->state};
            }
            continue;
        }
        active[p->id] = 0;
        if (f->dependency >= depth) {
            *head = arenaAlloc(&a->scratch, sizeof **head);
            **head = f->input;
        } else if (depth > 1 && f->dependency < stack[depth - 2].dependency) {
            stack[depth - 2].dependency = f->dependency;
        }
        depth--;
    }
}

/** @brief Collect bounded path diagnostics with temporary traversal storage. */
MirPaths *mirCollectPaths(MirModule *unit, MirOrigins *origins, MirBody *fn) {
    /* Preserve a small-body allowance for calls and heap walks, then
     * scale the diagnostic budget with the actual CFG. */
    Analysis a = {.moduleIR = unit, .origins = origins, .fuel = 4096};
    arenaInit(&a.scratch, 4096);
    for (size_t k = 0; k < fn->blocks.len; k++) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, k);
        a.fuel += 8 * (b->code.len + 1);
    }
    a.visits = arenaAllocZero(&a.scratch, fn->blocks.len * sizeof *a.visits);
    vecInit(&a.events, unit->arena, sizeof(MirEvent));
    State s = {.home = MIR_HOME};
    bindParams(unit->arena, &s, fn, NULL);
    walk(&a, fn, s);
    arenaReset(&a.scratch);
    if (!a.fuel) record(&a, (MirEvent){.kind = PATH_LIMIT});
    MirPaths *paths = arenaAlloc(unit->arena, sizeof *paths);
    *paths = (MirPaths){a.events.len, a.events.len ? vecAt(&a.events, 0) : NULL};
    return paths;
}
