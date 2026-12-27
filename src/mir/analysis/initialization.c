/* Definite initialization of reserved locals and single-object allocations.
 * Both permit direct writes before a complete value can be observed.
 * The proof uses only MIR places, control flow and formal effect summaries. */
#include "analysis_internal.h"
#include <string.h>

/* Intern only projections that occur in the body. Untouched siblings
 * always have the same writes (those to a whole ancestor), so one missing
 * sibling represents all of them, even for a billion-element array. */
typedef struct Part {
    struct Part *parent, *children, *next, *pattern;
    MirTypeId type;
    const char *key;
    int64_t index; /* -1 on a dynamic subscript */
    size_t depth;
    bool whole; /* lexical or ownership rules forbid synthesis from the layout */
} Part;

typedef struct {
    Part *part;
    bool direct; /* strong writes require an unambiguous current object */
    bool stable; /* the same object on every iteration, independent of flow joins */
    bool dynamic; /* a variable index may select any member below this point */
} Access;

typedef struct IndexedWrite {
    const Part *part;
    const MirBlock *block;
    const MirInst *store;
    struct IndexedWrite *previous;
} IndexedWrite;

typedef enum { UNRELATED, CREATE, WRITE, INDEXED, FILLED, READ, LINK, EXPOSE, EXPOSE_PARENT } Action;
typedef struct {
    MirInst *inst, *source;
    Part *part;
    Action action;
    const IndexedWrite *prior; /* earlier writes to this iteration's exact cell */
} Event;

enum { PRIVATE, LINKED, EARLIER };
typedef struct {
    MirBlock *block;
    unsigned state;
    const MirInst *link; /* witness for publication through a caller-owned parent */
} Edge;

typedef struct {
    const char *key;
    MirInst *value;
    bool stable, active;
} Alias;

typedef struct {
    MirAnalyses *a;
    MirBody *fn;
    const MirFacts *facts;
    const MirBlockControl *control;
    MirBlock *start;
    MirInst *slot;
    bool local, indexedWrites;
    size_t site;
    const char *key;
    Vec aliases;
    unsigned char *reachable; /* reverse closure of holders within this invocation */
    Part root;
    Vec *events;
    Edge *queue;
    size_t count;
    unsigned char *seen;
    Arena scratch;
} Proof;

/** @brief Record one observable action or one definite assignment in program order. */
static Event *record(Proof *p, MirBlock *b, MirInst *i, Part *part, Action action) {
    Event *e = vecPush(&p->events[b->id]);
    *e = (Event){.inst = i, .source = i, .part = part, .action = action};
    return e;
}

/** @brief A variable subscript is definite only when a counted loop covers its range. */
static void assignment(Proof *p, MirBlock *b, MirInst *i, MirInst *source, Access dest, Part *part) {
    if (!dest.direct || !part) return;
    if (!dest.dynamic) record(p, b, i, part, WRITE);
    else if (dest.stable) {
        record(p, b, i, part, INDEXED)->source = source;
        p->indexedWrites = true;
    }
}

/** @brief Intern an actual field or constant subscript below a concrete type. */
static Part *project(Proof *p, Part *base, const char *field, int64_t index) {
    for (Part *v = base->children; v; v = v->next)
        if (field ? (v->key && !strcmp(v->key, field)) : (!v->key && v->index == index)) return v;
    MirModule *m = p->a->moduleIR;
    MirTypeId type;
    size_t member = 0;
    if (field) {
        const MirRecord *r = mirRecord(m, base->type);
        size_t k = r ? mirFieldIndex(r, field) : SIZE_MAX;
        if (k == SIZE_MAX) return NULL;
        type = r->fields[k].type;
        member = k;
    } else {
        const MirType *t = mirType(m, base->type);
        if (!t || t->kind != MT_ARRAY || index < -1 || index >= t->length) return NULL;
        type = t->element;
    }
    Part *v = arenaAllocZero(&p->scratch, sizeof *v);
    bool whole = p->local && base == &p->root && p->slot->data.required && p->slot->data.required[member];
    *v = (Part){.parent = base, .next = base->children, .type = type, .key = field,
                .index = index, .depth = base->depth + 1, .whole = whole};
    return base->children = v;
}

/** @brief Only an immutable local reference preserves a projection across blocks. */
static Alias *aliasOf(Proof *p, const char *key) {
    for (size_t k = 0; k < p->aliases.len; ++k) {
        Alias *v = vecAt(&p->aliases, k);
        if (!strcmp(v->key, key)) return v;
    }
    return NULL;
}

/** @brief Read the static extent only when a temporary view spans its complete fixed array. */
static bool fullArray(MirModule *m, MirInst *view, int64_t *extent) {
    if (view->opcode != MIR_VIEW || view->data.singleton ||
        (view->inputs.len != 2 && view->inputs.len != 3)) return false;
    MirInst *source = *(MirInst **)vecAt(&view->inputs, 0);
    const MirType *t = mirType(m, source->typeId);
    if (t && t->kind == MT_REF) t = mirType(m, t->element);
    int64_t lo, hi;
    if (!t || t->kind != MT_ARRAY || t->length <= 0 ||
        !mirFixedInteger(m, *(MirInst **)vecAt(&view->inputs, 1), &lo) || lo != 0) return false;
    if (view->inputs.len == 3 && (!mirFixedInteger(m, *(MirInst **)vecAt(&view->inputs, 2), &hi) ||
                                 hi != t->length)) return false;
    *extent = t->length;
    return true;
}

/** @brief Check that an index or its first failing loop test fits without truncation. */
static bool fitsIndex(const MirType *t, int64_t index) {
    if (!mirIntegerOperand(t) || t->nominal || index < 0) return false;
    int bits = mirIntegerWidth(t) - (t->name[0] == 'i');
    return bits > 0 && (bits >= 63 || (uint64_t)index < (UINT64_C(1) << bits));
}

/** @brief Accept immutable indices, exact integer conversions and statically known array lengths. */
static bool fixedIndex(MirModule *m, MirInst *i, int64_t *value) {
    if (i->opcode == MIR_LOAD && i->place.kind == MP_FIELD && !strcmp(i->place.key, "len"))
        return fullArray(m, i->place.base, value);
    if (i->opcode == MIR_CAST && i->inputs.len == 1) {
        MirInst *from = *(MirInst **)vecAt(&i->inputs, 0);
        return mirFixedInteger(m, from, value) && fitsIndex(mirType(m, i->typeId), *value);
    }
    return mirFixedInteger(m, i, value) && *value >= 0;
}

/** @brief A full-view length reads no element. The descriptor itself must never escape. */
static bool lengthOnly(Proof *p, MirBlock *b, MirInst *view) {
    int64_t extent;
    if (b->value == view || !fullArray(p->a->moduleIR, view, &extent)) return false;
    bool used = false;
    for (size_t k = view->id + 1; k < b->code.len; ++k) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        if (i->value == view || i->calleeValue == view || i->place.subscript == view) return false;
        if (i->place.base == view) {
            if (i->opcode != MIR_LOAD || i->place.kind != MP_FIELD || strcmp(i->place.key, "len")) return false;
            used = true;
        }
        for (size_t j = 0; j < i->inputs.len; ++j)
            if (*(MirInst **)vecAt(&i->inputs, j) == view) return false;
    }
    return used;
}

/** @brief Follow a projection through by-value members, stopping at an actual indirection. */
static Access resolve(Proof *p, MirInst *i, bool location) {
    if (!i) return (Access){0};
    if (i == p->slot) return (Access){.part = &p->root, .direct = true, .stable = true};
    if (p->local && i->place.kind == MP_LOCAL && !strcmp(i->place.key, p->key))
        return (Access){.part = &p->root, .direct = i->opcode != MIR_LOAD, .stable = true};
    const MirType *t = mirType(p->a->moduleIR, i->typeId);
    if (i->place.base && (location || i->opcode == MIR_ADDR ||
        (i->opcode == MIR_LOAD && t && t->kind != MT_REF))) {
        Access parent = resolve(p, i->place.base, false);
        if (i->opcode == MIR_LOAD) parent.stable = false;
        if (!parent.part || i->place.kind == MP_DEREF) return parent;
        Part *child = NULL;
        if (i->place.kind == MP_FIELD) child = project(p, parent.part, i->place.key, -1);
        if (i->place.kind == MP_INDEX) {
            int64_t index;
            if (!fixedIndex(p->a->moduleIR, i->place.subscript, &index)) {
                parent.dynamic = true;
                index = -1;
            }
            child = project(p, parent.part, NULL, index);
        }
        if (child) parent.part = child;
        else parent.dynamic = true;
        return parent;
    }
    if (!t || t->kind != MT_REF) return (Access){0};
    if (i->opcode == MIR_LOAD && i->place.kind == MP_LOCAL) {
        Alias *v = aliasOf(p, i->place.key);
        if (v && v->stable && !v->active) {
            v->active = true;
            Access x = resolve(p, v->value, false);
            v->active = false;
            if (x.part) return x;
        }
    }
    if (p->local || t->element != p->root.type) return (Access){0};
    const MirProvenance *v = mirProvenance(p->a, i->uid);
    if (!v || !mirHas(v->sources, p->site)) return (Access){0};
    bool exact = !v->opaque && mirOnly(v->sources, p->site);
    return (Access){.part = &p->root, .direct = exact && p->facts->sites[p->site].unique};
}

/** @brief An intermediate projection is private when every use continues the same path. */
static bool projectionOnly(Proof *p, MirBlock *b, MirInst *value) {
    if (b->value == value) return false;
    /* A compiler-created address can be restored after the final field
     * store and have no consumer. Loading it does not inspect any field. */
    bool carried = p->local && value->opcode == MIR_LOAD && value->place.kind == MP_LOCAL &&
                   strcmp(value->place.key, p->key);
    bool projected = carried;
    for (size_t k = value->id + 1; k < b->code.len; ++k) {
        MirInst *i = *(MirInst **)vecAt(&b->code, k);
        if (i->value == value && (carried || value->opcode == MIR_ADDR) && i->place.kind == MP_LOCAL) {
            Alias *v = aliasOf(p, i->place.key);
            if (!v || !v->stable) return false;
            projected = true;
            continue;
        }
        if (i->value == value || i->calleeValue == value || i->place.subscript == value) return false;
        if (i->place.base == value) projected = true;
        for (size_t j = 0; j < i->inputs.len; ++j) {
            if (*(MirInst **)vecAt(&i->inputs, j) != value) continue;
            if (j == 0 && lengthOnly(p, b, i)) projected = true;
            else if (!p->local && value->opcode == MIR_ADDR && i->opcode == MIR_CALL)
                projected = true; /* the call separately checks every observed argument */
            else return false;
        }
    }
    return projected;
}

/** @brief Classify references and enclosing values that may carry the pending object. */
static Action exposure(Proof *p, MirInst *value) {
    if (p->local || !value) return UNRELATED;
    const MirProvenance *v = mirProvenance(p->a, value->uid);
    if (!v) return UNRELATED;
    if (mirHas(v->sources, p->site)) return EXPOSE;
    for (MirSet s = v->sources; s; s = s->rest)
        if (p->reachable[s->id]) return EXPOSE_PARENT;
    return UNRELATED;
}

/** @brief Only raw storage without a complete active constructor has pending writes. */
static bool required(Proof *p, MirTypeId id) {
    MirModule *m = p->a->moduleIR;
    return mirNeedsInit(m, id) && (!(mirValueObligations(m, id).effective & MIR_VALUE_EMPTY) ||
                                   mirDefaultOperation(m, id) == MIR_UNKNOWN);
}

/** @brief A variable index can still select a member that always has a default. */
static bool observes(Proof *p, Access x) {
    if (!x.dynamic || required(p, x.part->type)) return true;
    for (Part *part = x.part; part; part = part->parent) if (part->whole) return true;
    return false;
}

/** @brief A typed interior reference exposes its addressed part independently of siblings. */
static void publish(Proof *p, MirBlock *b, MirInst *i, MirInst *value, Action action) {
    if (action == EXPOSE && mirType(p->a->moduleIR, value->typeId)->kind == MT_REF) {
        Access x = resolve(p, value, false);
        if (x.direct && x.part != &p->root) {
            if (observes(p, x)) record(p, b, i, x.part, READ)->source = value;
            return;
        }
    }
    record(p, b, i, &p->root, action);
}

/** @brief Permit cycles between fresh objects, never publication into a caller or static slot. */
static bool privateTarget(Proof *p, MirInst *dest) {
    const MirProvenance *v = dest ? mirProvenance(p->a, dest->uid) : NULL;
    if (!v || v->opaque || !v->sources) return false;
    for (MirSet s = v->sources; s; s = s->rest) {
        const MirSite *site = &p->facts->sites[s->id];
        if (site->originScope == MIR_CALLER_REGION || site->originScope == SIZE_MAX ||
            (site->producer != MIR_ALLOC && site->producer != MIR_AGGREGATE && site->producer != MIR_ADDR))
            return false;
    }
    return true;
}

/**
 * @brief Distinguish taking an address of static data from publishing into it.
 *
 * The global summary also treats writable addresses as possible writes.
 * Accept the narrower case only in a leaf that writes through formal roots.
 */
static bool formalStoresOnly(Proof *p, MirBody *fn, const MirFacts *f) {
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->opcode == MIR_CALL || i->opcode == MIR_SYNC) return false;
            if (i->opcode != MIR_STORE || i->place.kind == MP_LOCAL) continue;
            if (!i->place.base) return false;
            const MirProvenance *v = mirProvenance(p->a, i->place.base->uid);
            if (!v || v->opaque || !v->sources) return false;
            for (MirSet s = v->sources; s; s = s->rest)
                if (!mirHas(f->params, s->id)) return false;
        }
    }
    return true;
}

/**
 * @brief Import only guaranteed field replacements from a native write-only procedure.
 *
 * A helper can link two new nodes before either is complete. Every write
 * must remain in local storage. Reads, callbacks, unknown or external effects
 * and outward publication all require complete arguments at the call.
 */
static bool initializeCall(Proof *p, MirBlock *b, MirInst *call) {
    MirModule *m = p->a->moduleIR;
    MirBodyId target = mirCallee(m, call);
    if (target >= m->bodies.len) return false;
    MirBody *fn = vecAt(&m->bodies, target);
    const MirFacts *f = mirFacts(p->a, target);
    if (!f || f->limit || fn->params.len != call->inputs.len || !f->effects.writes ||
        f->effects.unknown || f->effects.external || f->effects.reads || f->effects.retained ||
        f->effects.result || f->effects.activates || (f->effects.operations & MIR_CAP_READ)) return false;
    const MirGlobalEffects *g = mirGlobalEffects(p->a, target);
    if (!g || g->unknown || g->threadUnsafe) return false;
    for (size_t k = 0; k < m->globals.len; ++k) {
        if (!(g->access[k] & MIR_GLOBAL_WRITE)) continue;
        if (!formalStoresOnly(p, fn, f)) return false;
        break;
    }
    for (MirSet s = f->effects.writes; s; s = s->rest)
        if (s->id >= call->inputs.len || !privateTarget(p, *(MirInst **)vecAt(&call->inputs, s->id)))
            return false;
    record(p, b, call, &p->root, LINK);
    for (size_t j = 0; j < call->inputs.len; ++j) {
        MirInst *argument = *(MirInst **)vecAt(&call->inputs, j);
        Access actual = resolve(p, argument, false);
        if (!actual.direct) continue;
        for (size_t k = 1; k < f->width; ++k) {
            if (!mirHas(f->updates[k].replaced, j)) continue;
            Part *field = project(p, actual.part, f->fieldNames[k], -1);
            assignment(p, b, call, argument, actual, field);
        }
    }
    return true;
}

/** @brief Extract accesses before walking branches so each path uses the same projection identity. */
static void observe(Proof *p, MirBlock *b, MirInst *i) {
    if (i == p->slot) {
        record(p, b, i, &p->root, CREATE);
        return;
    }
    if (p->local && i->opcode == MIR_ARENA_EXIT && i->data.arenaId == p->start->scope) {
        record(p, b, i, &p->root, WRITE); /* No later read belongs to this activation. */
        return;
    }
    if (!p->local && i->opcode == MIR_STORE && i->value) {
        Action action = exposure(p, i->value);
        if (action && i->place.kind == MP_LOCAL) {
            if (i->value != p->slot || !i->declaration) record(p, b, i, &p->root, LINK);
        } else if (action) {
            if (privateTarget(p, i->place.base)) action = LINK;
            publish(p, b, i, i->value, action);
        }
    }
    if ((i->place.base || (p->local && i->place.kind == MP_LOCAL)) &&
        (i->opcode == MIR_LOAD || i->opcode == MIR_STORE || i->opcode == MIR_ADDR)) {
        Access x = resolve(p, i, true);
        if (x.part && i->opcode == MIR_STORE) {
            assignment(p, b, i, i, x, x.part);
        } else if (x.part) {
            const MirType *t = mirType(p->a->moduleIR, i->typeId);
            bool projected = i->opcode == MIR_ADDR || t->kind == MT_RECORD || t->kind == MT_ARRAY;
            if (p->local && i->place.kind == MP_LOCAL && strcmp(i->place.key, p->key))
                projected = true; /* Internal address carried across a block boundary. */
            if (!p->local && i->opcode == MIR_ADDR && i->place.kind == MP_DEREF) return;
            /* A protocol-owned local cannot be assembled one field at a time. */
            if (p->root.whole || ((!projected || !projectionOnly(p, b, i)) && observes(p, x)))
                record(p, b, i, x.part, READ);
        }
    }
    if (p->local || (i->opcode == MIR_VIEW && lengthOnly(p, b, i))) return;
    Action use = exposure(p, i->calleeValue);
    if (use) record(p, b, i, &p->root, use);
    bool mayInitialize = i->opcode == MIR_CALL;
    for (size_t j = 0; j < i->inputs.len; ++j) {
        MirInst *arg = *(MirInst **)vecAt(&i->inputs, j);
        Action action = exposure(p, arg);
        if (!action) continue;
        if (mayInitialize && initializeCall(p, b, i)) return;
        mayInitialize = false;
        publish(p, b, i, arg, action);
    }
}

typedef struct {
    const char *index;
    int64_t limit;
    MirBlock *step;
    MirInst *increment;
} Iteration;

/** @brief Match an actual counter read, never an expression with a similar range. */
static bool counterRead(MirInst *value, const char *key) {
    return value->opcode == MIR_LOAD && value->place.kind == MP_LOCAL && !strcmp(value->place.key, key);
}

/**
 * @brief Recognize the exact finite sequence 0, 1, ..., limit - 1.
 *
 * There is one entry, one backedge and a straight-line body. Taking the
 * counter's address or updating either bound in any other way invalidates
 * the proof. The first failing comparison must itself be representable.
 */
static bool iteration(Proof *p, const MirIncoming *incoming, MirBlock *test, Iteration *loop) {
    if (!test->id || test == p->start || test->term != MIR_BRANCH || !p->control[test->id].reached ||
        p->control[test->id].stop || incoming[test->id].count != 2) return false;
    MirInst *condition = test->value;
    if (condition->opcode != MIR_BINARY || strcmp(condition->name, "<")) return false;
    MirInst *i = *(MirInst **)vecAt(&condition->inputs, 0);
    MirInst *hi = *(MirInst **)vecAt(&condition->inputs, 1);
    const MirType *integer = mirType(p->a->moduleIR, i->typeId);
    if (i->opcode != MIR_LOAD || i->place.kind != MP_LOCAL || !mirIntegerOperand(integer) ||
        integer->nominal || i->typeId != hi->typeId) return false;
    loop->index = i->place.key;
    const char *bound = NULL;
    if (hi->opcode == MIR_LOAD && hi->place.kind == MP_LOCAL) bound = hi->place.key;
    else if (!fixedIndex(p->a->moduleIR, hi, &loop->limit)) return false;
    MirBlock *last = NULL;
    size_t count = 0;
    for (MirBlock *b = test->yes; b != test; b = b->yes) {
        if (!b || !b->id || b == p->start || b->term != MIR_JUMP || incoming[b->id].count != 1 ||
            p->control[b->id].stop || ++count > p->fn->blocks.len) return false;
        last = b;
    }
    if (!last) return false;
    MirIncoming input = incoming[test->id];
    MirBlock *entry = input.first == last ? input.second : input.first;
    if (entry->term != MIR_JUMP || entry->yes != test || p->control[entry->id].stop) return false;
    bool zero = false, known = !bound;
    for (MirBlock *b = entry;; b = b->yes) {
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *op = *(MirInst **)vecAt(&b->code, k);
            if (op->place.kind != MP_LOCAL || op->opcode == MIR_LOAD) continue;
            bool counter = !strcmp(op->place.key, loop->index);
            if (!counter && (!bound || strcmp(op->place.key, bound))) continue;
            if (op->opcode != MIR_STORE || op->data.join || op->typeId != i->typeId) return false;
            MirInst *value = op->value;
            if (b == entry) {
                int64_t initial;
                if (!op->declaration || !fixedIndex(p->a->moduleIR, value, &initial)) return false;
                if (counter) {
                    if (zero || initial) return false;
                    zero = true;
                } else {
                    if (known) return false;
                    loop->limit = initial;
                    known = true;
                }
                continue;
            }
            if (b == test || !counter || op->declaration || loop->increment || value->opcode != MIR_BINARY ||
                strcmp(value->name, "+") || value->typeId != i->typeId) return false;
            MirInst *left = *(MirInst **)vecAt(&value->inputs, 0);
            MirInst *right = *(MirInst **)vecAt(&value->inputs, 1);
            if (!counterRead(left, loop->index) || right->opcode != MIR_INT || right->data.integer != 1)
                return false;
            loop->step = b;
            loop->increment = op;
        }
        if (b == last) break;
    }
    return zero && known && loop->increment && loop->limit > 0 && fitsIndex(integer, loop->limit);
}

/** @brief Select one exact fixed array and its current element or immediate field. */
static Part *counterPart(Proof *p, Iteration *loop, MirInst *i, MirInst **snapshot) {
    MirInst *cell = i;
    const char *field = NULL;
    if (i->place.kind == MP_FIELD) {
        field = i->place.key;
        cell = i->place.base;
        if (cell->opcode == MIR_LOAD && i->opcode != MIR_STORE) *snapshot = cell;
        else if (cell->opcode != MIR_ADDR) return NULL;
    }
    if (cell->place.kind != MP_INDEX || !counterRead(cell->place.subscript, loop->index)) return NULL;
    Access x = resolve(p, cell->place.base, false);
    if (!x.direct || !x.stable || x.dynamic || x.part->whole) return NULL;
    const MirType *type = mirType(p->a->moduleIR, x.part->type);
    if (type->kind != MT_ARRAY || type->length != loop->limit) return NULL;
    Part *item = project(p, x.part, NULL, -1);
    if (!field) return item;
    const MirRecord *r = mirRecord(p->a->moduleIR, type->element);
    if (item->whole || !r || r->nominalWrapper) return NULL;
    return project(p, item, field, -1);
}

/**
 * @brief Record exact per-iteration writes and their coverage on the normal loop exit.
 *
 * The current cell can be read after its write. A different index, an earlier
 * read, or a snapshot taken before the write still needs a separate proof.
 */
static void proveFills(Proof *p) {
    MirIncoming *in = mirPredecessors(&p->scratch, p->fn);
    for (size_t j = 0; j < p->fn->blocks.len; ++j) {
        MirBlock *test = *(MirBlock **)vecAt(&p->fn->blocks, j);
        Iteration loop = {0};
        if (!iteration(p, in, test, &loop)) continue;
        IndexedWrite *writes = NULL;
        for (MirBlock *b = test->yes; b != test; b = b->yes) {
            Vec *events = &p->events[b->id];
            for (size_t k = 0; k < events->len; ++k) {
                Event *e = vecAt(events, k);
                if (b == loop.step && e->inst->id >= loop.increment->id) break;
                if (e->action != INDEXED && e->action != READ) continue;
                MirInst *snapshot = NULL;
                Part *addressed = counterPart(p, &loop, e->source, &snapshot);
                if (!addressed) continue;
                if (e->action == INDEXED) {
                    /* A write-only procedure updates a field of the
                     * addressed element after evaluating all arguments. */
                    Part *part = e->part;
                    if (addressed != part &&
                        (addressed != part->parent || addressed->key || addressed->whole)) continue;
                    IndexedWrite *w = arenaAlloc(&p->scratch, sizeof *w);
                    *w = (IndexedWrite){part, b, e->inst, writes};
                    writes = w;
                    if (part->key) part->parent->parent->pattern = part->parent;
                    record(p, test, e->inst, part, FILLED);
                } else if (addressed == e->part) {
                    const IndexedWrite *prior = writes;
                    while (snapshot && prior && prior->block == b && prior->store->id >= snapshot->id)
                        prior = prior->previous;
                    e->prior = prior;
                }
            }
            if (b == loop.step) break;
        }
    }
}

/** @brief Only a write to the required part or to a whole ancestor can discharge it. */
static bool covers(const Part *ancestor, const Part *part) {
    for (; part; part = part->parent) if (part == ancestor) return true;
    return false;
}

/** @brief Compare both paths through their shorter prefix, preserving fields below unknown indices. */
static bool overlaps(const Part *a, const Part *b) {
    while (a->depth > b->depth) a = a->parent;
    while (b->depth > a->depth) b = b->parent;
    while (a != b) {
        if (a->key || b->key) {
            if (!a->key || !b->key || strcmp(a->key, b->key)) return false;
        } else if (a->index >= 0 && b->index >= 0 && a->index != b->index) return false;
        a = a->parent;
        b = b->parent;
    }
    return true;
}

/** @brief A whole element or matching field was written earlier for this same counter value. */
static bool currentWrite(const IndexedWrite *write, const Part *part) {
    for (; write; write = write->previous)
        if (write->part->depth <= part->depth && overlaps(write->part, part)) return true;
    return false;
}

/** @brief Queue each incoming pending state once, including loop back edges. */
static void schedule(Proof *p, MirBlock *b, unsigned state, const MirInst *link) {
    if (!b || !p->control[b->id].reached || (p->seen[b->id] & (1u << state))) return;
    p->seen[b->id] |= 1u << state;
    p->queue[p->count++] = (Edge){b, state, link};
}

/** @brief Seek a read reachable without an intervening definite write to this part. */
static const MirInst *firstUse(Proof *p, Part *part) {
    memset(p->seen, 0, p->fn->blocks.len);
    p->count = 1;
    p->queue[0] = (Edge){p->start, !p->local && p->slot->data.reuse ? LINKED : PRIVATE, NULL};
    for (size_t head = 0; head < p->count; ++head) {
        MirBlock *b = p->queue[head].block;
        unsigned state = p->queue[head].state;
        const MirInst *link = p->queue[head].link;
        Vec *events = &p->events[b->id];
        bool done = false, before = !head, completed = false;
        for (size_t k = 0; k < events->len; ++k) {
            Event *e = vecAt(events, k);
            if (before) {
                if (e->action == CREATE) before = false;
                continue;
            }
            switch (e->action) {
            case UNRELATED: case INDEXED: break;
            case CREATE:
                /* Once an older instance has been linked into another
                 * object, a write to the next instance cannot repair it. */
                if (state == PRIVATE) done = true;
                else state = EARLIER;
                break;
            case LINK:
                if (e->inst->place.kind != MP_LOCAL) link = e->inst;
                if (state == PRIVATE) state = LINKED;
                break;
            case WRITE: done = state != EARLIER && covers(e->part, part); break;
            case FILLED:
                /* The loop body still observes only writes performed so far. */
                if (state != EARLIER && e->part->depth <= part->depth && overlaps(e->part, part))
                    completed = true;
                break;
            case READ:
                if (overlaps(e->part, part) && (state == EARLIER || !currentWrite(e->prior, part)))
                    return e->inst;
                break;
            case EXPOSE: return e->inst;
            case EXPOSE_PARENT:
                if (state != PRIVATE) return e->inst == p->slot && link ? link : e->inst;
                break;
            }
            if (done) break;
        }
        if (done || p->control[b->id].stop) continue;
        schedule(p, b->yes, state, link);
        if (!completed) schedule(p, b->no, state, link);
    }
    return NULL;
}

/** @brief Refine only observed projections and one representative per remaining sibling group. */
static const Part *missing(Proof *p, Part *part, const MirInst **failure) {
    if (!part->whole && !(p->local && part == &p->root) && !required(p, part->type)) return NULL;
    MirModule *m = p->a->moduleIR;
    const MirRecord *r = mirRecord(m, part->type);
    const MirType *t = mirType(m, part->type);
    /* Counters can cover individual fields in separate passes. Materialize
     * those fields for observed elements and one representative of the rest. */
    if (!part->whole && part->parent && part->parent->pattern && !part->key && part->index >= 0)
        for (Part *f = part->parent->pattern->children; f; f = f->next)
            if (f->key) project(p, part, f->key, -1);
    if (!part->whole && (part->children || part == &p->root) &&
        ((r && !r->nominalWrapper) || t->kind == MT_ARRAY)) {
        size_t count = 0;
        for (Part *child = part->children; child; child = child->next) {
            if (!child->key && child->index < 0) continue; /* One wildcard cannot initialize an index. */
            const Part *bad = missing(p, child, failure);
            if (bad) return bad;
            count++;
        }
        if (r) {
            for (size_t k = 0; k < r->count; ++k) {
                bool explicit = p->local && part == &p->root && p->slot->data.required &&
                                p->slot->data.required[k];
                if (!explicit && !required(p, r->fields[k].type)) continue;
                Part *v = part->children;
                while (v && strcmp(r->fields[k].name, v->key)) v = v->next;
                if (!v) return missing(p, project(p, part, r->fields[k].name, -1), failure);
            }
        } else if (count < (size_t)t->length) {
            int64_t index = 0;
            for (;;) {
                Part *v = part->children;
                while (v && v->index != index) v = v->next;
                if (!v) break;
                ++index;
            }
            return missing(p, project(p, part, NULL, index), failure);
        }
        return NULL;
    }
    *failure = firstUse(p, part);
    return *failure ? part : NULL;
}

/** @brief Render the shortest unresolved component only when emitting a diagnostic. */
static const char *pathName(Proof *p, const Part *part) {
    if (!part->parent) {
        if (p->key) {
            Vec *bindings = &p->a->origins->bindings;
            for (size_t k = 0; k < bindings->len; ++k) {
                const MirBindingOrigin *v = vecAt(bindings, k);
                if (v->body == p->fn->id && !strcmp(v->key, p->key)) return v->spelling;
            }
            return p->key;
        }
        const MirType *t = mirType(p->a->moduleIR, p->root.type);
        return t->kind == MT_RECORD && t->name ? t->name : "allocated value";
    }
    const char *base = pathName(p, part->parent);
    Arena *a = p->a->moduleIR->arena;
    return part->key ? arenaPrintf(a, "%s.%s", base, part->key) :
                       arenaPrintf(a, "%s[%lld]", base, (long long)part->index);
}

/** @brief Find single-definition pointer bindings without mutable access to their slots. */
static void identify(Proof *p) {
    vecInit(&p->aliases, &p->scratch, sizeof(Alias));
    for (size_t j = 0; j < p->fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&p->fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            if (i->place.kind != MP_LOCAL || (i->opcode != MIR_STORE && i->opcode != MIR_ADDR)) continue;
            const MirType *t = mirType(p->a->moduleIR, i->typeId);
            if (!t || t->kind != MT_REF) continue;
            if (p->local && (i->uid >= p->a->origins->uses.len ||
                ((MirUseOrigin *)vecAt(&p->a->origins->uses, i->uid))->store != MIR_USE_INTERNAL)) continue;
            Alias *v = aliasOf(p, i->place.key);
            if (v) v->stable = false;
            else *(Alias *)vecPush(&p->aliases) = (Alias){.key = i->place.key, .value = i->value,
                .stable = i->opcode == MIR_STORE && i->declaration};
        }
    }
    if (p->local) return;
    for (size_t k = 0; k < p->aliases.len; ++k) {
        Alias *v = vecAt(&p->aliases, k);
        if (*v->key != '$' && resolve(p, v->value, false).part == &p->root) {
            p->key = v->key;
            break;
        }
    }
}

/** @brief Follow each historical edge once without extending the shared analysis cache. */
static void containers(Proof *p) {
    const MirFacts *f = p->facts;
    typedef struct Parent { size_t id; struct Parent *next; } Parent;
    Parent **parents = arenaAllocZero(&p->scratch, f->siteCount * sizeof *parents);
    for (size_t k = 0; k < f->siteCount; ++k) {
        for (MirSet s = f->writes[k]; s; s = s->rest) {
            Parent *v = arenaAlloc(&p->scratch, sizeof *v);
            *v = (Parent){k, parents[s->id]};
            parents[s->id] = v;
        }
    }
    size_t *queue = arenaAlloc(&p->scratch, f->siteCount * sizeof *queue);
    size_t count = 1;
    queue[0] = p->site;
    p->reachable = arenaAllocZero(&p->scratch, f->siteCount);
    p->reachable[p->site] = 1;
    for (size_t j = 0; j < count; ++j) {
        for (Parent *v = parents[queue[j]]; v; v = v->next) {
            if (p->reachable[v->id]) continue;
            p->reachable[v->id] = 1;
            queue[count++] = v->id;
        }
    }
}

/** @brief Check one reserved binding or allocation independently and retain its first failure. */
bool mirCheckInitialization(MirAnalyses *a, MirBody *fn, MirBlock *start, MirInst *site, MirActivity *out) {
    Proof p = {.a = a, .fn = fn, .start = start, .slot = site, .local = site->opcode == MIR_RESERVE};
    if (p.local) {
        out->reserved++;
        unsigned flags = mirValueObligations(a->moduleIR, site->typeId).effective;
        if (flags & MIR_VALUE_RELEASE) return true; /* Lifetime and initialization are checked together. */
        p.key = site->place.key;
        p.root.type = site->typeId;
        p.root.whole = (flags & ~MIR_VALUE_EMPTY) != 0;
    } else {
        /* Counted arrays, boxed payloads and upgrades have separate contracts.
         * A full typed store immediately after allocation leaves no observation
         * point before initialization, even when the type needs a constructor. */
        if (site->inputs.len || site->data.payload || site->data.upgrade) return true;
        const MirType *ref = mirType(a->moduleIR, site->typeId);
        if (!ref || ref->kind != MT_REF || !mirNeedsInit(a->moduleIR, ref->element)) return true;
        if (site->id + 1 < start->code.len) {
            MirInst *next = *(MirInst **)vecAt(&start->code, site->id + 1);
            if (next->opcode == MIR_STORE && next->place.kind == MP_DEREF && next->place.base == site)
                return true;
        }
        p.root.type = ref->element;
    }
    const MirBlockControl *control = p.control = mirControl(a, fn->id)->blocks;
    if (!control[start->id].reached || (control[start->id].stop && control[start->id].stop->id <= site->id))
        return true;
    if (!p.local) {
        out->reserved++;
        p.facts = mirFacts(a, fn->id);
        const MirProvenance *value = mirProvenance(a, site->uid);
        if (p.facts->limit || !value || !mirSingle(value->sources)) {
            out->failure = out->reservation = site;
            out->blocked = "cannot verify initialization of this allocation";
            return false;
        }
        p.site = value->sources->id;
    }
    arenaInit(&p.scratch, 4096);
    size_t n = fn->blocks.len;
    p.events = arenaAlloc(&p.scratch, n * sizeof *p.events);
    p.seen = arenaAlloc(&p.scratch, n);
    p.queue = arenaAlloc(&p.scratch, (3 * n + 1) * sizeof *p.queue);
    identify(&p);
    if (!p.local) containers(&p);
    for (size_t j = 0; j < n; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        vecInit(&p.events[j], &p.scratch, sizeof(Event));
        if (!control[j].reached) continue;
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            observe(&p, b, i);
            if (i == control[j].stop) break;
        }
        if (control[j].stop || !b->value) continue;
        Action use = exposure(&p, b->value);
        if (use) publish(&p, b, b->value, b->value, use);
    }
    /* An existing local container may already be reachable from a
     * caller-owned object when a pending reference is installed in it.
     * Keep this fact separate for each normal exit. */
    const MirRegions *regions = p.local ? NULL : mirRegions(a, fn->id);
    for (size_t k = 0; regions && k < p.facts->exitCount; ++k) {
        if (!regions->exits[k].viaParams[p.site]) continue;
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, p.facts->exits[k].blockId);
        record(&p, b, site, &p.root, EXPOSE_PARENT);
    }
    if (p.indexedWrites && !p.root.whole) proveFills(&p);
    const MirInst *failure = NULL;
    const Part *bad = missing(&p, &p.root, &failure);
    if (bad) {
        out->failure = failure;
        out->reservation = site;
        out->blocked = arenaPrintf(a->moduleIR->arena, "L%d: use before initialization of %s",
                                   mirLine(a->origins, failure->uid), pathName(&p, bad));
    }
    bool valid = !bad;
    arenaReset(&p.scratch);
    return valid;
}
