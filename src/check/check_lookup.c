/**
 * @file check_lookup.c
 * @brief Name lookup and non-null narrowing for `?ref T`.
 *
 * Resolving a name to a binding lives here, together with the facts a comparison against
 * null establishes and the small predicates the rest of the checker is built from.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dbg.h"
#include "check_internal.h"
#include "plan.h"          /* the plan side: "is this an instance" is a plan question */

/* One recursion cap for the type walkers below: an enum may hold **itself**
 * (`type list = | cons(i64, list) | nil`), and such a walk would not terminate. Past the
 * cap each walker answers conservatively. */
#define ZERO_VALUE_DEPTH_LIMIT 64

/* ----------------------------------------------- non-null narrowing for `?ref T` */

/** @brief Check the outer place as declared. Any base needed to reach
 * it still needs a valid proof, e.g. the receiver in `ptr.field == null`. */
Type *ckDeclaredSlot(Checker *c, Expr *place) {
    Expr *saved = c->declaredSlot;
    c->declaredSlot = place;
    Type *type = checkExpr(c, place);
    c->declaredSlot = saved;
    return type;
}

/* The table is append-only within a lexical prefix. Writes leave tombstones.
 * For an incoming proof there are two possible transfers on each path:
 * preserve it or kill it. A guard in the loop supplies a new proof instead.
 * Record only reads which actually need the incoming one. Checking all backedges
 * then discharges the induction step without type-checking the body twice. */
typedef struct {
    const char *key;
    Expr *read;
    bool lostOnBackedge;
    bool lostOnExit;
    bool inheritsOnExit;
} LoopEvidence;

typedef struct NarrowLoop {
    struct NarrowLoop *parent;
    size_t entrySize;
    int line;
    LoopEvidence slots[];
} NarrowLoop;

/** @brief Prefer a proof established in the current iteration over an inherited one. */
static size_t latestFact(Checker *c, const char *key) {
    if (key) {
        for (size_t i = c->narrow.len; i; --i) {
            const char *fact = *(const char **)vecAt(&c->narrow, i - 1);
            if (fact && !strcmp(fact, key)) return i - 1;
        }
    }
    return SIZE_MAX;
}

/** @brief A nested loop can depend on a proof carried by any of its enclosing loops. */
bool ckNarrowRead(Checker *c, const char *key, Expr *site) {
    size_t index = latestFact(c, key);
    if (index == SIZE_MAX) return false;
    if (!c->narrowDead) {
        for (NarrowLoop *loop = c->narrowLoop; loop && index < loop->entrySize; loop = loop->parent) {
            if (!loop->slots[index].read) loop->slots[index].read = site;
        }
    }
    return true;
}

/** @brief Do no additional allocation for loops entered without narrowing facts. */
void ckNarrowBeginLoop(Checker *c, int line) {
    size_t n = c->narrow.len;
    if (!n) return;
    NarrowLoop *loop = arenaAllocZero(c->arena, sizeof *loop + n * sizeof *loop->slots);
    loop->entrySize = n;
    loop->line = line;
    loop->parent = c->narrowLoop;
    for (size_t i = 0; i < n; ++i) loop->slots[i].key = *(const char **)vecAt(&c->narrow, i);
    c->narrowLoop = loop;
}

/** @brief Only continue and normal completion can invalidate a later iteration.
 * A break matters at the exit and a return contributes to neither set. */
void ckNarrowEdge(Checker *c, bool repeat) {
    NarrowLoop *loop = c->narrowLoop;
    if (!loop || c->narrowDead) return;
    for (size_t i = 0; i < loop->entrySize; ++i) {
        LoopEvidence *ev = &loop->slots[i];
        if (!ev->key) continue;
        if (repeat && *(const char **)vecAt(&c->narrow, i)) continue;
        size_t idx = latestFact(c, ev->key);
        if (idx == SIZE_MAX) {
            if (repeat) ev->lostOnBackedge = true;
            else ev->lostOnExit = true;
        } else if (!repeat && idx < loop->entrySize) {
            ev->inheritsOnExit = true;
        }
    }
}

/** @brief An exit reached after a backedge must also allow for its invalidations. */
void ckNarrowEndLoop(Checker *c) {
    NarrowLoop *loop = c->narrowLoop;
    if (!loop) return;
    c->narrowLoop = loop->parent;
    c->narrow.len = loop->entrySize;
    for (size_t i = 0; i < loop->entrySize; ++i) {
        LoopEvidence *ev = &loop->slots[i];
        if (ev->lostOnBackedge && ev->read) {
            /* Diagnose the same source read just once, at the innermost
             * loop that fails to keep the proof. */
            for (NarrowLoop *outer = loop->parent; outer && i < outer->entrySize; outer = outer->parent)
                if (outer->slots[i].read == ev->read) outer->slots[i].read = NULL;
            const char *hint = arenaPrintf(c->arena,
                "A path back to the loop on line %d can invalidate the earlier null check. "
                "Check this reference again in the loop condition or before this use.", loop->line);
            ckErrorAt(c, ev->read->line, ev->read->span, hint,
                      "this nullable reference may be null on a later loop iteration");
        }
        bool lost = ev->lostOnExit || (ev->inheritsOnExit && ev->lostOnBackedge);
        *(const char **)vecAt(&c->narrow, i) = lost ? NULL : ev->key;
    }
}

/**
 * @brief Tell whether a generated name is proven non-null at the current point.
 *
 * The proof follows the binding rather than the name written in the source, so the query
 * uses the binding's generated C name.
 *
 * @param c      Checker; the proof table lives inside it.
 * @param cname  Generated C name of the binding.
 * @return       True while the proof still holds; false when `cname` is NULL or the
 *               binding was never proven.
 */
bool isNarrowed(Checker *c, const char *cname) {
    return latestFact(c, cname) != SIZE_MAX;
}

/**
 * @brief Record that a binding is proven non-null at the current point.
 *
 * The generated C name is recorded, not the source name, because narrowing follows the
 * binding. A new guard inside a loop is independent of the entry proof.
 *
 * @param c      Checker.
 * @param cname  Generated C name of the binding; NULL is ignored.
 */
void pushNarrow(Checker *c, const char *cname) {
    if (!cname) return;
    size_t index = latestFact(c, cname);
    if (index != SIZE_MAX && (!c->narrowLoop || index >= c->narrowLoop->entrySize)) return;
    *(const char **)vecPush(&c->narrow) = cname;
}

/**
 * @brief Drop the non-null proofs of a binding and of the paths prefixed by it.
 *
 * Retain the positions of unrelated facts and all active scope watermarks.
 * A later guard can append fresh evidence for the same binding.
 *
 * @param c      Checker.
 * @param cname  Generated C name of the binding; NULL is ignored.
 * @param fieldsOnly  Keep the pointer slot when only its pointee can change.
 */
static void revoke(Checker *c, const char *cname, bool fieldsOnly) {
    if (!cname || !c->narrow.len) return;
    size_t n = strlen(cname);
    for (size_t i = 0; i < c->narrow.len; i++) {
        const char **slot = vecAt(&c->narrow, i);
        const char *k = *slot;
        if (k && !strncmp(k, cname, n) && (k[n] == '.' || (!fieldsOnly && !k[n])))
            *slot = NULL;
    }
}

/** @brief Revoke a binding and any facts about its fields. */
void unNarrow(Checker *c, const char *cname) {
    revoke(c, cname, false);
}

/** @brief The only tracked field paths have one projection from a local. */
void ckNarrowWrite(Checker *c, Expr *place) {
    if (!place || !c->narrow.len) return;
    if (place->kind == EX_IDENT) unNarrow(c, planCName(place));
    if (place->kind == EX_FIELD && place->u.field.obj->kind == EX_IDENT) {
        const char *root = planCName(place->u.field.obj);
        if (root) unNarrow(c, arenaPrintf(c->arena, "%s.%s", root, place->u.field.name));
    }
}

/** @brief Implicit receiver borrows and explicit references both grant writes.
 * Passing a pointer by value leaves the pointer slot itself unchanged. */
void ckNarrowBorrow(Checker *c, Expr *arg) {
    if (!c->narrow.len || !arg) return;
    if (arg->kind == EX_IDENT && arg->type && arg->type->kind == TY_REF)
        revoke(c, planCName(arg), true);
    else ckNarrowWrite(c, arg->kind == EX_REF ? arg->u.ref.operand : arg);
}

/** @brief Branch-local facts are appended after the saved prefix. */
NarrowFork ckNarrowFork(Checker *c) {
    NarrowFork split = {.factCount = c->narrow.len};
    if (split.factCount) {
        size_t bytes = split.factCount * sizeof *split.facts;
        split.facts = arenaAlloc(c->arena, bytes);
        memcpy(split.facts, c->narrow.data, bytes);
    }
    return split;
}

/** @brief A terminating arm does not limit the facts on the other path. */
void ckNarrowElse(Checker *c, NarrowFork split, bool firstContinues) {
    c->narrow.len = split.factCount;
    for (size_t i = 0; i < split.factCount; ++i) {
        const char **slot = vecAt(&c->narrow, i);
        const char *incoming = split.facts[i];
        if (firstContinues) split.facts[i] = *slot;
        *slot = incoming;
    }
}

/** @brief Intersect the surviving incoming facts at a branch join. */
void ckNarrowJoin(Checker *c, NarrowFork split, bool secondContinues) {
    c->narrow.len = split.factCount;
    for (size_t i = 0; i < split.factCount; ++i) {
        const char **slot = vecAt(&c->narrow, i);
        if (!secondContinues || !split.facts[i]) *slot = split.facts[i];
    }
}

/** @brief Match arms all see the same incoming facts. Intersect the continuing exits. */
void ckNarrowArm(Checker *c, NarrowFork entry, NarrowFork *joined, bool normal) {
    if (!entry.factCount) return;
    c->narrow.len = entry.factCount;
    if (normal) {
        if (!joined->factCount) *joined = ckNarrowFork(c);
        else {
            for (size_t i = 0; i < entry.factCount; ++i)
                if (!*(const char **)vecAt(&c->narrow, i)) joined->facts[i] = NULL;
        }
    }
    memcpy(c->narrow.data, entry.facts, entry.factCount * sizeof *entry.facts);
}

/**
 * @brief Return the binding name a condition proves non-null.
 *
 * `p != null` holds in the true arm and `p == null` in the false arm; the latter is what
 * turns `if p == null { return }` into a guard. The field path `h.p` holds only when the
 * root is a local whose address was never taken, since otherwise an alias could change it.
 *
 * @param c         Checker.
 * @param cond      Condition expression to examine.
 * @param whenTrue  Out parameter: true when the proof holds in the true arm, false when it
 *                  holds in the false arm.
 * @return          The binding's generated C name, or the field-path key `root.field`;
 *                  NULL when the condition proves nothing.
 */
const char *narrowTarget(Checker *c, Expr *cond, bool *whenTrue) {
    if (!cond || cond->kind != EX_BIN) return NULL;
    const char *op = cond->u.bin.op;
    if (!isEqualityOp(op)) return NULL;
    Expr *var = NULL;
    if (cond->u.bin.right->kind == EX_NULL)      var = cond->u.bin.left;
    else if (cond->u.bin.left->kind == EX_NULL)  var = cond->u.bin.right;
    else return NULL;
    /* Path narrowing, `if h.p != null { ... }`, restricted to the sound case: the root
     * has to be a local whose address was never taken, because then no alias can change
     * its fields and the fact "h.p is not null" stays true.
     *
     * A parameter cannot be the root, since the caller may hold an alias or another
     * `mut ref` to the same object, and neither can a binding whose address was taken.
     * This is the same alias restriction that the depth bookkeeping relies on. */
    if (var && var->kind == EX_FIELD && var->u.field.obj->kind == EX_IDENT) {
        Sym *rs = lookup(c, var->u.field.obj->u.ident.name);
        if (!rs || !rs->type || rs->depth < 1 || rs->addressed) return NULL;
        if (!var->type || var->type->kind != TY_REF || !var->type->nullable) return NULL;
        size_t kn = strlen(rs->cname) + strlen(var->u.field.name) + 2;
        char *key = (char *)arenaAlloc(c->arena, kn);
        snprintf(key, kn, "%s.%s", rs->cname, var->u.field.name);
        *whenTrue = (strcmp(op, "!=") == 0);
        return key;
    }
    if (!var || var->kind != EX_IDENT) return NULL;
    Sym *sy = lookup(c, var->u.ident.name);
    if (!sy || !sy->type || sy->type->kind != TY_REF || !sy->type->nullable) return NULL;
    *whenTrue = (strcmp(op, "!=") == 0);
    return sy->cname;
}

/**
 * @brief Record every non-null fact a condition can prove.
 *
 * An expression on the right of `&&` can invalidate a fact from its left.
 * Use the checked exit of the conjunction instead of replaying its syntax.
 *
 * @param c     Checker.
 * @param cond  Condition to take facts from; NULL is ignored.
 */
void narrowFactsOf(Checker *c, Expr *cond) {
    if (!cond) return;
    if (cond == c->trueFacts.test) {
        for (size_t i = 0; i < c->trueFacts.factCount; ++i)
            pushNarrow(c, c->trueFacts.facts[i]);
        return;
    }
    bool whenTrue = false;
    const char *tg = narrowTarget(c, cond, &whenTrue);
    if (tg && whenTrue) pushNarrow(c, tg);
}

/**
 * @brief Reject dereferencing a nullable reference without a non-null proof.
 *
 * A nullable reference cannot be dereferenced directly: it must first be compared with null,
 * so the proof lives in the syntax instead of relying on inference.
 *
 * @param c     Checker.
 * @param t     Type being dereferenced.
 * @param node  The expression, for its line number.
 * @param what  Operation being checked, named in the diagnostic.
 * @return      True when `t` is a nullable reference, in which case the error has been
 *              reported; false otherwise.
 */
bool rejectNullableDeref(Checker *c, Type *t, Expr *node, const char *what) {
    if (!t || t->kind != TY_REF || !t->nullable) return false;
    ckError(c, node->line,
            "write `if p != null { ... }` (or `if p == null { return }`) first: inside"
            " that branch the compiler knows it is not null and generates no runtime check",
            "`%s` is a nullable reference (`?ref T`), so %s needs a non-null one",
            typeStr(c, t), what);
    return true;
}

/**
 * @brief Declare a binding in the innermost scope and return it.
 *
 * A reference-typed binding takes its slot's depth as the pointee depth, the conservative
 * answer, which whoever knows the initializer narrows afterwards. The caller is responsible
 * for writing the generated C name back onto the AST.
 *
 * @param c       Checker.
 * @param name    Source name; the generated C name is derived from it.
 * @param t       Declared type.
 * @param mut     True for `var`, false for `let`.
 * @param shadow  Whether a binding of the same name may shadow an existing one in this
 *                scope.
 * @param line    Source line, for diagnostics.
 * @param depth   Lexical depth of the new binding.
 * @return        The new binding; when a same-named `var` is rejected, the binding that
 *                already exists.
 */
Sym *declare(Checker *c, const char *name, Type *t, bool mut,
                    bool shadow, int line, int depth) {
    Scope *top = *(Scope **)vecAt(&c->scopes, c->scopes.len - 1);

    if (!shadow) {
        for (size_t i = 0; i < top->syms.len; i++) {
            Sym *old = *(Sym **)vecAt(&top->syms, i);
            if (strcmp(old->name, name) == 0) {
                ckError(c, line,
                        "`var` declares storage, so two `var`s with the same name in one scope "
                        "is almost always a typo -- write `x = ...` to assign the existing one, "
                        "or `let x = ...` if you really mean a new name",
                        "`%s` is already declared in this scope", name);
                return old;
            }
        }
    }

    Sym *s = (Sym *)arenaAllocZero(c->arena, sizeof(Sym));
    s->name = name;
    s->cname = cNameFor(c, name);
    s->type = t;
    s->mut = mut;
    s->depth = depth;
    /* A reference-typed binding starts with the depth of its slot as the pointee depth,
     * the conservative answer. Whoever knows the initializer narrows this to the real
     * depth afterwards, so `var cur: ?ref node = head` ends up at 0, since the cursor
     * points at something on the caller's side. */
    anSetRefDepth(s, (t && typeContainsRef(c->tt, t)) ? depth : 0);
    /* The default of `minPointee` is "not recorded yet" (-1), not 0: 0 is a strong claim
     * (the value could point at the caller's storage), and using it as the default would
     * require every `(*x).f = v` to be promoted to home. The declaration site and every
     * retarget record it. */
    s->minPointee = -1;
    s->line = line;
    *(Sym **)vecPush(&top->syms) = s;
    return s;
}

/**
 * @brief FNV-1a over a name, for the module-level binding index.
 *
 * @param s  The NUL-terminated name.
 * @return   The hash value.
 */
static size_t nameHash(const char *s) {
    size_t h = 1469598103934665603ull;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ull;
    }
    return h;
}

/**
 * @brief Rebuild the module-level binding index at a new size.
 *
 * `c->globals` is the record of truth; this index is rebuilt from it, and the first declaration of
 * a name wins, matching `lookup`'s linear fallback.
 *
 * @param c    The checker; `gsymSlots` / `gsymCap` / `gsymLen` are replaced.
 * @param cap  The new slot count, a power of two.
 */
static void gsymRehash(Checker *c, size_t cap) {
    Sym **old = c->gsymSlots;
    size_t oldCap = c->gsymCap;
    c->gsymSlots = calloc(cap, sizeof(Sym *));
    if (!c->gsymSlots) {
        fputs("extc: out of memory", stderr);
        fputc(10, stderr);
        exit(1);
    }
    c->gsymCap = cap;
    c->gsymLen = 0;
    for (size_t i = 0; i < oldCap; i++) {
        if (!old[i]) continue;
        size_t j = nameHash(old[i]->name) & (cap - 1);
        while (c->gsymSlots[j]) j = (j + 1) & (cap - 1);
        c->gsymSlots[j] = old[i];
        c->gsymLen++;
    }
    free(old);
}

/**
 * @brief Add a module-level binding to `c->globals` and its index.
 *
 * A name already present is left alone: the first declaration wins, as it did when `lookup` scanned
 * `c->globals` linearly.
 *
 * @param c  Checker.
 * @param s  The binding; must have a name.
 */

void globalsInsert(Checker *c, Sym *s) {
    if (!c || !s || !s->name) return;
    if (c->gsymCap == 0) gsymRehash(c, 512);
    else if ((c->gsymLen + 1) * 10 >= c->gsymCap * 7) gsymRehash(c, c->gsymCap * 2);
    size_t j = nameHash(s->name) & (c->gsymCap - 1);
    while (c->gsymSlots[j]) {
        if (strcmp(c->gsymSlots[j]->name, s->name) == 0) return; /* first declaration wins */
        j = (j + 1) & (c->gsymCap - 1);
    }
    c->gsymSlots[j] = s;
    c->gsymLen++;
}

/**
 * @brief Resolve a binding by name, searching the innermost scope first and module-level
 *        bindings last.
 *
 * A later-declared `let` in the same scope wins, so the scan runs backwards. Module-level
 * bindings are stored separately rather than in a scope of their own, or the function body
 * depth would gain a level for every global.
 *
 * @param c     Checker.
 * @param name  Source name to resolve.
 * @return      The innermost binding with that name; NULL when there is none.
 */
Sym *lookup(Checker *c, const char *name) {
            for (size_t i = c->scopes.len; i-- > 0; ) {
        Scope *s = *(Scope **)vecAt(&c->scopes, i);
        /* Scanned backwards so the newest `let` of the scope wins; the other order would
         * resolve the second `a` of `let a = 1  let a = a + 1` back to the first. */
        for (size_t j = s->syms.len; j-- > 0; ) {
            Sym *sym = *(Sym **)vecAt(&s->syms, j);
            if (strcmp(sym->name, name) == 0) return sym;
        }
    }
    /* Module-level bindings have depth 0 and are deliberately not kept in a scope: a
     * function body computes its depth from the number of open scopes, so a scope for
     * the globals would push every local one level deeper. */
    if (c->gsymCap) {
        size_t j = nameHash(name) & (c->gsymCap - 1);
        while (c->gsymSlots[j]) {
            if (strcmp(c->gsymSlots[j]->name, name) == 0) return c->gsymSlots[j];
            j = (j + 1) & (c->gsymCap - 1);
        }
    }
    /* Fallback scan: only reached for a name the index does not hold, so it cannot cost
     * anything on the hot path, and it keeps lookup correct if a global is ever appended
     * without globalsInsert. */
    for (size_t i = 0; i < c->globals.len; i++) {
        Sym *sym = *(Sym **)vecAt(&c->globals, i);
        if (strcmp(sym->name, name) == 0) return sym;
    }
    return NULL;
}

/* ------------------------------------------------------------------- lookups */

/**
 * @brief Rewrite a mangled function name into the form the user wrote, for diagnostics.
 *
 * The result may point into a static buffer that the next call overwrites. A NULL `name`
 * returns `"?"`; an empty module name (the root module) or a name without a `$` prefix is
 * returned unchanged.
 *
 * `FN(f)` is its diagnostic alias: `FN(f)` expands to
 * `checkFnDisplay(f->name, f->modName)`.
 *
 * @param name     Mangled name; may be NULL.
 * @param modName  Module prefix; empty or NULL in the root module.
 * @return         A display name of the form `mod::fn`; `name` when the buffer is too small.
 */
const char *checkFnDisplay(const char *name, const char *modName) {
    if (!name) return "?";
    if (!modName || !*modName) return name;    /* root module: already the source name */
    const char *d = strchr(name, '$');
    if (!d) return name;                       /* no mangling prefix, as for `extern!` */
    static char buf[512];
    size_t nl = (size_t)(d - name);
    if (nl + 2 + strlen(d + 1) + 1 > sizeof buf) return name;
    memcpy(buf, name, nl);
    buf[nl] = ':'; buf[nl + 1] = ':';
    strcpy(buf + nl + 2, d + 1);
    return buf;
}

/* The checker compacts type procedures before enabling this index. From then
 * on the vector is append-only (instances and worker functions). Count every
 * position, but link only declarations in their original order. */
typedef struct { size_t first, last; } FunctionSlot;
typedef struct FunctionIndex {
    Module *module;
    void *data;
    size_t capacity, indexed;
    FunctionSlot *slots;
    size_t *next;
} FunctionIndex;

/** @brief Locate an exact spelling. Slot links are one-based, with zero for empty. */
static FunctionSlot *functionSlot(FunctionIndex *map, const char *name) {
    size_t mask = map->capacity - 1;
    size_t i = nameHash(name) & mask;
    while (map->slots[i].first) {
        size_t at = map->slots[i].first - 1;
        FuncDef *f = *(FuncDef **)vecAt(&map->module->funcs, at);
        if (!strcmp(f->name, name)) break;
        i = (i + 1) & mask;
    }
    return &map->slots[i];
}

/** @brief Extend the current module's index, rebuilding on a vector replacement or resize. */
void ckIndexFunctions(Checker *c) {
    Vec *v = &c->m->funcs;
    FunctionIndex *map = c->functionIndex;
    if (!map || map->module != c->m || map->data != v->data ||
        v->len < map->indexed || v->len > map->capacity / 2) {
        size_t cap = 16;
        while (v->len > cap / 2) cap *= 2;
        c->functionIndex = map = arenaAllocZero(c->arena, sizeof *map);
        map->module = c->m;
        map->data = v->data;
        map->capacity = cap;
        map->slots = arenaAllocZero(c->arena, cap * sizeof *map->slots);
        map->next = arenaAllocZero(c->arena, cap / 2 * sizeof *map->next);
    }
    while (map->indexed < v->len) {
        size_t index = map->indexed++;
        FuncDef *f = *(FuncDef **)vecAt(v, index);
        /* A global initializer can specialize a template before duplicate
         * checking. Its instance shares the name but declares no new binding.
         * Leave next[index] empty for callers walking the full vector. */
        if (planTemplate(f)) continue;
        FunctionSlot *slot = functionSlot(map, f->name);
        if (slot->last) map->next[slot->last - 1] = index + 1;
        else slot->first = index + 1;
        slot->last = index + 1;
    }
}

/** @brief Enter the declaration chain for a source name. */
size_t ckFirstFunction(Checker *c, const char *name) {
    ckIndexFunctions(c);
    return functionSlot(c->functionIndex, name)->first - 1;
}

/** @brief Continue an existing chain. Empty links decode to SIZE_MAX. */
size_t ckNextFunction(Checker *c, size_t index) {
    return c->functionIndex->next[index] - 1;
}

/**
 * @brief Look up a module-level function by name in the module.
 *
 * Instances of a generic function are not names the program can write, so they are not
 * matched; the template itself can be.
 *
 * @param c     Checker.
 * @param name  Flattened function name.
 * @return      The matching template or plain function; NULL when there is none.
 */
FuncDef *findFunc(Checker *c, const char *name) {
    if (c->functionIndex && c->functionIndex->module == c->m) {
        size_t i = ckFirstFunction(c, name);
        return i == SIZE_MAX ? NULL : *(FuncDef **)vecAt(&c->m->funcs, i);
    }
    for (size_t i = 0; i < c->m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&c->m->funcs, i);
        if (planTemplate(f)) continue;       /* an instance is not a name; the template is */
        if (strcmp(f->name, name) == 0) return f;
    }
    return NULL;
}

/**
 * @brief Tell whether an import has already brought a name into the current module's scope.
 *
 * A wildcard entry covers every public name of that module; a named entry covers only the
 * one it writes. The comparison uses the module-name pairs the loader records, so a `use` in
 * one file does not leak into another. The `opens` table is scanned linearly.
 *
 * @param m         Merged module whose `opens` table the loader filled.
 * @param importer  Module performing the reference; NULL for the root file.
 * @param opened    Module that owns the name.
 * @param what      Name to look for.
 * @return          True when that module brought the name in with `use opened::*` or
 *                  `use opened::{what}`; false otherwise, and false when `m` is NULL.
 */
bool nameBrought(Module *m, const char *importer, const char *opened, const char *what) {
    if (!m) return false;
    for (size_t i = 0; i < m->opens.len; i++) {
        Open *o = (Open *)vecAt(&m->opens, i);
        if (!o->opened || strcmp(o->opened, opened) != 0) continue;
        /* A wildcard entry (no name) covers every public name; a list entry covers the
         * one it names and nothing else. `use mod::{a}` must not make `b` legal, which
         * is the whole reason to list names instead of opening the module. */
        if (o->name && (!what || strcmp(o->name, what) != 0)) continue;
        if (o->importer == NULL && importer == NULL) return true;
        if (o->importer && importer && strcmp(o->importer, importer) == 0) return true;
    }
    return false;
}

/**
 * @brief Report an error when another module's name is used without a module qualifier.
 *
 * The same file, the current module, and the automatically imported prelude are exempt;
 * `use mod::*` or `use mod::{name}` also passes once it has brought the name into the
 * current module's scope. `@private` is still enforced at the declaration, so opening a
 * module is not a way around it.
 *
 * @param c          Checker.
 * @param what       Name being referenced.
 * @param whatMod    Module that owns it.
 * @param home       Lexical module of the unqualified expression, NULL for the root.
 * @param line       Source line for the error.
 */
void requireQualified(Checker *c, const char *what, const char *whatMod, const char *home, int line) {
    if (!whatMod || (home && !strcmp(home, whatMod))) return;
    if (nameBrought(c->m, home, whatMod, what)) return;
    if (!home && !c->curFunc) return;
    const char *help =
        "Write `mod::name` (and `use mod` at the top of the file), or put the module's names in scope"
        " with `use mod::*`. A module's `@private` names are not reachable here at all.";
    ckError(c, line, help, "`%s` belongs to module `%s` -- write `%s::%s`", what, whatMod, whatMod, what);
}

/**
 * @brief Look up a field by name in a struct definition.
 *
 * @param sd    Struct definition to search.
 * @param name  Field name.
 * @param index Optional declaration index on success.
 * @return      The matching field definition; NULL when the name is absent.
 */
FieldDef *findFieldAt(StructDef *sd, const char *name, size_t *index) {
    for (size_t i = 0; i < sd->fields.len; i++) {
        FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, i);
        if (strcmp(fd->name, name) == 0) {
            if (index) *index = i;
            return fd;
        }
    }
    return NULL;
}

/** @brief Use the same name lookup without requesting the declaration index. */
FieldDef *findField(StructDef *sd, const char *name) {
    return findFieldAt(sd, name, NULL);
}

/**
 * @brief Look up a variant by name in an enum definition.
 *
 * @param td    Enum definition to search.
 * @param name  Variant name.
 * @return      The matching variant; NULL when `td` is NULL or the name is absent.
 */
Variant *findVariant(TypeDef *td, const char *name) {
    if (!td) return NULL;
    for (size_t i = 0; i < td->variants.len; i++) {
        Variant *v = *(Variant **)vecAt(&td->variants, i);
        if (strcmp(v->name, name) == 0) return v;
    }
    return NULL;
}

/**
 * @brief Return the type of the k-th payload of a variant.
 *
 * When the enum is a generic instance, type parameters in the payload type are replaced by
 * the type arguments: the payload of `just` in `maybe<i64>` is `i64`, not `T`.
 *
 * @param tt  Type table, used for substitution.
 * @param et  Enum instance type; for a non-instance the payload type is returned as is.
 * @param v   Variant definition.
 * @param k   Payload index, from 0.
 * @return    The type of the payload at that position.
 */
Type *payloadType(TypeTable *tt, Type *et, Variant *v, size_t k) {
    Type *pt = *(Type **)vecAt(&v->types, k);
    if (et && et->kind == TY_ENUM && et->edef &&
        et->edef->typeParams.len > 0 && et->targs.len == et->edef->typeParams.len)
        pt = ttSubstitute(tt, pt, &et->edef->typeParams, &et->targs);
    return pt;
}

static bool typeContainsProtoAt(TypeTable *tt, Type *t, const char *name, int depth);

/**
 * @brief Tell whether a type contains the named protocol marker at any depth.
 *
 * The marker may appear in the type itself, in a type argument, or behind a view, array, or
 * reference; both the generic spelling and the instantiated spelling count. To keep a
 * self-referential type from making the walk non-terminating, it descends only through those
 * positions and does not expand struct fields; past the recursion limit it returns the
 * conservative answer, true.
 *
 * @param tt    Type table.
 * @param t     Type to check; NULL counts as not containing the marker.
 * @param name  Marker name, for example `coroutine`.
 * @return      True when the marker is found.
 */
bool typeContainsProto(TypeTable *tt, Type *t, const char *name) {
    return typeContainsProtoAt(tt, t, name, 0);
}

/**
 * @brief Look for a protocol marker below a given depth, answering true conservatively past
 *        the recursion limit.
 *
 * @param tt     Type table.
 * @param t      Type to check; NULL counts as not containing the marker.
 * @param name   Marker name.
 * @param depth  Current recursion depth.
 * @return       True when the marker is found; also true past the depth limit.
 */
static bool typeContainsProtoAt(TypeTable *tt, Type *t, const char *name, int depth) {
    if (depth > ZERO_VALUE_DEPTH_LIMIT) return true;   /* conservative */
    if (!t) return false;
    if (isProtoType(t, name, 1)) return true;
    /* Three spellings reach here: the generic itself (`TY_GENERIC` + sdef), a plain name that has not
     * been resolved into a struct yet, and the instance (whose `sdef` is the prelude's `coroutine`). */
    if (t->sdef && t->sdef->name && strcmp(t->sdef->name, name) == 0) return true;
    if (t->name && strcmp(t->name, name) == 0) return true;
    if (t->kind == TY_ARRAY || t->kind == TY_REF) return typeContainsProtoAt(tt, t->inner, name, depth + 1);
    for (size_t i = 0; i < t->targs.len; i++)
        if (typeContainsProtoAt(tt, *(Type **)vecAt(&t->targs, i), name, depth + 1)) return true;
    /* Struct fields are deliberately **not** walked: substituting a generic's own `T` hands
     * back a type that mentions itself, so the walk would not terminate. The shapes that
     * matter are covered above -- a concrete marker appears as the type itself, inside
     * `targs`, or behind a view/array/reference. A field *declared* with the marker is
     * caught where fields are resolved instead. */
    return false;
}

static bool typeContainsRefAt(TypeTable *tt, Type *t, int depth);

/**
 * @brief Tell whether a type can carry a reference.
 *
 * A reference itself, an array element, any variant payload, or a struct field carrying a
 * reference all count. The recursion is depth-limited, and past the limit it conservatively
 * answers yes. Generic instances substitute their type arguments first, or `T` would look
 * harmless and the check would miss.
 *
 * @param tt  Type table; substitutes the arguments of generic instances.
 * @param t   Type to check; NULL carries no reference.
 * @return    True when any part of the type can hold a reference.
 */
bool typeContainsRef(TypeTable *tt, Type *t) {
    return typeContainsRefAt(tt, t, 0);
}

/**
 * @brief Tell whether a type can hold a **counted rc reference** (`typeContainsRef` minus
 *        the view-handle layer).
 *
 * The `data` field of `slice<T>` is a `ref`, but a **view handle is not itself a counted rc
 * slot**: handing a view to a black box, or dropping it from a local, does not make a holder
 * count of some rc object disappear -- the storage a view points at is managed by the slab,
 * pool, or region itself. A reference inside a view's **element or argument**
 * (`slice<ref T>`) still counts, and a view nested in an aggregate still counts (that goes
 * through `typeContainsRef`, which recurses struct fields).
 *
 * The region acyclicity test (iv) uses this criterion; otherwise "print one line of text"
 * (`println(slice<u8>)`) would pin the whole program as cyclic, which mistakes a view for an
 * rc reference. Whether a view is a leak source is a different question (slab/pool lifetime)
 * and lies outside this criterion, "references live only in counted heap slots".
 *
 * @param tt  Type table.
 * @param t   Type to check; NULL holds no reference.
 * @return    True when it can hold a counted rc reference.
 */
bool typeHoldsCountedRef(TypeTable *tt, Type *t) {
    if (!t) return false;
    if (ttIsViewType(t)) {
        for (size_t i = 0; i < t->targs.len; i++)
            if (typeHoldsCountedRef(tt, *(Type **)vecAt(&t->targs, i))) return true;
        return false;
    }
    return typeContainsRef(tt, t);
}

/**
 * @brief Look for a reference below a given depth, answering true conservatively past the
 *        recursion limit.
 *
 * @param tt     Type table.
 * @param t      Type to check; NULL carries no reference.
 * @param depth  Current recursion depth.
 * @return       True when a reference is found; also true past the depth limit.
 */
static bool typeContainsRefAt(TypeTable *tt, Type *t, int depth) {
    if (depth > ZERO_VALUE_DEPTH_LIMIT) return true;   /* conservative */
    if (!t) return false;
    /* A builtin scalar (`i64`, `f64`, `bool`, `u8`, `void`) has no parts: answering here
     * keeps the common call-result type off the field walk below. */
    if (t->kind == TY_BUILTIN) return false;
    if (t->kind == TY_REF) return true;
    /* A `dyn T` value is a handle into the object table of the place that built it: the pool has to
     * outlive the handle, exactly like a reference's source does. Saying "no reference" here let a
     * `dyn` be stored from a loop body into a container declared outside the loop, and the slot was
     * recycled when the body's place ended (a stale read at the next dispatch). `any` is **not**
     * included: boxing copies the payload, so the box owns its bytes and can be stored anywhere. */
    if (t->kind == TY_DYN) return true;
    if (t->kind == TY_ARRAY) return typeContainsRefAt(tt, t->inner, depth + 1);
    /* Any variant payload can carry a reference, so all of them are inspected. */
    if (t->kind == TY_ENUM && t->edef) {
        for (size_t v = 0; v < t->edef->variants.len; v++) {
            Variant *va = *(Variant **)vecAt(&t->edef->variants, v);
            for (size_t i = 0; i < va->types.len; i++)
                if (typeContainsRefAt(tt, payloadType(tt, t, va, i), depth + 1)) return true;
        }
        return false;
    }
    StructDef *sd = structOf(t);
    if (!sd) return false;
    Vec *sp = NULL, *sa = NULL;
    if (t->kind == TY_GENERIC && t->targs.len == sd->typeParams.len) {
        sp = &sd->typeParams;
        sa = &t->targs;
    }
    for (size_t i = 0; i < sd->fields.len; i++) {
        Type *ft = (*(FieldDef **)vecAt(&sd->fields, i))->type;
        if (typeContainsRefAt(tt, ttSubstitute(tt, ft, sp, sa), depth + 1)) return true;
    }
    return false;
}

static bool typeContainsFnAt(TypeTable *tt, Type *t, int depth);

/**
 * @brief Tell whether a type (or a field of it) is a `@noCopy` struct.
 *
 * `any` owns its payload, so boxing copies; a `@noCopy` value has an identity and no default way
 * to be copied, which makes boxing it a silent second owner. Same walk family as
 * `typeContainsRef`, and conservative past the depth limit.
 *
 * @param tt     Type table; substitutes the arguments of generic instances.
 * @param t      Type to check; NULL holds no `@noCopy` struct.
 * @param depth  Recursion depth.
 * @return       True when the type is, or contains, a `@noCopy` struct.
 */
static bool typeHoldsNoCopyAt(TypeTable *tt, Type *t, int depth) {
    if (depth > ZERO_VALUE_DEPTH_LIMIT) return true;   /* conservative */
    if (!t) return false;
    if (t->kind == TY_ARRAY) return typeHoldsNoCopyAt(tt, t->inner, depth + 1);
    if (t->kind == TY_ENUM && t->edef) {
        for (size_t v = 0; v < t->edef->variants.len; v++) {
            Variant *va = *(Variant **)vecAt(&t->edef->variants, v);
            for (size_t i = 0; i < va->types.len; i++)
                if (typeHoldsNoCopyAt(tt, payloadType(tt, t, va, i), depth + 1)) return true;
        }
        return false;
    }
    StructDef *sd = structOf(t);
    if (!sd) return false;
    if (sd->noCopy) return true;
    Vec *sp = NULL, *sa = NULL;
    if (t->kind == TY_GENERIC && t->targs.len == sd->typeParams.len) {
        sp = &sd->typeParams;
        sa = &t->targs;
    }
    for (size_t i = 0; i < sd->fields.len; i++) {
        Type *ft = (*(FieldDef **)vecAt(&sd->fields, i))->type;
        if (typeHoldsNoCopyAt(tt, ttSubstitute(tt, ft, sp, sa), depth + 1)) return true;
    }
    return false;
}

/**
 * @brief Tell whether a type is, or contains, a `@noCopy` struct.
 *
 * @param tt  Type table.
 * @param t   Type to check.
 * @return    True when a value of this type has an identity that may not be copied.
 */
bool typeHoldsNoCopy(TypeTable *tt, Type *t) {
    return typeHoldsNoCopyAt(tt, t, 0);
}

static StructDef *typeCopyBlockerAt(TypeTable *tt, Type *t, int depth);

/**
 * @brief Find the struct whose ownership makes a by-value copy of `t` unsafe.
 *
 * The blocking type owns its storage or forbids an implicit copy.
 * Arrays, fields and variant payloads obey the same rule.
 *
 * @param tt  Type table, for substituting the arguments of generic instances.
 * @param t   Type to check; NULL is copyable.
 * @return    The blocking struct, or NULL when copying the type by value is safe.
 */
StructDef *typeCopyBlocker(TypeTable *tt, Type *t) {
    return typeCopyBlockerAt(tt, t, 0);
}

/**
 * @brief Walk one type for `typeCopyBlocker`.
 *
 * A reference, a view and a `dyn` handle borrow what they name, so they are copyable. Past the
 * depth limit the answer is conservative: the struct at the bottom is reported, so a nesting
 * this deep is not silently treated as copyable.
 *
 * @param tt     Type table; substitutes the arguments of generic instances.
 * @param t      Type to check; NULL is copyable.
 * @param depth  Current recursion depth.
 * @return       The blocking struct, or NULL.
 */
static StructDef *typeCopyBlockerAt(TypeTable *tt, Type *t, int depth) {
    if (!t) return NULL;
    if (depth > ZERO_VALUE_DEPTH_LIMIT) return structOf(ttBase(t));   /* conservative */
    if (t->kind == TY_REF || t->kind == TY_DYN || ttIsViewType(t)) return NULL;
    if (t->kind == TY_ARRAY) return typeCopyBlockerAt(tt, t->inner, depth + 1);
    if (t->kind == TY_ENUM && t->edef) {
        for (size_t v = 0; v < t->edef->variants.len; v++) {
            Variant *va = *(Variant **)vecAt(&t->edef->variants, v);
            for (size_t i = 0; i < va->types.len; i++) {
                StructDef *vb = typeCopyBlockerAt(tt, payloadType(tt, t, va, i), depth + 1);
                if (vb) return vb;
            }
        }
        return NULL;
    }
    Type *base = ttBase(t);
    StructDef *sd = structOf(base);
    if (!sd) return NULL;
    if (sd->noCopy) return sd;
    if (sd->releaseMethod) return sd;
    Vec *sp = NULL, *sa = NULL;
    if (base->kind == TY_GENERIC && base->targs.len == sd->typeParams.len) {
        sp = &sd->typeParams;
        sa = &base->targs;
    }
    for (size_t i = 0; i < sd->fields.len; i++) {
        Type *ft = (*(FieldDef **)vecAt(&sd->fields, i))->type;
        StructDef *fb = typeCopyBlockerAt(tt, ttSubstitute(tt, ft, sp, sa), depth + 1);
        if (fb) return fb;
    }
    return NULL;
}

static bool typeOwnsStorageAt(TypeTable *tt, Type *t, int depth);

/**
 * @brief Tell whether a type keeps every reference it carries inside storage the value itself owns.
 *
 * The coroutine rule is about **ownership**, not about references: a local that lives across a
 * `yield` is fine when nothing it points at belongs to a frame that will be gone. A container such
 * as `buf<T>` or `vector<T>` satisfies that by construction -- its views point into the extent the
 * value owns (`@buffer` and `@owning` are exactly that promise) and the extent is released by the
 * value's own drop, not by a frame. A bare reference, a view handle and a `dyn` handle all borrow storage from
 * somewhere else, so they answer no; an aggregate answers yes only when every field does.
 *
 * The walk mirrors `typeHoldsNoCopy`: arrays, variant payloads and struct fields, with generic
 * instances substituted first. Past the depth limit it answers **no**, because this predicate
 * grants a capability and an unknown nesting must not.
 *
 * @param tt  Type table; substitutes the arguments of generic instances.
 * @param t   Type to check; NULL points at nothing.
 * @return    True when the type owns all the storage it points at.
 */
bool typeOwnsStorage(TypeTable *tt, Type *t) {
    return typeOwnsStorageAt(tt, t, 0);
}

/**
 * @brief Walk one type for `typeOwnsStorage`, answering no past the depth limit.
 *
 * @param tt     Type table.
 * @param t      Type to check; NULL points at nothing.
 * @param depth  Current recursion depth.
 * @return       True when the type owns every piece of storage it points at.
 */
static bool typeOwnsStorageAt(TypeTable *tt, Type *t, int depth) {
    if (depth > ZERO_VALUE_DEPTH_LIMIT) return false;   /* conservative: do not grant the capability */
    if (!t) return true;
    if (t->kind == TY_REF) return false;                /* points at someone else's storage */
    if (ttIsViewType(t)) return false;                  /* a view is a handle, not storage */
    if (t->kind == TY_DYN) return false;                /* a dyn handle borrows the place that built it */
    if (t->kind == TY_PARAM) return false;              /* an unsubstituted parameter may be anything */
    if (t->kind == TY_ARRAY) return typeOwnsStorageAt(tt, t->inner, depth + 1);
    if (t->kind == TY_ENUM && t->edef) {
        for (size_t v = 0; v < t->edef->variants.len; v++) {
            Variant *va = *(Variant **)vecAt(&t->edef->variants, v);
            for (size_t i = 0; i < va->types.len; i++)
                if (!typeOwnsStorageAt(tt, payloadType(tt, t, va, i), depth + 1)) return false;
        }
        return true;
    }
    StructDef *sd = structOf(t);
    if (!sd) return true;                               /* a scalar points at nothing */
    if (sd->buffer) return true;                        /* @buffer: the views point into the owned extent */
    if (sd->owning) return true;                        /* @owning: same promise, stated for any struct */
    Vec *sp = NULL, *sa = NULL;
    if (t->kind == TY_GENERIC && t->targs.len == sd->typeParams.len) {
        sp = &sd->typeParams;
        sa = &t->targs;
    }
    for (size_t i = 0; i < sd->fields.len; i++) {
        Type *ft = (*(FieldDef **)vecAt(&sd->fields, i))->type;
        if (!typeOwnsStorageAt(tt, ttSubstitute(tt, ft, sp, sa), depth + 1)) return false;
    }
    return true;
}

/**
 * @brief Tell whether a type is a function type or contains one internally.
 *
 * The same family of walks as `typeContainsRef`, present only for the wording of one
 * diagnostic: `fn(i64) -> i64` has no zero value, but not because of a reference. The
 * recursion is depth-limited too and answers yes conservatively past the limit.
 *
 * @param tt  Type table; substitutes the arguments of generic instances.
 * @param t   Type to check; NULL contains no function type.
 * @return    True when the type is TY_FN itself, or an array, a variant payload, or a struct
 *            field contains a function type.
 */
bool typeContainsFn(TypeTable *tt, Type *t) {
    return typeContainsFnAt(tt, t, 0);
}

/**
 * @brief Look for a function type below a given depth, answering true conservatively past
 *        the recursion limit.
 *
 * @param tt     Type table.
 * @param t      Type to check; NULL contains no function type.
 * @param depth  Current recursion depth.
 * @return       True when a function type is found; also true past the depth limit.
 */
static bool typeContainsFnAt(TypeTable *tt, Type *t, int depth) {
    if (depth > ZERO_VALUE_DEPTH_LIMIT) return true;   /* conservative */
    if (!t) return false;
    if (t->kind == TY_FN) return true;
    if (t->kind == TY_ARRAY) return typeContainsFnAt(tt, t->inner, depth + 1);
    if (t->kind == TY_ENUM && t->edef) {
        for (size_t v = 0; v < t->edef->variants.len; v++) {
            Variant *va = *(Variant **)vecAt(&t->edef->variants, v);
            for (size_t i = 0; i < va->types.len; i++)
                if (typeContainsFnAt(tt, payloadType(tt, t, va, i), depth + 1)) return true;
        }
        return false;
    }
    StructDef *sd = structOf(t);
    if (!sd) return false;
    Vec *sp = NULL, *sa = NULL;
    if (t->kind == TY_GENERIC && t->targs.len == sd->typeParams.len) {
        sp = &sd->typeParams;
        sa = &t->targs;
    }
    for (size_t i = 0; i < sd->fields.len; i++) {
        Type *ft = (*(FieldDef **)vecAt(&sd->fields, i))->type;
        if (typeContainsFnAt(tt, ttSubstitute(tt, ft, sp, sa), depth + 1)) return true;
    }
    return false;
}

static bool typeLacksDefaultAt(TypeTable *tt, Type *t, int depth, bool hooks);

/**
 * @brief Tell whether a type has no zero value.
 *
 * A non-null reference and a function type have no zero value (zeroing the latter yields a
 * null function pointer), and neither does an aggregate containing one. For an enum with
 * payloads only the first variant matters, because its zero value is tag 0 with the payload
 * zeroed, so variant order is significant: `| nothing | holding(ref u8)` can be zeroed,
 * `| holding(ref u8) | nothing` cannot. The recursion is depth-limited and answers yes
 * conservatively past the limit.
 *
 * @param tt  Type table; substitutes the arguments of generic instances.
 * @param t   Type to check.
 * @return    True when zeroing the type would produce a null reference or null function
 *            pointer.
 */
bool typeLacksZeroValue(TypeTable *tt, Type *t) {
    return typeLacksDefaultAt(tt, t, 0, false);
}

/** @brief Check the same positions, letting a typed empty constructor supply the complete value. */
bool typeLacksDefaultValue(TypeTable *tt, Type *t) {
    return typeLacksDefaultAt(tt, t, 0, true);
}

/**
 * @brief Decide the zero-value question below a given depth, answering true conservatively
 *        past the recursion limit.
 *
 * @param tt     Type table.
 * @param t      Type to check.
 * @param depth  Current recursion depth.
 * @param hooks  Allow declared empty methods for typed defaults, never for zeroed storage.
 * @return       True when the type has no zero value; also true past the depth limit.
 */
static bool typeLacksDefaultAt(TypeTable *tt, Type *t, int depth, bool hooks) {
    if (depth > ZERO_VALUE_DEPTH_LIMIT) return true;   /* conservative */
    if (!t) return false;
    /* The zero value of `?ref T` is null, which is the reason it exists: the `next` of a
     * list or a tree node finally has one. */
    if (t->kind == TY_REF) return !t->nullable;
    /* A function type has none either: the zero value of a code pointer is a **null function
     * pointer**, so `var f: fn(i64) -> i64` with no initializer would jump to address zero when
     * called. `option<fn …>` is how "may be absent" is written. */
    if (t->kind == TY_FN) return true;
    if (t->kind == TY_ARRAY) return typeLacksDefaultAt(tt, t->inner, depth + 1, hooks);
    if (t->kind == TY_ENUM && t->edef) {
        if (t->edef->variants.len == 0) return false;
        Variant *v0 = *(Variant **)vecAt(&t->edef->variants, 0);
        for (size_t i = 0; i < v0->types.len; i++)
            if (typeLacksDefaultAt(tt, payloadType(tt, t, v0, i), depth + 1, hooks)) return true;
        return false;
    }
    StructDef *sd = structOf(t);
    if (!sd || (hooks && sd->emptyMethod)) return false;
    Vec *sp = NULL, *sa = NULL;
    if (t->kind == TY_GENERIC && t->targs.len == sd->typeParams.len) {
        sp = &sd->typeParams;
        sa = &t->targs;
    }
    for (size_t i = 0; i < sd->fields.len; i++) {
        Type *ft = (*(FieldDef **)vecAt(&sd->fields, i))->type;
        if (typeLacksDefaultAt(tt, ttSubstitute(tt, ft, sp, sa), depth + 1, hooks)) return true;
    }
    return false;
}

/**
 * @brief Tell whether re-evaluating this expression makes no observable difference.
 *
 * The body of a `??` appears twice in the conditional expression generated for it, so a body
 * with side effects would run twice. The criterion is a conservative syntactic test: an
 * expression containing a call, `?`, or `??` is rejected outright rather than inferring
 * purity.
 *
 * @param e  Expression to check.
 * @return   True when the expression consists only of literals, bindings, fields, indexes,
 *           slices, and unary or binary operators.
 */
bool repeatablePure(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_WIDE_INT: case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STR: case EX_NULL:
    case EX_IDENT:
    case EX_ENUMVAL:
        return true;
    case EX_FIELD: return repeatablePure(e->u.field.obj);
    case EX_SIGN:  return repeatablePure(e->u.sign.operand);
    case EX_DEREF: return repeatablePure(e->u.deref.operand);
    case EX_INDEX: return repeatablePure(e->u.index.obj) &&
                          repeatablePure(e->u.index.index);
    case EX_UN:    return e->prefix == PREFIX_NONE && repeatablePure(e->u.un.operand);
    case EX_BIN:   return repeatablePure(e->u.bin.left) &&
                          repeatablePure(e->u.bin.right);
    default:       return false;   /* calls, methods, `?`, `??`, constructions: all refused */
    }
}

/**
 * @brief Tell whether the storage behind this binding was taken in the current frame.
 *
 * The answer decides whether a reference may point into a view: a block allocated with
 * `new T[n]` here, or a slice of such a block, cannot be moved by anybody, so an element
 * reference into it is as safe as one into a fixed-size array. A view of a container's plate
 * is refused, because growing the container resizes or replaces that plate.
 *
 * @param c  Checker; bindings are looked up through it.
 * @param e  Expression; NULL is not frame storage.
 * @return   True when the expression names storage this frame owns.
 */
bool exprIsFrameStorage(Checker *c, Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_NEW:
        return e->u.new_.count != NULL;   /* `new T[n]`: the block lives in this frame */
    case EX_SLICE:
        return exprIsFrameStorage(c, e->u.slice.obj);
    case EX_INDEX:
        return exprIsFrameStorage(c, e->u.index.obj);
    case EX_IDENT: {
        Sym *s = lookup(c, e->u.ident.name);
        return s && s->frameStore;
    }
    default:
        return false;
    }
}

/**
 * @brief Tell whether the address of this expression can be taken.
 *
 * A place is storage the compiler can name: a binding, a field, `*p`, an element of a
 * fixed-size array, or an element of a view whose storage this frame owns. Those three kinds
 * of storage share the property the depth check is built on: they cannot be moved while the
 * frame lives, so a reference into them cannot be invalidated.
 *
 * Elements of container-owned views are refused: the plate behind a view is resized when the
 * container grows, so the address would go stale. The containers hand out values, not
 * addresses, for that same reason.
 *
 * @param c  Checker; bindings and their storage provenance are looked up through it.
 * @param e  Expression; NULL is not a place.
 * @return   True when the expression is a place that a reference may point at.
 */
bool isLvalue(Checker *c, Expr *e) {
    if (!e) return false;
    if (e->kind == EX_IDENT || e->kind == EX_FIELD || e->kind == EX_DEREF) return true;
    if (e->kind == EX_INDEX) {
        Expr *obj = e->u.index.obj;
        if (!obj || !obj->type) return false;
        if (obj->type->kind == TY_ARRAY) return isLvalue(c, obj);
        /* Indexing a reference to a fixed array already performs the same
         * checked dereference as (*p)[i]. A reference to a view is different. */
        if (obj->type->kind == TY_REF && obj->type->inner->kind == TY_ARRAY) return true;
        if (ttIsViewType(obj->type)) return exprIsFrameStorage(c, obj);
        return false;
    }
    return false;
}

/**
 * @brief Build the `slice<elem>` type from the declaration in the prelude.
 *
 * @param c     Checker; holds the prelude's slice definition.
 * @param elem  Element type.
 * @return      The view type; the error type when the prelude has no slice definition.
 */
Type *sliceOf(Checker *c, Type *elem) {
    if (!c->sliceDef) return ttError(c->tt);
    Vec args;
    vecInit(&args, c->arena, sizeof(void *));
    *(Type **)vecPush(&args) = elem;
    return ttGeneric(c->tt, c->sliceDef, &args);
}

/**
 * @brief Make an integer literal expression node.
 *
 * The compiler uses this to fill in slice bounds the user omitted, so that codegen sees two
 * literal bounds and knows the range needs no run-time check. The type follows the value:
 * `i32` while it fits, `i64` otherwise, because a length such as an array's `asize` can
 * exceed `INT32_MAX` and a literal typed `i32` would then have an out-of-range payload.
 *
 * @param c     Checker; the node is allocated from its arena.
 * @param v     Literal value.
 * @param line  Source line.
 * @return      The new `EX_INT` node.
 */
Expr *intLit(Checker *c, long long v, int line) {
    Expr *e = exprNew(c->arena, EX_INT, line);
    e->u.ival = v;
    e->type = (v > INT32_MAX || v < INT32_MIN) ? c->tI64 : c->tI32;
    return e;
}

/**
 * @brief Read an expression as an integer literal.
 *
 * An integer literal wrapped in a unary minus counts too, so a negative slice bound is
 * rejected at compile time instead of at run time.
 *
 * @param e    Expression to read.
 * @param out  Receives the literal value when it reads as one.
 * @return     True when `e` is an integer literal (possibly with a unary minus), in which
 *             case `out` is written; false otherwise.
 */
bool asIntLit(Expr *e, long long *out) {
    if (!e) return false;
    if (e->kind == EX_INT) { *out = e->u.ival; return true; }
    if (e->kind == EX_UN && e->u.un.op && strcmp(e->u.un.op, "-") == 0 &&
        e->u.un.operand && e->u.un.operand->kind == EX_INT) {
        *out = (int64_t)(UINT64_C(0) - (uint64_t)e->u.un.operand->u.ival);
        return true;
    }
    return false;
}

/**
 * @brief Tell whether an expression is a place.
 *
 * A place is a chain of bindings, fields, indexes, and slices. Slicing a fixed-size array
 * requires the operand to be a place, because the element address is taken; otherwise the
 * slice would point into the temporary that holds the return value. String literals are the
 * exception: their bytes have static storage duration.
 *
 * @param e  Expression.
 * @return   True when the root of the chain is a binding and every step is a field, index, or
 *           slice; false otherwise.
 */
bool isPlace(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_IDENT: return true;
    case EX_FIELD: return isPlace(e->u.field.obj);
    case EX_INDEX: return isPlace(e->u.index.obj);
    case EX_SLICE: return isPlace(e->u.slice.obj);
    default:       return false;
    }
}

/**
 * @brief Walk to the root identifier node following only the steps the mask allows.
 *
 * It follows the syntactic chain without resolving names or consulting scopes, and the
 * returned node is guaranteed to be EX_IDENT. An empty mask or an unknown bit is rejected by
 * an assertion in debug builds; when the walk cannot reach the root the caller treats it
 * conservatively as "not a place".
 *
 * @param e        Starting expression.
 * @param steps    Allowed-step mask, an OR of EXTC_ROOT_* bits.
 * @param maxHops  Hop limit; <= 0 means no limit.
 * @return         The identifier node at the root; NULL when the root cannot be reached or
 *                 the hop limit is exceeded.
 */
Expr *extcRootLeaf(Expr *e, unsigned steps, int maxHops) {
    /* The mask is an invariant: an empty mask or an unknown bit is a typo at the call site,
     * and "cannot reach the root" is treated by the caller as "not a place" (conservative),
     * so a typo would **not** be reported -- it would only make the analysis silently more
     * conservative, which is exactly what needs an assertion. */
    EXTC_DBG_ASSERT(steps != 0 &&
                    (steps & ~(EXTC_ROOT_FIELD | EXTC_ROOT_INDEX | EXTC_ROOT_SLICE |
                               EXTC_ROOT_DEREF | EXTC_ROOT_SIGN)) == 0);
    for (int hops = 0; e; hops++) {
        if (maxHops > 0 && hops >= maxHops) return NULL;
        if (e->kind == EX_IDENT) return e;
        if (e->kind == EX_FIELD && (steps & EXTC_ROOT_FIELD)) { e = e->u.field.obj;     continue; }
        if (e->kind == EX_INDEX && (steps & EXTC_ROOT_INDEX)) { e = e->u.index.obj;     continue; }
        if (e->kind == EX_SLICE && (steps & EXTC_ROOT_SLICE)) { e = e->u.slice.obj;     continue; }
        if (e->kind == EX_DEREF && (steps & EXTC_ROOT_DEREF)) { e = e->u.deref.operand; continue; }
        if (e->kind == EX_SIGN  && (steps & EXTC_ROOT_SIGN))  { e = e->u.sign.operand;  continue; }
        return NULL;
    }
    return NULL;
}

/**
 * @brief Resolve the binding at the root of a place expression.
 *
 * Walk to the root identifier through fields, indexes, and slices, then resolve it to a
 * binding with a scope lookup; the mask is FIELD|INDEX|SLICE with no hop limit. Resolving a
 * name needs a scope, so at least one scope must be open (asserted in debug builds); after
 * every scope has closed the call can only match module-level bindings.
 *
 * @param c  Checker, which provides the scope stack.
 * @param e  Place expression.
 * @return   The binding of the root identifier; NULL when the walk does not reach an
 *           identifier or the name does not resolve.
 */
Sym *placeRoot(Checker *c, Expr *e) {
    EXTC_DBG_ASSERT_MSGF(c->scopes.len > 0,
                         "placeRoot with no open scope (phase=%s): needs a scope",
                        phaseName(c->phase));
    Expr *leaf = extcRootLeaf(e, EXTC_ROOT_FIELD | EXTC_ROOT_INDEX | EXTC_ROOT_SLICE, 0);
    if (!leaf) return NULL;
    Sym *sy = lookup(c, leaf->u.ident.name);
    /* Phase contract: after every scope has closed, only module-level bindings can be
     * resolved here. That is right and necessary for globals; but if a caller believes it is
     * resolving a **local**, it silently gets `NULL` -- or worse, a **same-named global**. So
     * keep a **counter sentinel** here: if the count of successful scope-less resolutions in
     * PHASE_POST changes, a new call site depends on this fallback. */
    if (sy && c->scopes.len == 0)
        EXTC_DBG_NOTEF("placeRoot(`%s`) in phase=%s with no scope → module-level binding",
                       leaf->u.ident.name, phaseName(c->phase));
    return sy;
}


/**
 * @brief Tell whether a write can go through this expression.
 *
 * Write permission has three sources: a binding depends on `var` versus `let`, a parameter on
 * whether its type is `mut ref` or `ref`, and a field or element on its root. `*p` is decided
 * separately, from the reference type itself; a read-only view also blocks a write.
 *
 * @param c  Checker.
 * @param e  Place expression; NULL is not writable.
 * @return   True when the write is allowed; false when the path crosses a read-only
 *           reference, the view is read-only, or the root is a `let`.
 */
bool isWritablePlace(Checker *c, Expr *e) {
    if (!e) return false;
    /* `*p` is writable exactly when the reference itself is a `mut ref`: the permission
     * comes from the type of the reference. */
    if (e->kind == EX_DEREF) {
        Type *ot = e->u.deref.operand->type;
        return ot && ot->kind == TY_REF && ot->mut;
    }
    /* A read-only reference on the way blocks the write. */
    if (pathHasReadonlyRef(e) || pathReadonlyView(e)) return false;
    /* The expression is itself a reference, so only `mut ref` is writable. */
    if (e->type && e->type->kind == TY_REF) return e->type->mut;
    /* Match requireMutable for an explicit borrow of a slice coordinate.
     * A writable slice grants access to elements, never to its length. */
    if (e->kind == EX_FIELD) {
        Type *base = e->u.field.obj->type;
        while (base && base->kind == TY_REF) base = base->inner;
        if (ttIsViewType(base)) return false;
    }
    /* A view needs a writable type of its own, `mut slice<T>`. A string literal takes
     * this path too: its type is a read-only view, so it is not writable. */
    if (e->type && e->type->kind == TY_GENERIC && ttIsViewType(e->type) && !e->type->mut)
        return false;
    /* A binding, a field or an element: the root has to be `var`. */
    Sym *root = placeRoot(c, e);
    return root && (root->mut || ckMutableSnapshot(c, root));
}

/* Before a write into a place, its root has to be `var`; `requireMutable` performs that
 * check and returns true once it has reported the error, so the caller gives up. */
