/* The **type graph**: a sound, type-level reachability / acyclicity analysis over one
 * compilation unit.
 *
 * Why it exists. The region-acyclicity criterion (`planFnAcyclic`, computed by
 * `computeFnAcyclic` in `check_top.c`) answers "can the heap-reference graph this function
 * builds have a back edge?" per write site. Before this file the only accepted reasons were
 * "null", "freshly allocated in this frame" and "strictly younger layer" plus "a call whose
 * callee is acyclic and returns a fresh allocation" (`SR_*` in `check_internal.h`). A store of
 * a value that was merely *copied* out of another slot -- a factory result kept in a local, a
 * node handed through a helper, an element read back from a container -- had no reason it could
 * offer, so the whole unit fell to the sweep tier even when the types involved make a cycle
 * **impossible**.
 *
 * The fact that decides it is a property of the types, not of the dataflow: build the directed
 * graph whose nodes are the unit's types and whose edge "A -> B" says *a value of type A can
 * hold a managed reference to an object of type B* (directly, or through embedded structs,
 * enums, arrays, slices). Then
 *
 *   writing a value of type B into an object of type A can close a cycle  <=>  B may reach A.
 *
 * The store adds exactly one object-graph edge (A -> B); every new cycle must use it, so it must
 * contain a path B -> ... -> A. The type graph over-approximates the object graph (every object
 * graph edge is an instance of a type graph edge), so "B does not reach A in the type graph"
 * proves "no cycle can be closed by this store" -- that is `planTypeGraphSlotMayReach`.
 *
 * **Soundness direction.** Every unknown is answered "may reach": `any`, `dyn`, bare function
 * pointers, unresolved/error types, type parameters, the compiler-synthesized concurrency
 * markers (`task`/`chan`/`shared`/`snapshot`, declared `struct X<T> { unit: bool }` while the real
 * handle lives in the runtime) and coroutine frames are an **opaque cyclic sink** -- a node that
 * may hold a reference to anything, itself included. A query that walks into one answers true, a
 * recursion/depth overflow answers true, and a type whose declaration cannot be found answers
 * true. The failure direction is therefore "keep the sweep tier", never "switch the sweep off on
 * a shape that needs it".
 *
 * Storage. The graph is not materialised: `Type` is interned and the type table grows lazily
 * (generic instances are built while the bodies are checked and again while code is generated),
 * so a snapshot taken once would be stale. Every query is a breadth-first walk over the type
 * table instead, with scratch arrays reused across queries. The units this compiler sees hold
 * tens to a few hundred types, so a walk per query is cheaper than an index that would have to be
 * invalidated. `planTypeGraphInit` only records the table.
 */
#include "plan.h"
#include "typelayer.h"

#include <stdlib.h>
#include <string.h>

/** Maximum nesting the value walk follows before it answers conservatively. */
#define TYG_DEPTH_MAX 64
/** Maximum number of types one query may visit before it answers conservatively. */
#define TYG_VISIT_MAX 8192u

/** The type table of the unit being analysed; NULL until `planTypeGraphInit` runs. */
static TypeTable *tygTT;

/** One growable `Type *` array (a work queue, a visit list, or one expansion's targets). */
typedef struct { Type **v; size_t n, cap; } TyGList;

/** The query in flight: the FIFO that is also the visited set. */
static TyGList tygQueue;
/** Scratch for one node expansion; never live across a recursive query. */
static TyGList tygExp;
/** Scratch for the slot expansion of `planTypeGraphSlotMayReach`; survives the inner queries. */
static TyGList tygSlot;

/** @brief Drop a list's contents but keep its storage. */
static void tygReset(TyGList *l) { l->n = 0; }

/**
 * @brief Append one type to a list.
 *
 * An allocation failure drops the element: that shortens the walk, which can only make an answer
 * more conservative ("may reach"), never less.
 *
 * @param l  The list.
 * @param t  The type to append.
 */
static void tygPush(TyGList *l, Type *t) {
    if (l->n == l->cap) {
        size_t want = l->cap ? l->cap * 2 : 16;
        Type **grown = (Type **)realloc(l->v, want * sizeof *grown);
        if (!grown) return;
        l->v = grown;
        l->cap = want;
    }
    l->v[l->n++] = t;
}

/**
 * @brief Is this type an **opaque cyclic sink**: a node that may hold a reference to anything,
 *        itself included?
 *
 * The set is the whole "the analysis cannot see through this" family: the dynamic value (`any`),
 * the trait object (`dyn`), a bare function pointer (its environment is a separate object the
 * type does not name), a type parameter, a failed or unresolved type, and the compiler-synthesized
 * concurrency markers -- their declared field says nothing about what the runtime handle reaches.
 * A struct whose declaration cannot be found is opaque too: no declaration means no field list,
 * and a missing field list is not a proof of "no reference".
 *
 * @param t  Type.
 * @return   true when the analysis must assume this type can reach anything.
 */
static bool tygOpaque(Type *t) {
    if (!t) return true;
    switch (t->kind) {
    case TY_VALUE: case TY_NEVER: case TY_VOID: case TY_BUILTIN: return false;
    case TY_ANY: case TY_DYN: case TY_FN: case TY_PARAM:
    case TY_ERROR: case TY_UNRESOLVED:
        return true;
    case TY_REF: return false;           /* the handle itself holds only the pointee */
    case TY_ARRAY: return tygOpaque(t->inner);
    case TY_STRUCT: case TY_GENERIC: case TY_ENUM: break;
    }
    StructDef *sd = structOf(t);
    if (!sd) return true;
    const char *nm = plateDeclTail(sd->name);
    if (nm && (strcmp(nm, "task") == 0 || strcmp(nm, "chan") == 0 ||
               strcmp(nm, "shared") == 0 || strcmp(nm, "snapshot") == 0 ||
               strcmp(nm, "coroutine") == 0 || strcmp(nm, "nursery") == 0))
        return true;
    return false;
}

/**
 * @brief The payload type of variant `v`, position `k`, with the enum instance's arguments
 *        substituted.
 *
 * The same substitution the checker's `payloadType` makes; repeated here because the type graph
 * sits at the plan layer and may not include the checker's private header.
 *
 * @param et  The enum type (a generic instance carries its arguments).
 * @param v   Variant definition.
 * @param k   Payload index, from 0.
 * @return    The payload type.
 */
static Type *tygPayload(Type *et, Variant *v, size_t k) {
    Type *pt = *(Type **)vecAt(&v->types, k);
    if (et && et->kind == TY_ENUM && et->edef && et->edef->typeParams.len > 0 &&
        et->targs.len == et->edef->typeParams.len)
        pt = ttSubstitute(tygTT, pt, &et->edef->typeParams, &et->targs);
    return pt;
}

static void tygTargetsOf(Type *t, int depth, TyGList *out, bool *opaque);

/**
 * @brief Collect the types a **value** of type `t` can hold a managed reference to, one hop out.
 *
 * "One hop" is one object-graph edge: a `ref B` / `?mut ref B` field is the edge `-> B`;
 * an aggregate stored **by value** (`[N]X`, an enum payload, a nested struct, a view) is not an
 * object of its own, so its parts are flattened into the enclosing type's edges. That is exactly
 * the relation the cycle argument needs: a single object of type `A` can point at a `B` iff one
 * of its reference-typed parts does, and a by-value part is part of that same object.
 *
 * @param t       Type of the value.
 * @param depth   Nesting depth (past `TYG_DEPTH_MAX` the answer becomes conservative).
 * @param out     Receives the edge targets.
 * @param opaque  Out: set when some part of the value is an opaque sink.
 */
static void tygTargetsOf(Type *t, int depth, TyGList *out, bool *opaque) {
    if (!t || *opaque) return;
    if (depth > TYG_DEPTH_MAX) { *opaque = true; return; }
    switch (t->kind) {
    case TY_VALUE: case TY_NEVER: case TY_VOID: case TY_BUILTIN:
        return;
    case TY_REF:
        if (t->inner) tygPush(out, t->inner);
        else *opaque = true;
        return;
    case TY_ARRAY:
        tygTargetsOf(t->inner, depth + 1, out, opaque);
        return;
    case TY_ENUM: {
        if (!t->edef) { *opaque = true; return; }
        for (size_t v = 0; v < t->edef->variants.len; v++) {
            Variant *va = *(Variant **)vecAt(&t->edef->variants, v);
            for (size_t i = 0; i < va->types.len; i++)
                tygTargetsOf(tygPayload(t, va, i), depth + 1, out, opaque);
        }
        return;
    }
    case TY_STRUCT: case TY_GENERIC: break;
    case TY_ANY: case TY_DYN: case TY_FN: case TY_PARAM: case TY_ERROR: case TY_UNRESOLVED:
        *opaque = true;
        return;
    }
    if (tygOpaque(t)) { *opaque = true; return; }
    StructDef *sd = structOf(t);
    if (!sd) { *opaque = true; return; }
    Vec *sp = NULL, *sa = NULL;
    if (t->kind == TY_GENERIC && t->targs.len == sd->typeParams.len) { sp = &sd->typeParams; sa = &t->targs; }
    for (size_t i = 0; i < sd->fields.len; i++) {
        Type *ft = (*(FieldDef **)vecAt(&sd->fields, i))->type;
        tygTargetsOf(ttSubstitute(tygTT, ft, sp, sa), depth + 1, out, opaque);
    }
}

/**
 * @brief Expand one node of the graph: every type its objects can point at.
 *
 * @param t       Node.
 * @param opaque  Out: set when the node itself, or something it embeds, is an opaque sink.
 */
static void tygExpand(Type *t, bool *opaque) {
    tygReset(&tygExp);
    if (tygOpaque(t)) { *opaque = true; return; }
    tygTargetsOf(t, 0, &tygExp, opaque);
}

/**
 * @brief Record the unit's type table. Call once, before any body is checked.
 *
 * @param tt  The type table of this compilation.
 */
void planTypeGraphInit(TypeTable *tt) {
    tygTT = tt;
    tygReset(&tygQueue);
    tygReset(&tygExp);
    tygReset(&tygSlot);
}

/**
 * @brief Tell whether a value of type `from` can reach an object of type `to`.
 *
 * The walk follows the type graph from `from`, treating every opaque sink as "reaches
 * everything": an unknown handle may point back at `to`, so the walk stops and answers true.
 * Answering true is always safe; the analysis uses the false answer as a **proof** that no
 * reference path from `from` to `to` exists.
 *
 * @param from  Source type.
 * @param to    Target type.
 * @return      true when a path may exist (conservative when anything is unknown).
 */
bool planTypeGraphMayReach(Type *from, Type *to) {
    if (!tygTT || !from || !to) return true;          /* no graph / unknown: conservative */
    if (from == to) return true;
    tygReset(&tygQueue);
    tygPush(&tygQueue, from);
    for (size_t head = 0; head < tygQueue.n; head++) {
        if (tygQueue.n > TYG_VISIT_MAX) return true;   /* too big to be sure: conservative */
        bool opaque = false;
        tygExpand(tygQueue.v[head], &opaque);
        if (opaque) return true;
        for (size_t i = 0; i < tygExp.n; i++) {
            Type *nx = tygExp.v[i];
            if (!nx || nx == to) return true;
            bool seen = false;
            for (size_t k = 0; k < tygQueue.n; k++) if (tygQueue.v[k] == nx) { seen = true; break; }
            if (!seen) tygPush(&tygQueue, nx);
        }
    }
    return false;
}

/**
 * @brief Tell whether a **store into a slot of type `slot`** can close a cycle in an object of
 *        type `host`.
 *
 * This is the rule the acyclicity criterion reads (`noteAcyclicStore` in `check_stmt.c`): the
 * store adds the single object-graph edge `host -> X` for every type `X` the slot can hold, so a
 * cycle appears only when some such `X` can reach `host` again. The slot type is a sound upper
 * bound for the value written into it (extC types are nominal, so nothing wider can be assigned).
 *
 * A slot whose type mentions a type parameter cannot be bounded and answers "may close a cycle".
 *
 * @param slot  Static type of the destination slot.
 * @param host  Type of the object that owns the slot.
 * @return      true when the store may close a cycle (the conservative answer for anything
 *              unknown).
 */
bool planTypeGraphSlotMayReach(Type *slot, Type *host) {
    if (!tygTT || !slot || !host) return true;
    if (mentionsParam(slot) || mentionsParam(host)) return true;
    bool opaque = false;
    tygReset(&tygSlot);
    tygTargetsOf(slot, 0, &tygSlot, &opaque);
    if (opaque) return true;
    for (size_t i = 0; i < tygSlot.n; i++)
        if (planTypeGraphMayReach(tygSlot.v[i], host)) return true;
    return false;
}

/**
 * @brief Is this type **type-acyclic**: it can neither reach itself nor reach an opaque sink?
 *
 * Used by the per-region mixed specialization: a region whose every allocated type is
 * type-acyclic cannot hold a reference cycle, so cyclic machinery on it is pure overhead.
 *
 * @param t  Type.
 * @return   true when no cycle can involve this type.
 */
bool planTypeGraphAcyclic(Type *t) {
    if (!tygTT || !t) return false;
    if (tygOpaque(t)) return false;
    if (mentionsParam(t)) return false;
    /* The answers cannot come from `planTypeGraphMayReach(t, t)`: that function returns true at
     * once for `from == to` (a value of a type trivially "reaches" that type), which is the right
     * reading for a *path* question and the wrong one for this question. Acyclicity asks whether
     * some **field path** of length >= 1 leads back, so the walk starts at the targets of `t`. */
    bool opaque = false;
    tygReset(&tygSlot);
    tygTargetsOf(t, 0, &tygSlot, &opaque);
    if (opaque) return false;
    for (size_t i = 0; i < tygSlot.n; i++) {
        Type *nx = tygSlot.v[i];
        if (!nx) return false;
        if (nx == t || planTypeGraphMayReach(nx, t)) return false;
    }
    return true;
}

/**
 * @brief Tell whether a type is an opaque cyclic sink (the conservative reading of "unknown").
 *
 * Exposed so diagnostics can say *why* a type was rejected instead of only that it was.
 *
 * @param t  Type.
 * @return   true when the analysis treats the type as able to reach anything.
 */
bool planTypeGraphOpaque(Type *t) { return tygOpaque(t); }

/**
 * @brief Has the type graph been initialised for this compilation?
 *
 * @return true after `planTypeGraphInit`.
 */
bool planTypeGraphReady(void) { return tygTT != NULL; }
