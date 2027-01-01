/**
 * @file check_internal.h
 * @brief Checker-internal header: state shared by the `check_*.c` files, and cross-file prototypes.
 *
 * The only public entry point is `checkModule` in `check.h`. This header holds types and
 * prototypes only; no logic lives here.
 */

#ifndef EXTC_CHECK_INTERNAL_H
#define EXTC_CHECK_INTERNAL_H

#include "check.h"
#include "provider.h"
#include "derived.h"
#include "typelayer.h"   /* the read-only type questions, shared with codegen */

/* The checker records resolved types and transfers through plan.h.
 * Target storage and cleanup decisions belong to MIR. */
/* The checker phase. Defined here because `Checker` stores it (contract in the "phase contract"
 * section below). */
typedef enum {
    PHASE_INIT = 0,      /* before anything starts: no tables yet */
    PHASE_DECLS,         /* ckB0-ckB5: declarations, signatures, C-ABI checks */
    PHASE_BODIES,        /* ckB6-ckB7: function bodies (scopes exist) */
    PHASE_POST           /* ckB8 onward: summaries, levels, replay, recheck (**no scopes**) */
} CheckPhase;

/**
 * @brief Short name of a check phase.
 *
 * @param p  Phase value.
 * @return   Name of the phase (`init`/`decls`/`bodies`/`post`), or `"?"` when the value is not a
 *           phase.
 */
static inline const char *phaseName(CheckPhase p) {
    switch (p) {
    case PHASE_INIT:   return "init";
    case PHASE_DECLS:  return "decls";
    case PHASE_BODIES: return "bodies";
    case PHASE_POST:   return "post";
    }
    return "?";
}

/* Display name of a declaration for diagnostics: `DN(x)` takes a `StructDef *` or a
 * `TypeDef *`.
 *
 * After module mangling `name` is the internal `io$reader`, while `srcName` is the
 * `io::reader` the user wrote. Printing `->name` leaks the internal encoding into the
 * message, as in "struct `alpha$pair` has no field `zzz`".
 */
#define DN(d) ttDispName((d) ? (d)->srcName : NULL, (d) ? (d)->name : NULL)

/**
 * @brief Recover the user-written form of a rewritten function name, for diagnostics.
 *
 * The result may point at a static buffer that the next call overwrites. Returns `"?"` when
 * `name` is NULL; returns `name` unchanged when the module name is empty (root module) or the
 * name carries no `$` prefix.
 *
 * `FN(f)` is its diagnostic alias: `FN(f)` expands to `checkFnDisplay(f->name, f->modName)`.
 *
 * @param name     Rewritten name; may be NULL.
 * @param modName  Module prefix; empty or NULL in the root module.
 * @return         Display name of the form `mod::fn`; `name` when it does not fit the buffer.
 */
const char *checkFnDisplay(const char *name, const char *modName);
#define FN(f) checkFnDisplay((f) ? (f)->name : NULL, (f) ? (f)->modName : NULL)

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------ shared state and shared types
 * Whatever more than one file needs, so that whoever uses it can see it. */

/* A reference-field table that grows on demand: a binding may have any number of reference fields
 * (large structs, projections such as `{ mid: { next } }`). A fixed-size table would spill to the
 * shared `otherDepth`/`otherSrc` slots, which is coarser: still conservative, but it **changes
 * promotion decisions**. */
typedef struct SymField {
    const char *name;       /* interned in the AST, so it cannot dangle */
    int         depth;      /* recorded depth of the value in this field */
    /* Which value was last written into this field, or NULL when unknown. Used only to find the
     * allocation site inside a container, never to change bookkeeping: `var h: box = { p: null,
     * q: null }` has an all-null origin that never mentions the `x` a later `h.q = x` stored. */
    Expr       *src;
    /* The **binding** behind the same source as `src` (set when the source is a binding). Flattening
 * `src` to the allocation site lets the last replay round run without `lookup`, but flattening
 * drops the intermediate bindings' field tables (`b.next = ca` is recorded on `b`), and promotion
 * along cycles/chains must reach them. The Sym pointer lives in the checker arena, so it stays
 * usable after its scope ends. */
    struct Sym *srcSym;
    /* Depth of the write that produced `src`. Compare against this, not `depth`: `depth` keeps the
 * maximum on a weak update, so after `h.q = x  h.q = null` it is still deep; comparing against it
 * would treat the null write as deeper, clear the source, and break the chain. */
    int         srcDepth;
    /* Shallowest level this field is required to reach; 0 = must outlive this frame (`out = h` writes
 * at level 1, but `return out` requires it to outlive the frame, so the site must end up in the
 * home arena; a level computed from the current destination alone is too shallow and leaves a
 * use-after-free). */
    int         minReq;
} SymField;

typedef struct Sym {
    SourceSpan editorSpan; /* declaration identity within its source context */
    const char *name;    /* name as written in the source */
    const char *cname;   /* name used in generated C; a shadowed `a` becomes `a__2` */
    Type       *type;    /* declared type, or the inferred one for an unannotated `let` */
    size_t      integerVersion; /* invalidate branch evidence on writes and resets */
    bool        mut;     /* true for `var`; false for `let` and for payload bindings */
    bool        patternBinding, ownedPayload, ownedInput, projectedBorrow;
    bool        declConst; /* a module-level `const` (immutable *and* promised at parse time) */
    bool        comptimeBind;   /* a module-level `@comptime` binding: the value is known at build time */
    /* Line that moved this binding's value out, or 0 while the name still holds one. Only
     * `@noCopy` values move (a copyable one is copied instead). Using a moved name is an error:
     * the value lives in the destination and the source name owns nothing. */
    GlobalDef *moduleSlot; /* checked declaration, independent of its emitted spelling */
    Stmt *blockSlot;
    int         movedLine;
    /* Line of an explicit `drop x` that already ran this place's hook, or 0. Like a move, the name
     * survives as a place a program may assign to again, but reading it is a compile error. */
    int         droppedLine;
    const char *movedInto;  /* destination binding, for the diagnostic */
    /* Line of the `match` arm that bound this name as a read-only alias of the matched value,
     * or 0. The storage stays with the scrutinee, so the name may be read but its value may not
     * be moved or copied out of the arm. */
    int         aliasLine;
    /* True once the address of this binding has been handed out: `ref x`, `x[..]`, or
     * passing it as a `mut ref` argument.
     *
     * With a taken address an alias can change the contents behind our back, so the
     * depth bookkeeping may only be updated weakly. Without one an entry is overwritten
     * outright, which removes the false rejections where writing null or a shallower
     * value could not lower the recorded depth. */
    bool        addressed;
    struct LoopMove *loopMoves; /* outer owners borrowed later on a loop backedge */
    /* True when this binding holds a view whose storage this frame owns: `new T[n]` was taken
     * for it here, or it is a slice of such a view. Only such a view may be indexed for a
     * reference, because a plate behind a container can be resized out from under the view.
     * Recomputed on every assignment to the binding. */
    bool        frameStore;
    /* Per-field depths, at most four entries. To be read as one field block, not as
     * four independent ones.
     *
     * A field such as `h.p` gets a depth of its own instead of sharing one number with
     * `h`, so `h.p = null` can really overwrite that entry. Writes that cannot be
     * attributed to a single field, such as an element write, go to `otherDepth`. The
     * effective depth of the root is the maximum of `otherDepth` and the field entries. */
    SymField   *fields;     /* grown on demand in the checker's arena; no fixed cap */
    int         fieldsCap;
    /* Whether the field table is complete.
     *
     * Complete means every field of the binding has an entry, or is known to be 0; only
     * then may an entry be cleared and the root recomputed as the maximum of the
     * remaining ones. An incomplete table, such as one copied from elsewhere, can have
     * fields with values that are missing here, and lowering a depth would make those
     * values vanish, so a missing value must not be treated as 0. The default is false,
     * the conservative answer. */
    bool        fieldsComplete;
    int         nfields;    /* number of valid entries in `fields` */
    int         otherDepth; /* depth for writes that belong to no single field */
/* A store a **callee** made through this binding as a `mut ref` argument. Its own slot: the
 * "no single field" one is shared with element writes, and feeding both through it would give
 * every element write promotion pressure. The source expression is what lets `promoteFieldsAt`
 * move the site behind it: with a source the store can be promoted, without one it cannot, and
 * reading through the binding after the frame is gone dangles. */
    Expr       *callSrc;
    int         callSrcDepth;
    int         callMinReq;
/* The same facts as one `fields[]` entry, for a store that belongs to no single field: an
 * element write, or a store the callee made through a `mut ref` out-parameter. Without a source
 * expression there is nothing to promote, and a `new` handed to a callee that stores it would be
 * rejected where the same program written as a direct `b.p = n` is accepted. */
    Expr       *otherSrc;
    /* Same reason as `srcSym`: after `otherSrc` is flattened, the field table of the binding it came
 * from is still needed. */
    struct Sym *otherSrcSym;
    int         otherSrcDepth;
    int         otherMinReq;
    /* **Alias source** left by an initializer at the declaration (`var head = a`): kept in its own
 * slot because `targetDepth` reads `otherSrc`/`otherDepth` as an upper bound on binding depth, and
 * recording a declaration initializer there would count an extra level for ordinary shapes
 * (`head = p` would then be rejected). Used only by promotion: `promoteFieldsAt` follows it to
 * pass requirements on to the allocation site behind the source. **Not flattened**: `head` and
 * `a` share the pointee, so if `a` is later retargeted (`a = p`) the site to promote is still
 * known; a flattened `origin` is the source as of copy time. */
    Expr       *initSrc;
    int         initSrcDepth;
    int         initMinReq;
/* The initializer of a **view**-typed binding (`var s = v.view()`). `initSrc` above is recorded
 * for reference-typed bindings only, and a view is not a `TY_REF` (`slice<T>` is a generic
 * aggregate), so handing the binding back needs its own slot: `return s` must dangle-log like
 * `return v.view()`, and the depth model cannot see that a container's heap storage belongs to the
 * returning frame. Read by `ckReturnViewOfFrame`. */
    Expr       *viewSrc;
    int         depth;      /* lexical depth: a parameter is 0, a local in the function
                             * body is 1, and every nested block adds 1. The escape
                             * checks compare this number. */
    /* Shallowest depth a reference-typed binding **may** point at (smaller lives longer); -1 = not
 * recorded yet.
 *
 * A destination's depth wants "the pointee that may live longest": `cur` may point at a parameter
 * (0) or at a frame-local `new` (1), and reading the destination of `(*cur).f = v` as the max
 * (what the DFA gives) would put a frame-local `v` into the caller's object, dangling once the
 * call returns. Each retargeting takes the min here, biasing toward the longer-lived side (the
 * safe direction). */
    int         minPointee;
    /* For a binding that holds a reference: how deep is the thing it points at?
     *
     * This differs from `depth`. In `var cur: ?ref node = head` the slot holding the
     * reference is in this frame, at depth 1, while the node it points at is outside,
     * at depth 0. The rule "a reference may not outlive what it points at" asks about
     * the pointee, so it needs this number. Using the slot depth everywhere falsely
     * rejected the most ordinary list search, `while cur != null { ... return cur }`,
     * as pointing at a local that dies.
     *
     * It is meaningful for a reference-typed binding, and it doubles as an upper bound
     * on where the references inside a reference-carrying value point. The default is
     * the slot depth, the conservative answer; a declaration or a retarget narrows it
     * to the real depth of the value. */
    /* Set when this binding was initialized from an expression whose storage is provably **not** in
 * any frame: a chain rooted at a global, or a call whose declaration says `effects Ret=0` (the
 * board's views; `mmap`-style handles). Then a **view**-typed binding answers with `refDepth`
 * instead of its slot's block depth, which is what lets
 *
 *     var v: mut slice<u8> = pl.view(off, n)!      // board memory, not in a frame
 *     c.func(v.data)                               // unsigned C calls accept it too
 *
 * work without the user signing anything. Conservative by default: an unmarked binding keeps the
 * slot depth -- a `new` block, a stack array, an arena allocation, or a callee that did not claim
 * it. */
    bool        outOfFrame;
    /* The value this binding was initialized with, or NULL when it had no initializer.
     *
     * Promotion walks origins backwards:
     *     var n = new node        // the origin of `n` is this `new`
     *     head = n                // stored into an outer place, so follow `n` back and
     *                             // raise that `new` to the level of `head`
     * Only the initializer is followed, and only through explicit assignments; aliases
     * are not chased, so a site that cannot be reached keeps its depth error. */
    Expr       *origin;
    /* The expression that last gave this binding its value, kept unflattened.
     *
     * `origin` answers "where does the storage inside this binding come from" and flattens
     * a chain of bindings to the expression at its root, which is what the arena-level walk
     * needs. The level pass asks a narrower question -- which expression is this binding
     * holding -- and there the root of a chain is the wrong answer, because it belongs to
     * whichever binding the chain happened to end at.
     *
     * It still describes only the last assignment, so it cannot stand for a binding written
     * in both arms of an `if`; the publication records are the authority for that, and this
     * field is a shortcut for the chain-of-assignments case. */
    Expr       *heldSrc;

    int         line;      /* source line of the declaration, for diagnostics */
    /* The module this binding belongs to; set for globals, NULL for locals. Name
     * resolution uses it to reject an unqualified reference to another module's name. */
    const char *modName;
} Sym;

/** @brief A static lifetime is independent of lexical name visibility and parameter depth. */
static inline bool ckStaticStorage(const Sym *s) {
    return s && (s->moduleSlot || s->blockSlot);
}

/* Pins the binding a name resolved to onto the AST node that used it.
 *
 * The pass that runs after all bodies have been checked cannot look a local up by name,
 * because its scope is gone by then; the same trap is described in `noteOrigin`. What
 * the pinning avoids is a re-check that silently uses the depth frozen before the
 * solver ran and rejects a correct program.
 *
 * A binding pointer is stored rather than a name, because one name in different scopes
 * is a different binding: the answer at the moment of resolution is the authoritative
 * one, while looking the name up again later can find another binding that happens to
 * have the same name. The lifetime is not a problem, because bindings are
 * arena-allocated, so leaving a scope only removes them from visibility.
 *
 * The wrapper is there for type safety: the AST layer cannot name `Sym` and therefore holds
 * an opaque pointer, the same arrangement a `cname` uses, so each side casts once
 * instead of passing a bare `void *` around. */
typedef struct { Sym *sym; } IdentBinding;

/**
 * @brief Fetch the binding an `EX_IDENT` node resolved to.
 *
 * @param e  Expression to inspect.
 * @return   Binding the identifier resolved to; NULL when the node is not `EX_IDENT` or is not
 *           resolved yet.
 */
static inline Sym *identBindOf(Expr *e) {
    return (e && e->kind == EX_IDENT && e->u.ident.sym) ? ((IdentBinding *)e->u.ident.sym)->sym : NULL;
}

/**
 * @brief Convert an allocation site's arena level into a reference depth.
 *
 * Level and depth must be two spellings of the same number, and the conversion lives only here.
 * `ARENA_HOME` and non-positive levels (level not settled yet) both map to 0; a positive level k
 * maps to depth k.
 *
 * @param arenaLevel  Site's arena level: `ARENA_HOME`, a positive block level, or 0/negative when
 *                    not settled yet.
 * @return            Converted depth; a caller that must tell "not settled" from "depth 0" has to
 *                    look at `arenaLevel` itself.
 */
static inline int arenaDepthOf(int arenaLevel) {
    if (arenaLevel == ARENA_HOME) return 0;
    return arenaLevel > 0 ? arenaLevel : 0;
}

/* How often a name is used in the current function; the C name generator uses the count
 * to decide whether a rename is needed. */
typedef struct { const char *name; int count; } NameUse;

/* One lexical scope: the bindings declared in it. The innermost scope is last. */
typedef struct { Vec syms; } Scope;


/**
 * @brief Tell whether a type contains the given protocol marker at any depth.
 *
 * The marker may appear on the type itself, in a type argument, or behind a view/array/reference.
 * To keep self-referential types from making the walk diverge, only those positions are followed;
 * struct fields are not expanded. When the recursion limit is exceeded this returns the
 * conservative answer, true.
 *
 * @param tt    Type table.
 * @param t     Type to check; NULL counts as not containing the marker.
 * @param name  Marker name, for example `coroutine`.
 * @return      True when the marker is found.
 */
bool typeContainsProto(TypeTable *tt, Type *t, const char *name);

/* A `yield` binding: it becomes a frame field, but the frame's Vec only exists after the body is
 * checked, so the name and type are recorded and consumed by the frame layout pass. */
typedef struct {
    struct FuncDef *fn;
    const char    *name;
    Type          *type;
    int            line;
} CoroBind;


/* A local that a `return` moved, with the line the mark recorded; see `Checker.moveLog`. */
typedef struct {
    Sym  *sym;
    int   line;
} MoveMark;


/** One memo entry of the borrow-depth walk (see `borrowDepthAnywhere`).
 *
 * The walk follows every `EX_IDENT` back to the expression that produced its value, so the
 * same subexpression is reached once per reference to it. In a body that keeps updating a
 * variable (`x = x * 3 + j`) that is an exponential number of visits for a linear tree; the
 * memo makes it one visit per (expression, hop count, phase). */
typedef struct {
    Expr        *site;   /* value the entry describes; NULL in an unused slot */
    unsigned     gen;    /* `Checker.bmemoGen` of the walk that filled the slot */
    int          hops;   /* hop count the value was reached with (part of the key) */
    int          depth;  /* deepest borrow found inside the value */
    unsigned char phase; /* 0 = the value itself, 1 = one of its children */
    unsigned char any;   /* some part of the value borrows */
} BorrowMemo;

enum { CHECK_STMT_DEPTH = 256 };

typedef struct {
    Ctx *context;
    int line;
    SourceSpan span;
} CheckOrigin;

typedef struct Checker {
    CheckOrigin origin;
    Vec checkedSignatures; /* original staged bodies checked for unused parameters */
    struct GenerationSite *generations; /* per concrete staged body, scanned only for diagnostics */

    /* Only a whole statement or return operand can currently terminate via a never call. */
    Expr *terminalExpr;

    Vec         moveLog;       /* MoveMark: symbols a `return` moved, with the recorded line */


    Vec      coroBinds;        /* `var x = yield e` bindings (CoroBind), consumed by coroFrameLay */

    Ctx       *ctx;         /* parser and module context, for diagnostics and lookup */
    Arena     *arena;       /* arena the checker allocates its own bookkeeping from */
    TypeTable *tt;          /* type table of the module being checked */
    Module    *m;           /* the module being checked */
    struct FunctionIndex *functionIndex; /* after type procedures leave the runtime list */
    Vec        scopes;      /* Scope*, innermost last */
    FuncDef   *curFunc;     /* body being checked, or NULL outside a function body */
    /* True while the body of a `@comptime` function is being checked. That body is build-time
     * code: references, heap allocation, loops and calls with run-time arguments are all ordinary
     * there. The boundary rules apply to the value the body hands back, not to how it gets there. */
    bool        inComptime;
    bool        ctArgument;  /* proving the input of a native build request */
    bool        ctArm;       /* only the selected value arm may execute */
    /* `-fallow-c`: the driver is compiling the compiler fixtures, where the standard-library
     * rule that a C body is only allowed in the library is waived. The rule exists so that user
     * code cannot hide C in an extC program; the fixtures need the diagnostics exercised. */
    bool        allowC;
    Vec       *curParams;   /* names of the type parameters in scope, NULL outside a
                             * generic context */
    Vec        opChecks;    /* OpCheck*: overloadable operators deferred to instantiation */
    Vec        methodChecks; /* MethodCheck*: method calls on a type parameter */
    Vec        deferredUses; /* DeferredUse*: uses of such a call's result, re-checked */
    /* Explicit type arguments written at a call site (`f<i32>(...)`): the node plus the arguments.
     * The `EX_GENCALL` path rewrites itself into an ordinary `EX_CALL`, and inference has to start
     * from these written arguments; otherwise the written form would be pure decoration and would
     * work only where inference happened to succeed anyway. Kept **here** and not as a field on
     * `Expr`: that union is not zeroed for every node kind, so a field only one path sets reads as
     * garbage on the others. */
    Vec        explicitTargs; /* ExplicitTargs* */
    /* Instances of generic free functions: `fn f<T>` gets one instance per set of type
     * arguments. They are created here, at the call site that infers the arguments, and
     * the code generator emits them as ordinary functions. */
    Vec        funcInsts;   /* FuncDef*, with tmpl/targs/instName filled in */
    Vec        globals;     /* Sym* for module-level bindings (depth 0). They are not in
                             * `scopes`; see the comment in `lookup` */
    /* Name index over `globals`, kept in step by `globalsInsert`. `lookup` runs
     * hundreds of thousands of times per module and the module-level table holds every
     * prelude binding plus every import, so a linear scan there was the hottest compare
     * loop in the checker. Open addressing; the first declaration of a name wins, which
     * is what the forward scan it replaces did too. */
    Sym      **gsymSlots;
    size_t     gsymCap, gsymLen;
    /* Binding stack of the current `promoteFieldsAt` walk (cycle guard).
 *
 * Source tables can form cycles (`a = b  b = a`, or two structs' field tables pointing at each
 * other), so following the source chain would recurse forever. Visiting a binding once per walk
 * is enough: the requirement has already been applied along that path. The storage holds 64
 * entries and is used as a stack, so it needs no clearing. */
    Sym       *fsChain[64];
    int        fsDepth;
    /* The value currently being stored somewhere.
     *
     * `noteFieldDepthWrite` records which value wrote a field, and its callers already
     * hold that value; passing it through a field keeps the signature of that function
     * unchanged, which would otherwise ripple through every call site. */
    Expr      *curStoreVal;
    struct IntegerFact *integerFacts; /* lexical, scoped by binding identity */
    size_t     integerLoop;
    Vec        nameUses;    /* NameUse*: how often each name is used in the current
                             * function, for the C name generator */
    Vec        moduleNames;     /* const char*, sorted; the sort enables a compile-time
                                 * lookup optimization */
    size_t     moduleNamesFuncs;   /* the module vectors' lengths when `moduleNames` was built */
    size_t     moduleNamesStructs;
    size_t     moduleNamesTypes;
    size_t     moduleNamesGlobals;
    /* Non-null narrowing for `?ref T`: which bindings are known not to be null at the
     * current position.
     *
     * A nullable reference may not be dereferenced before it has been shown to be
     * non-null, and the only way to show that is a comparison with null inside an `if`.
     * Narrowing is lexical, so it unwinds together with pushScope and popScope, and it
     * generates no runtime check at all: what the compiler can prove leaves no trace in
     * the generated code. */
    /* Non-zero while the current position cannot emit a statement prefix, which makes
     * every `??` that needs one an error. Two positions behave that way: the condition
     * of a `while`, where a hoisted prefix would be evaluated once before the loop
     * instead of once per round, and a global initializer, which has no statement to
     * hang a prefix on. */
    /* Checks deferred out of a generic body.
     *
     * A generic body is checked once, as a template, with `T` opaque, so every rule of
     * the form "only check this when the type carries a reference" returns early and an
     * instantiation with `T = slice<u8>` is never checked at all. The depth is therefore
     * computed when the rule is recorded, assuming that `T` may carry a reference, while
     * the scope is still open and `lookup` still works; instantiation then only has to
     * answer whether `T` really carries one.
     *
     * Deferring the depth computation itself does not work: the function scope is gone
     * by then, `lookup` cannot find the parameters, the depth comes out as 0 and the
     * check silently stops working. */
    Vec        refChecks;   /* RefCheck*: reference rules re-run at instantiation */
    /* Functions the `par` / `spawn` safety walk is currently inside. A recursive target re-enters
     * a body that is already being checked; the property under test is the same one, so the walk
     * answers "safe" there instead of refusing at the depth cap. */
    Vec        parChain;       /* FuncDef* */
    /* Memo table of the borrow-depth walk. Keyed by (expression, hop count, phase) and
     * reset by bumping `bmemoGen`: the walk is pure within one top-level query, so the
     * entries do not have to be cleared. Grows by doubling and is never shrunk. */
    BorrowMemo *bmemo;
    size_t      bmemoCap;   /* power of two; 0 before the first walk */
    size_t      bmemoLen;
    unsigned    bmemoGen;
    /* Merging of candidate regions for "possible cycles" (see `CycleMerge`): the allocation sites a
 * possible-cycle heap reference write's host binding may point at are collected after the DFA
 * (while `lookup` still works) and merged after the global level solve. */
    Vec        callChecks;  /* CallCheck*: call sites resolved at instantiation */
    Vec       *substParams; /* type arguments substituted while an instance is being
                             * re-checked, NULL when not re-checking */
    Vec       *substArgs;
    /* How many allocation sites have been created so far. A loop condition asks for the
     * difference across its own check to learn whether it allocates at all (`Stmt.condAllocs`),
     * which is what decides between the plain `while (cond)` and the per-round-release shape. */
    int        allocSites;
    CheckPhase phase;      /* see the "phase contract" above: misuse is caught by an assert */
    /* Depth of the expression walk right now, for the "expression too deep" guard.
     *
     * The parser bounds *syntactic* nesting (`PARSE_DEPTH_LIMIT` levels of parentheses), but a
     * flat left-associative chain (`1 + 1 + ... + 1`) builds an AST just as deep without any
     * nesting in the source, and every recursive pass over that AST -- the checker, the escape
     * side, the level pass, the code generator -- then descends once per operand. Counting the
     * walk bounds the depth of whatever the AST turns out to be, so the compiler reports a
     * diagnostic instead of overflowing the C stack. */
    int        exprDepth;
    /* Lexical depth of the innermost loop body, or 0 when the walk is not inside a loop.
     *
     * A binding whose `depth` is at least this number was declared inside that loop body,
     * so its storage is released when the iteration ends. A binding with a smaller depth
     * belongs to an enclosing block and outlives the whole loop: writing a fresh `new`
     * into it inside the loop keeps every buffer alive until that block exits, which is
     * the shape the "buffer kept across iterations" warning points at (see the `ST_ASSIGN`
     * case in `checkStmt`). */
    int        loopBodyDepth;
    bool       fxOn;          /* `EXTC_DBG_FX`, read once per pass */
    long       fxEffCalls, fxEffEdges;          /* `computeEffectsTransitive` */
    long       fxEffCached;   /* those calls answered from the memo instead of recursing */
    unsigned   stmtDepth; /* syntax recursion, including unbraced else-if chains */
    Vec        narrow;      /* const char*: non-null facts, NULL for revoked entries */
    Expr      *declaredSlot;  /* examine this place's declared type on a write or null test */
    struct NarrowLoop *narrowLoop;  /* loop entry obligations, innermost first */
    bool       narrowDead; /* unreachable code contributes no loop edges or reads */
    /* A conjunction hands its surviving facts to its immediate consumer. */
    struct { Expr *test; const char **facts; size_t factCount; } trueFacts;
    Vec        narrowMarks; /* size_t: length of `narrow` when each scope was entered;
                             * popping the scope truncates `narrow` back to it */

    /* How many **domains** the checker is inside right now (`sched::run { … }`,
    * `par::pool(n) { … }`). `ext` is legal only when this is non-zero: outside a domain there is
    * nobody to hand the task to, and that is a compile error rather than a runtime surprise. */
    int        domainDepth;
    /* **The nearest domain** (`d.run { … }`), i.e. the receiver expression whose block we are
     * checking right now. The scope rule is "`ext` hands the task to the nearest domain", which is a
     * stack; saving and restoring this one field around a block *is* that stack, with no allocation.
     * NULL means "no domain in scope", and that is a compile error at the `ext`. */
    Expr      *curDom;
    /* The innermost lambda's explicit permissions apply to references formed
     * inside its body, even before the environment fields have been built. */
    Expr      *activeLambda;
    size_t     lambdaBoundary;
    /* How many lambda environments this compilation has generated, for unique names. */
    int        lamSeq;

    /* The **return** type expected by the context of the expression being checked (the
 * `pair<i64, u8>` in `var p: pair<i64, u8> = dup(3, u8(4))`). Used only to fill in inference for
 * generic calls whose type arguments appear in the return type alone; `checkInto` replaces it when
 * descending into the arguments or subexpressions of the checked expression. NULL = no context. */
    Type      *expectRet;

    Type *tI32, *tI64, *tF64, *tBool;  /* cached primitive types */
    StructDef *sliceDef;/* declaration of `slice<T>` from the prelude, which is the view
                         * protocol */
    Type *tSliceU8;     /* type of a string literal: `slice<u8>` */
    /* ---- tasks / channels (generic concurrency; the design page in the docs ----
     * The two marker types are declared in the prelude; the methods that make them usable
     * (`join`, `send`, ...) are synthesised once per program by `ckThreadsSetup`, the same way
     * the coroutine protocol is. `nurseryDepth` is the scoping rule for `spawn`: a task is
     * created, joined and forgotten inside one nursery block, so the depth being zero is what
     * makes `spawn` illegal and what makes a `task<T>` handle in an annotation an escape. */
    StructDef **providers; /* Canonical prelude identities, never inferred from layout. */
    StructDef *completionType;
    Type      *tUnit;           /* prelude `unit`: the element of a `task` whose call returns void */
    int        nurseryDepth;    /* > 0 inside a `nursery { ... }` body */

    /* `break`/`continue` reach for the nearest **enclosing** loop, so the only way they could
     * leave a nursery is by binding to a loop outside it. Tracking the loop depth since the
     * nursery opened is what tells the two cases apart: at depth 0, such a statement would jump
     * out of the block while the tasks it started are still running. */
    int        nurseryLoopDepth;
    /* Set while `ckSpawnCall` runs the ordinary call check underneath the `spawn` prefix. The
     * call node carries the flag permanently -- the parser builds the tree that way and the tree
     * is frozen after that -- so the checker records "the spawn check is in progress" here
     * instead of writing the node. */
    int        inSpawnCall;
} Checker;

/** @brief Resolve the authority of a nominal prelude definition. */
static inline ProviderFamily ckProviderRole(const Checker *c, const StructDef *owner) {
    if (owner && c->providers)
        for (size_t n = 0; n < c->tt->providers->families.len; ++n)
            if (c->providers[n] == owner)
                return *(ProviderFamily *)vecAt(&c->tt->providers->families, n);
    return PROVIDER_DATA;
}

/** @brief Return the named parameter index, or -1 when absent. */
int paramIndexByName(FuncDef *f, const char *name);

/* One reference rule deferred to instantiation. */
typedef struct {
    Expr       *val;     /* the value being checked */
    Expr       *target;  /* non-NULL when the value is being stored into this target */
    int         at;      /* destination depth, computed at record time while the scope
                          * still existed */
    int         depth;   /* depth of the references in the value, computed the same way
                          * and assuming `T` may carry a reference */
    bool        borrowed;/* whether the value is borrowed, computed the same way */
    /* A second kind of deferred rule: the zero value.
     *
     * `var local: T` with no initializer looks harmless while `T` is opaque, but the
     * instantiation `T = slice<u8>` produces a null reference, and the language promises
     * that a `ref` is never null. */
    bool        isZero;
    /* A third kind: the size in `new T[n]`.
     *
     * While a body is a template, `T` has no size, so the check can neither pass nor
     * fail; it is recorded and then run for every concrete instantiation. */
    bool        isNewSize;
    bool        isDerived;
    DerivedUse  derivedUse;
    const char *derivedScope;
    /* A fourth kind: an owning value stored into a **view element**.
     *
     * A container's element storage is a plain array: the store copies the bytes and no hook runs
     * for the copy, so a value that owns a reservation would be released twice. While the body is
     * a template the element type is opaque, so the decision waits for the instance -- see
     * `runRefCheck`. */
    bool        viewElem;
    /* Whether that store is a **move**: a plain name hands its ownership over to the slot (the
     * concrete decision, with the symbol marked moved, is in `checkStoreEscape`), and a
     * temporary has no owner to drop it. Only a move is allowed; anything else stays rejected. */
    bool        viewMove;
    Type       *declType;/* declared type the deferred rule applies to */
    int         line;    /* source line to report */
    const char *what;    /* short noun phrase naming the operation, for the diagnostic */
    FuncDef    *func;    /* the generic function this rule belongs to */
    Ctx        *ctx;     /* the file this store was written in: the diagnostic names it */
} RefCheck;

/* Classification of "write into a reference slot" at an assignment site, recorded in the
 * statement's result slot (`anSetStoreRefKind`) and read by `computeFnAcyclic` after the body walk.
 * The four criteria:
 *   (i)   object freshly allocated in this frame (`new T` / `alloc<T>(n)`)
 *   (ii)  write of `null`
 *   (iii) the value's level is **strictly greater** than the host's (the value lives shorter, so a
 *         back edge is impossible)
 *   (i')  the value comes from a call whose callee is also acyclic **and** whose return value is
 *         provably freshly allocated (`SR_CALL`)
 *   (iv)  the reference lives only in the heap slot being counted (writing a reference-typed
 *         local/parameter other than at its declaration initializer => rejected)
 *   (v)   the **types** make a cycle impossible: the slot's type cannot reach the host object's
 *         type in the type graph (`planTypeGraphSlotMayReach`). A store adds exactly one
 *         object-graph edge `host -> written`, so a cycle needs a path from the written type back
 *         to the host type; with none the store cannot close a cycle however the value was
 *         produced (a factory result, a loop variable, a value copied out of another slot). This
 *         is the rule that lets an acyclic unit leave the sweep tier even when its stores take
 *         their values from anywhere.
 * Classification runs while scopes are still open (comparing levels needs `Sym`), because `lookup`
 * is unavailable after the body walk. */
enum {
    SR_NONE  = 0,   /* not a reference-slot store, or the walk did not reach this site (treated as rejected) */
    SR_LOCAL = 1,   /* the reference slot is on the stack (local, parameter, field of a local aggregate): (iv) rejects */
    SR_NULL  = 2,   /* (ii) */
    SR_FRESH = 3,   /* (i) */
    SR_LAYER = 4,   /* (iii) */
    SR_CALL  = 5,   /* (i'): the value comes from a call; wait for the callee's verdict */
    SR_TYPE  = 6,   /* (v): the written type cannot reach the host type, so no cycle can close */
    SR_BAD   = 7    /* none of (i)(ii)(iii)(i')(v) holds */
};


/* An operator use on a type parameter, deferred to instantiation: recorded while an
 * expression is checked and consumed by the pass that runs afterwards.
 *
 * On the template `T` is opaque, so whether it supports the operator is only answerable per
 * instance; the comparison, ordering and arithmetic operators all use this record. `op` carries
 * which operator it was, and the consumer re-asks the same predicate the concrete-type path
 * uses.
 *
 * `func` is the function the expression belongs to, which is how the consumer asks
 * whether that function was ever called. */
typedef struct { Expr *node; StructDef *owner; const char *op; FuncDef *func; Vec *patterns; } OpCheck;
/** @brief Check value patterns after substituting an opaque type parameter. */
bool ckMatchInstance(Checker *c, Expr *subject, Vec *arms, Type *type, int line);

/* A method call on a type parameter, deferred to instantiation.
 *
 * While a template is checked `T` is opaque, so `k.hash()` has no method to resolve: which
 * method it means is decided by whatever the instance substitutes for `K`. Recording it here
 * and resolving per instance is also the only place a good diagnostic can come from -- only
 * the instance knows whether its type defines the method at all.
 *
 * The template pass hands back the error type for such a call: the statement keeps checking
 * and `checkAssignable` waves an error type through, while the instance pass is the one that
 * decides -- and it names the instance, exactly as `OpCheck` does.
 *
 * `nargs` is the number of arguments written at the call, so the instance pass can report an
 * arity mismatch instead of letting it reach the C compiler. `func` is the template holding the
 * call, which is how the driver picks the instances this record applies to. */
typedef struct {
    Expr       *node;     /* the EX_METHOD node */
    StructDef  *owner;    /* enclosing generic struct/enum, or NULL inside a free function */
    const char *name;     /* the method name being called */
    size_t      nargs;    /* arguments written at the call site */
    FuncDef    *func;     /* the template function the call sits in */
} MethodCheck;

/* A call written `f<i32>(...)`: what the rewrite to `EX_CALL` must hand to inference. */
typedef struct {
    Expr *node;      /* the call node the arguments belong to */
    Vec   targs;     /* Type*: the written arguments, in declaration order */
} ExplicitTargs;

/* A use of a deferred method call's RESULT, re-checked at instantiation.
 *
 * On the template, `k.hash()` hands back the error type (`MethodCheck` explains why), and
 * `checkAssignable` waves an error type through, which keeps the template pass from inventing
 * errors. But "no error here" must not be the last word: `fn f<T>(x: T) -> i8 { return
 * x.hash() }` must be rejected as a lossy conversion when the instance's `hash` returns `i64`,
 * exactly as the same code written on a concrete type is.
 *
 * The expected type IS known at the use site, so it is recorded here and checked again per
 * instance, once the real signature is resolvable. `want` is that expected type; `call` is the
 * deferred call the value came from. */
typedef struct {
    Expr      *call;      /* the expression the value came from: a method call deferred to
                           * instantiation, or any expression whose type is a **type parameter**
                           * (the two shapes `checkAssignable` records below) */
    Type      *want;      /* the type the context expects */
    StructDef *owner;     /* enclosing generic struct/enum, or NULL in a free function */
    FuncDef   *func;      /* the template holding the use, which picks the instances */
} DeferredUse;

/* A call site whose resolution is deferred to instantiation.
 *
 * In `fn twice<T>(x: T) -> T { return idOf(x) }` the template is checked with `T`
 * opaque, so the type argument of `idOf` is `T` itself and no correct instance can be
 * built at that moment: the only one available would be `idOf_T`, an instance that
 * still takes a type parameter. This is the same family of problem as `RefCheck` and
 * `OpCheck` and is solved the same way: record it while the template is checked and
 * resolve it again for each instantiation.
 *
 * Skipping the checks that follow is not an option, because the rest of the template
 * body uses the type of `e->func` to check arguments and to compute the return type, so
 * some signature has to be available. A provisional instance with `T` as its argument
 * is therefore created, which is self-consistent because `T` is used as an opaque type,
 * and instantiation later points `e->func` at the concrete instance.
 *
 * The difference from `RefCheck` is that this rewrites `e->func` in the AST, so it has
 * to run in the context of the instance being re-checked. That context already exists,
 * because the re-check pass sets `c.substParams` and `c.substArgs`. */
typedef struct {
    Expr    *node;      /* the EX_CALL / EX_METHOD / EX_ASSOC node */
    FuncDef *tmpl;      /* the template being called: a free function or a method of a
                         * generic type */
    Vec      targs;     /* arguments inferred while the template was checked; they may
                         * contain `T` and have to be passed through `tsub` */
    FuncDef *func;      /* the template function this entry belongs to, which decides
                         * the instances it applies to */
} CallCheck;

/* -------------------------------------------------- cross-file prototypes
 *
 * The prototypes that cross between the `check_*.c` files. Each signature is written here
 * once, and its definition lives in exactly one of those files. */

/**
 * @brief Build an integer constant expression node.
 *
 * The type is always `i32`. The checker uses it to fill in slice bounds the user omitted, so that
 * codegen sees two literal bounds and knows the range needs no run-time check.
 *
 * @param c     Checker; the node is allocated from its arena.
 * @param v     Constant value.
 * @param line  Source line number.
 * @return      The new `EX_INT` node.
 */
 Expr *intLit (Checker *c, long long int v, int line);
/**
 * @brief Find a field by name in a struct definition.
 *
 * @param sd    Struct definition to search.
 * @param name  Field name.
 * @return      The matching field definition; NULL when no field has that name.
 */
 FieldDef *findField (StructDef *sd, const char *name);
/** @brief Resolve a field and return its declaration index on success. */
 FieldDef *findFieldAt(StructDef *sd, const char *name, size_t *index);
/**
 * @brief Find a module-level function by name.
 *
 * Instances of generic functions are not names a program can write, so they never match; the
 * template itself may.
 *
 * @param c     Checker.
 * @param name  Already-flattened function name.
 * @return      The matching template or ordinary function; NULL when there is none.
 */
 FuncDef *findFunc (Checker *c, const char *name);
/** @brief Build the declaration-order index for the current module. */
 void ckIndexFunctions(Checker *c);
/** @brief Find the first declaration, excluding generated instances, or SIZE_MAX. */
 size_t ckFirstFunction(Checker *c, const char *name);
/** @brief Follow declarations with the same spelling in source order. */
 size_t ckNextFunction(Checker *c, size_t index);
/**
 * @brief Find a method by name on a type.
 *
 * Methods hang off the type's own definition body, so free functions of the same name are not
 * considered; the methods in `Type.mholder` are more specific than the definition body, so they
 * are searched first.
 *
 * @param st    Type to search.
 * @param name  Method name.
 * @return      The matching method definition; NULL when there is none.
 */
 FuncDef *findMethod (Type *st, const char *name);
/**
 * @brief Find a type's operator method, falling back to another name when necessary.
 *
 * `!=` falls back to `==` when it has no method of its own, and codegen implements it by
 * negating that.
 *
 * @param tt        Type table; arguments of a generic receiver are substituted here.
 * @param b         Type with outer wrappers already stripped.
 * @param sym       Operator name to find, such as `==`, `<`, `<<`.
 * @param rhs       Right operand type; the operator must match it exactly.
 * @param fallback  Operator name to try when `sym` is absent; NULL when no fallback is wanted.
 * @return          The matching method definition; NULL when neither name matches the operand.
 */
 FuncDef *findOp (TypeTable *tt, Type *b, const char *sym, Type *rhs, const char *fallback);
/**
 * @brief Find the operator method on a type whose right operand type matches exactly.
 *
 * A type may define several methods under the same operator name; the signature shape is fixed to
 * `self: ref T` plus one operand, so only the operand type tells them apart. Methods of generic
 * types are written with the defining type's parameters, so the receiver's type arguments are
 * substituted before comparing.
 *
 * @param tt    Type table, for substituting a generic receiver's arguments.
 * @param st    Type whose methods are searched.
 * @param name  Operator name, such as `<<`.
 * @param rhs   Right operand type; NULL means match by name only and take the first method.
 * @return      The matching method definition; NULL when the type has no such operator.
 */
 FuncDef *findOperator (TypeTable *tt, Type *st, const char *name, Type *rhs);
/**
 * @brief Fetch the struct definition behind a type.
 *
 * Both `TY_STRUCT` and `TY_GENERIC` point at a `StructDef`; other types have none.
 *
 * @param t  Type to inspect.
 * @return   The corresponding struct definition; NULL when the type is NULL or of another kind.
 */
 StructDef *structOf (Type *t);

/**
 * @brief Warn when a binding position copies a `@sharesStorage` type by value.
 *
 * Such a copy gives a second name to one piece of storage: a write through one is visible through
 * the other, and releasing one leaves the other dangling. Only shapes that copy an existing value
 * are reported, not newly constructed values; copies in the library's own code are not reported.
 *
 * @param c  Checker, for reporting the diagnostic.
 * @param e  Expression in value position.
 * @param t  Its type.
 */
void warnSharedCopy(Checker *c, Expr *e, Type *t);

/**
 * @brief Warn when an existing `@sharesStorage` value is handed over by value.
 *
 * Handing over an existing value makes the caller and this frame share the same storage; a value
 * freshly constructed in this function body is a transfer and is not reported. The test is the
 * position of the binding declaration's line number relative to the signature's line number.
 * Returns in the library's own code are not reported.
 *
 * @param c  Checker, for reporting the diagnostic.
 * @param e  Expression being returned.
 * @param t  Its type.
 */
void warnSharedReturn(Checker *c, Expr *e, Type *t);
/**
 * @brief Declare a binding in the innermost scope and return it.
 *
 * A reference-typed binding starts with its slot's depth as the point-to depth, which the party
 * that knows the initializer then narrows. The caller is responsible for writing the generated C
 * name back into the AST.
 *
 * @param c       Checker.
 * @param name    Name in the source; the generated C name is derived from it.
 * @param t       Declared type.
 * @param mut     `var` is true, `let` is false.
 * @param shadow  Whether a binding of the same name may shadow one already in this scope.
 * @param line    Source line number, for diagnostics.
 * @param depth   Lexical depth of the new binding.
 * @return        The new binding; the existing one when a duplicate `var` is rejected.
 */
 Sym *declare (Checker *c, const char *name, Type *t, _Bool mut, _Bool shadow, int line, int depth);
/**
 * @brief Resolve a binding by name, searching the innermost scope first and module-level bindings
 *        last.
 *
 * A later `let` in the same scope wins, so the scan runs backwards. Module-level bindings live in
 * their own table rather than taking a scope, otherwise every function body would gain a level
 * from the globals.
 *
 * @param c     Checker.
 * @param name  Source name to resolve.
 * @return      The innermost binding of that name; NULL when there is none.
 */
 Sym *lookup (Checker *c, const char *name);

 /** @brief Probe only after the concrete signature and parameter scope are available. */
 bool ckReplayProcedure(Checker *c, FuncDef *f);
 /** @brief Publish a checked body only if the probe covered all of its dependencies. */
 void ckRecordProcedure(Checker *c, FuncDef *f);

/**
 * @brief Add a module-level binding to the name index behind `lookup`.
 *
 * Call this for every `Sym` pushed onto `c->globals`; the linear scan in `lookup`
 * stays as a fallback, so a missed call costs speed, never correctness.
 */
void globalsInsert(Checker *c, Sym *s);

/** A view bound in a block, tracked so growth underneath it can be rejected. */

/**
 * @brief Report growth of a container that a still-used view of the block borrows from.
 *
 * @param c      Checker.
 * @param lv     Views bound so far in this block.
 * @param stmts  The block's statements.
 * @param i      Index of the statement about to be checked.
 */
/**
 * @brief Whether an expression produces a view of storage that its container can move.
 *
 * @param c      The checker; unused by the predicate itself, kept for uniformity.
 * @param e      The expression to classify.
 * @param owner  Receives the container's type name, or NULL.
 * @return       true when the value is a view of movable storage.
 */
bool ckHoldsMovingView(Checker *c, Expr *e, const char **owner);

/** @brief The variable a moving view is borrowed from, when the receiver is a plain name. */
bool ckHoldsMovingViewOf(Checker *c, Expr *e, const char **varName);

/**
 * @brief Whether storage of this type can be handed back while a view of it is still live.
 *
 * @param c  The checker.
 * @param t  Type to classify.
 * @return   true when a view of this type can outlive the storage it points at.
 */
bool ckStorageCanMove(Checker *c, Type *t);

/** @brief Test lexical ownership of a binding outside the currently checked MIR lambda. */
bool ckLambdaOuter(Checker *c, Sym *sy);
/** @brief Test whether the active lambda owns a writable snapshot of an outer binding. */
bool ckMutableSnapshot(Checker *c, Sym *sy);

/**
 * @brief Diagnose a returned view into a container released on leaving this frame.
 *
 * @param c     Checker.
 * @param e     Returned value, including aggregate members.
 * @param line  Source line of the return.
 * @return      True when a diagnostic was reported.
 */
bool ckReturnViewOfFrame(Checker *c, Expr *e, int line);

/**
 * @brief Whether an argument hands over a view whose container can move its storage.
 *
 * @param c      The checker.
 * @param e      The argument expression.
 * @param owner  Receives a printable name for the container, or NULL.
 * @return       true when the argument is a view of movable storage.
 */
bool ckViewOfMovableStorage(Checker *c, Expr *e, const char **owner);

/**
 * @brief Whether this expression is a call shape that carries a callee.
 *
 * The three call kinds plus the two operators: after checking, an operator that resolved to a
 * method has exactly the shape of a method call -- `planCallee` points at the selected operator
 * method, the hidden arena/zone arguments live on the same node, and codegen emits the same call.
 * Every walk that asks for the callee must accept all five; the pool-level bugs that motivated
 * this predicate all came from one walk accepting `EX_CALL`/`EX_METHOD` and not the operators.
 *
 * `EX_NEW` carries a callee only when the context asked for a `@buffer` type: then the `new`
 * stands for that type's constructor, and the closures must see the edge.
 *
 * @param e  Expression; NULL allowed.
 * @return   True when the node names a callee (possibly one that is not resolved yet).
 */
bool exprCarriesCallee(const Expr *e);

/**
 * @brief Whether this node can only be a call: `EX_CALL`, `EX_METHOD`, `EX_ASSOC`.
 *
 * The narrower companion of `exprCarriesCallee`, for questions about a call whose callee is *not
 * resolved*. An operator with no callee is not "unknown" -- it is a builtin arithmetic node with
 * no hidden arguments -- so treating it as an unresolved call marks the enclosing function's
 * effects incomplete and turns into false rejections at every call of that function.
 *
 * @param e  Expression; NULL allowed.
 * @return   True for the three call kinds.
 */
bool exprIsCallKind(const Expr *e);

/**
 * @brief Whether a call to this method name can move the receiver's storage.
 *
 * @param n  Method name, or NULL.
 * @param receiver  Static receiver type, or NULL before resolution.
 * @return   true for growing operations (`push`, `append`, `grow`, ...).
 */
bool ckGrowMethodName(const char *n, Type *receiver);
/* The binding at the root of a place, found by walking through fields, indexes and slices; NULL
 * when the place is not rooted in a binding. */
/* ---------------------------------------------------------------- Phase contract
 *
 * `checkModule` is a **pipeline**, and the phase is explicit state (`Checker.phase`):
 *
 *   | Phase | When | What it sees | What it **cannot** see => what must remember it |
 *   |---|---|---|---|
 *   | `PHASE_DECLS` | struct/enum/trait/`@export`/C-ABI checks | declaration tables, type table | any fact about function bodies |
 *   | `PHASE_BODIES` | one function body at a time | **scopes** (`lookup`/`placeRoot` work), `stores`, every `recordXxx` recorder | effect summaries (not computed yet, or only from signatures), `makesPool` |
 *   | `PHASE_POST` | finish deferred calls and replay generic constraints | recorded bindings, effects and instantiations | lexical scopes |
 *
 * So anything in `PHASE_POST` that must identify something has to use information **recorded on
 * the node or symbol** (`identBindOf`, `FuncDef.paramSyms`), never `lookup`. `lookup`/`placeRoot`
 * require scopes: in a debug build (`EXTC_DBG=1`), calling them from `PHASE_POST` aborts on the
 * spot and names the offending line instead of silently returning an "unrecognized" answer.
 * Conversely, `PHASE_BODIES` must not read quantities that only hold after that phase (such as
 * `makesPool`): facts that are not computable yet belong in a deferred mechanism such as
 * `recordLvlFact`. */

/* ---------------------------------------------------------------- Depth / identity: four questions
 *
 * The single authority for **which question, which function, which polarity**.
 *
 * **Unknown (⊤)**: `DEPTH_UNKNOWN` -- it means "**cannot prove it lives long enough**", so on the
 * **comparison** side it must lead to **rejection**. It is not `0`: `0` in this repository means
 * "lives longest" = the **accept** direction. It may appear only in comparisons/records and must
 * **not** be passed as a level to promotion (the `want` of `promoteInto2` is "which level to
 * promote to", not a depth).
 *   ① how deep is the storage? (the **places** `a`, `a.f`, `a[i]`)         -> `slotDepth`
 *   ② how deep is the thing the value points at? (the **values** `p`, `f(x)`) -> `targetDepth`
 *   ③ what is the **binding** at this root? (identity, not spelling)      -> `placeRoot` (scope lookup)
 *                                                                         -> `rootSymNoScope`/`identBindOf` (node only)
 *   ④ what is the **name** at this root? (diagnostics)                    -> `placeRootName`
 *
 * **Polarity contract (the most important one)**: ①② return a **depth**, where `0` = "lives
 * longest" (globals, the parameter's pointee, caller-chosen places); **a smaller number lives
 * longer**. Any "cannot tell" fallback must land on the **longer-lived** side, or reject outright.
 *
 * One fact, one name: **new code must not** write a fourth "take the root of an expression" loop;
 * when another step combination is needed, pass an `EXTC_ROOT_*` mask to `extcRootLeaf`. The step
 * differences between the three entry points are exactly these masks:
 *
 *   | Entry point | Steps | Hop limit | How `EX_IDENT` resolves |
 *   |---|---|---|---|
 *   | `placeRoot`      | FIELD INDEX SLICE | unlimited | scope lookup (`lookup`) |
 *   | `placeRootName`  | FIELD INDEX DEREF | unlimited | **syntactic name** (no resolution) |
 *   | `rootSymNoScope` | FIELD INDEX DEREF SIGN | 16 | binding on the node (`identBindOf`) |
 */
/* `planRetBorrowArg` answer meaning "the body named more than one source": the call site cannot
 * use a single argument, so it keeps the rule that reads every argument. */
#define RET_BORROW_CONFLICT  (-2)

/* Unknown depth (⊤): see the polarity contract in "Depth / identity" above -- comparisons treat it
 * as "deeper" (=> reject), and it must never be passed as a level to promotion. It is the safe
 * fallback at comparison sites: when it cannot prove life is long enough, it assumes it is not. */
#define DEPTH_UNKNOWN  (1 << 24)
/* Is this number "unknown"? */
#define depthIsUnknown(d)  ((d) == DEPTH_UNKNOWN || (d) > DEPTH_UNKNOWN)

#define EXTC_ROOT_FIELD  (1u << 0)
#define EXTC_ROOT_INDEX  (1u << 1)
#define EXTC_ROOT_SLICE  (1u << 2)
#define EXTC_ROOT_DEREF  (1u << 3)
#define EXTC_ROOT_SIGN   (1u << 4)

/**
 * @brief Walk down to the identifier node at the root, following only the steps a mask allows.
 *
 * Only the syntactic chain is followed: names are not resolved and scopes are not consulted, and
 * the returned node is guaranteed to be `EX_IDENT`. An empty mask or one with unknown bits is
 * rejected by an assert in debug builds; when no root is reached the caller conservatively treats
 * the expression as "not a place".
 *
 * @param e        Starting expression.
 * @param steps    Allowed step mask: an OR of `EXTC_ROOT_*` bits.
 * @param maxHops  Hop limit; <= 0 means unlimited.
 * @return         The identifier node at the root; NULL when no root is reached or the hop limit
 *                 is exceeded.
 */
Expr *extcRootLeaf(Expr *e, unsigned steps, int maxHops);

/**
 * @brief Resolve the binding at the root of a place expression.
 *
 * Walks fields, indexes, and slices down to the root identifier, then resolves it by scope lookup;
 * it therefore requires at least one open scope (asserted in debug builds). Called after every
 * scope is closed, it can only reach module-level bindings.
 *
 * @param c  Checker, which supplies the scope stack.
 * @param e  Place expression.
 * @return   The binding for the root identifier; NULL when no identifier is reached or the name
 *           does not resolve.
 */
 Sym *placeRoot (Checker *c, Expr *e);
/**
 * @brief Check an expression and write its type back onto the node, without dereferencing
 *        references.
 *
 * This is the entry point the rest of the checker uses; the result also stays in `e->type`. When
 * the expression contains a call, the statement effect flags are set so that `??` can decide
 * whether temporaries must be hoisted early.
 *
 * @param c  Checker.
 * @param e  Expression; NULL directly yields the error type.
 * @return   The expression's type; the error type when it cannot be determined, so a caller never
 *           sees a null type.
 */
 Type *checkExpr (Checker *c, Expr *e);
/** @brief Retain the declared nullability of the outer place for writes and explicit tests. */
Type *ckDeclaredSlot(Checker *c, Expr *place);
/**
 * @brief Check an expression against an expected type.
 *
 * When the expected type is option or result, bare constructors are completed first; when it is a
 * value type, copies of `@noCopy` values and borrowed results of stream operators are rejected. A
 * reference in a non-reference expected position is an error.
 *
 * @param c     Checker.
 * @param want  Type the context expects; NULL means any value will do.
 * @param e     Expression to check.
 * @return      The expression's type; the pointee type when a reference appears in value position
 *              (an error has been reported by then).
 */
 Type *checkInto (Checker *c, Type *want, Expr *e);
/**
 * @brief Check an expression that may be `e?`.
 *
 * `?` is legal only in a few statement positions; those positions come through this entry point,
 * and every other expression is checked in value position.
 *
 * @param c  Checker.
 * @param e  Expression, possibly an `EX_TRY` node.
 * @return   The payload type unwrapped by `?`, otherwise the value-position type.
 */
 Type *checkMaybeTry (Checker *c, Expr *e);

/**
 * @brief Reject keeping a borrowed result of a stream operator.
 *
 * @param c  Checker.
 * @param e  Initializer, argument, or return expression.
 * @return   True when it is a stream borrow and the error has been reported; false otherwise.
 */
 bool rejectStreamBorrow (Checker *c, Expr *e);

/**
 * @brief Tell whether an expression is the result of a stream operator that returns a reference.
 *
 * `fin >> x` hands back the same stream object rather than a new value; a shift's result type is
 * an integer, so it never matches.
 *
 * @param e  Expression to check.
 * @return   True when the expression is a binary operation starting with `<` or `>` whose type is
 *           a reference.
 */
 bool isStreamBorrow (Expr *e);
/**
 * @brief Check one argument of `print` or `println`; references are auto-dereferenced here.
 *
 * Printing a reference can only mean printing the value it points at, so this is the one remaining
 * value position that keeps automatic dereference.
 *
 * @param c  Checker.
 * @param e  Argument expression.
 * @return   Type of the printed value; when the argument is a reference, its pointee type, with
 *           the node marked as needing a dereference.
 */
 Type *checkPrintArg (Checker *c, Expr *e);
/**
 * @brief Check `e?` and forward failure to the enclosing function.
 *
 * The operand must be `option` or `result`, and the enclosing function must return the same kind;
 * for `result`, the error type must be identical as well. In `main`, with an operand that really
 * carries a payload, it unwraps directly and traps on failure.
 *
 * @param c  Checker.
 * @param e  The `?` expression.
 * @return   The unwrapped payload type; the error type when the operand or the enclosing return
 *           type does not fit.
 */
 Type *checkTryInner (Checker *c, Expr *e);
/**
 * @brief Check an expression in value position; a reference must be written as `*p`.
 *
 * Expressions that require a reference themselves, such as `ref x` and `alloc`, keep their
 * reference type; member selection navigates rather than reads a value, so it still sees through
 * references. `@noCopy` values are rejected here when copied.
 *
 * @param c  Checker.
 * @param e  Expression in value position.
 * @return   The value's type; the pointee type when a reference appears in value position (an
 *           error has been reported by then).
 */
 Type *checkValue (Checker *c, Expr *e);
/**
 * @brief Fetch the type of the k-th payload of a variant.
 *
 * When the enum is a generic instance, type parameters inside the payload type are substituted
 * with the instance's type arguments: in `maybe<i64>`, the payload of `just` is `i64`, not `T`.
 *
 * @param tt  Type table, used for substitution.
 * @param et  Enum instance type; a type that is not an instance yields the payload type as written.
 * @param v   Variant definition.
 * @param k   Payload index, starting at 0.
 * @return    Type of the payload at that position.
 */
 Type *payloadType (TypeTable *tt, Type *et, Variant *v, size_t k);
/**
 * @brief Build a `slice<elem>` type from the prelude's declaration.
 *
 * @param c     Checker, which holds the prelude's slice definition.
 * @param elem  Element type.
 * @return      The constructed view type; the error type when the prelude has no slice definition.
 */
 Type *sliceOf (Checker *c, Type *elem);
/**
 * @brief Desugar a whole-array assignment statement (`out = a + b` into an element-wise write
 *        loop); returns NULL when it does not apply.
 *
 * Neither the target nor the right-hand side has been checked yet: this function consults only the
 * name table, and on a match replaces the statement with a "length guard + write loop" block. The
 * caller writes the statement back into the statement table and then checks the replacement. Both
 * check paths, function body and block body, must call it.
 *
 * @param c  Checker.
 * @param s  Candidate statement.
 * @return   Replacement statement; NULL when it should not be desugared (the caller checks the
 *           original).
 */
Stmt *arrayAssignLower(Checker *c, Stmt *s);
/**
 * @brief Substitute the current instance's type arguments into a type.
 *
 * @param c  Checker; the substitution context is its parameter and argument tables.
 * @param t  Type to substitute into.
 * @return   The substituted type; `t` unchanged when no instantiation is in progress or `t` is
 *           NULL.
 */
 Type *tsub (Checker *c, Type *t);
/**
 * @brief Fetch the element type of a view type.
 *
 * The view protocol is two members, `data` and `len`; this recognizes it by the name `slice` with
 * exactly one type argument.
 *
 * @param t  Type to inspect.
 * @return   The element type; NULL when `t` is not a single-argument slice instance.
 */
 Type *viewElemOf (Type *t);

/**
 * @brief Record that method/operator `m` was used on this receiver type (needed only for generic
 *        struct receivers).
 *
 * A generic method body is shared by all instances, so a template-level use bit cannot tell which
 * instance really used it; the checker's instance replay and codegen both expand per instance, so
 * the concrete instance is recorded here.
 *
 * @param m  Template definition of the method/operator.
 * @param t  Receiver type (`ttBase` is taken; recorded only when it is a concrete instance of that
 *           struct).
 */
void ckNoteInstUse (FuncDef *m, Type *t);

/** @brief Find the unique visible `(i64) -> Owner<T>` factory for a checked `@buffer` initializer. */
FuncDef *ckBufferConstructor(Checker *c, Expr *site, StructDef *owner);

/**
 * @brief Find a variant by name in an enum definition.
 *
 * @param td    Enum definition to search.
 * @param name  Variant name.
 * @return      The matching variant; NULL when `td` is empty or has no such name.
 */
 Variant *findVariant (TypeDef *td, const char *name);
/**
 * @brief Read an expression as an integer literal.
 *
 * An integer literal wrapped in unary minus counts too, so a negative slice bound can be rejected
 * at compile time instead of at run time.
 *
 * @param e    Expression to read.
 * @param out  Receives the literal's value on success.
 * @return     True and writes `out` when `e` is an integer literal (possibly with unary minus);
 *             false otherwise.
 */
 _Bool asIntLit (Expr *e, long long int *out);
/**
 * @brief Check that a value of type `got` may be assigned where type `want` is expected.
 *
 * Only lossless conversions are implicit: widening, non-null reference to nullable reference,
 * dropping `mut`, and so on; every other conversion must be written by the user. This is the
 * single gate for assignments, arguments, field initializers, and payload values. An assignment
 * whose type mentions a type parameter is recorded and re-checked against the real type at
 * instantiation.
 *
 * @param c     Checker, for rendering types and reporting errors.
 * @param want  Expected type.
 * @param got   Type of the expression being assigned.
 * @param node  That expression, used for the line number and literal adaptation.
 * @param what  Description of the destination (such as "argument", "field `x`"); appears in the
 *              diagnostic.
 * @return      True when the assignment is legal; false when it is not (an error is reported).
 */
 _Bool checkAssignable (Checker *c, Type *want, Type *got, Expr *node, const char *what);
/**
 * @brief Check that a reference in a value does not live longer than the storage it is placed
 *        into.
 *
 * All allocation points in the value are promoted first, and only then is the depth comparison
 * made, because an early return on "shallow enough to look fine" would leave the allocation points
 * unconstrained. When the value type mentions a type parameter, a deferred check is recorded and
 * false is returned; it is decided at instantiation.
 *
 * @param c     Checker.
 * @param val   Value being stored or returned.
 * @param at    Destination depth; 0 means it must outlive this frame.
 * @param line  Source line number, for diagnostics.
 * @param what  The operation being checked; appears in the diagnostic.
 * @return      True when the value would leave a dangling reference (an error is reported);
 *              false otherwise.
 */
 _Bool checkEscape (Checker *c, Expr *val, int at, int line, const char *what);
/**
 * @brief Check every escape rule for one store.
 *
 * Beyond the depth rules, a borrowed value must not be stored where it outlives this call. When
 * the destination depth is 0 and the value traces back to a parameter and the destination also
 * traces back to a parameter, lifetime is judged at the call site instead. A value type that
 * mentions a type parameter gets a deferred check.
 *
 * @param c       Checker.
 * @param val     Value being stored.
 * @param target  Place it is stored into.
 * @param line    Source line number, for diagnostics.
 * @return        True when the store is rejected; false when it is allowed.
 */
 _Bool checkStoreEscape (Checker *c, Expr *val, Expr *target, int line);

/**
 * @brief Tell whether an expression contains `new` (or a generic `alloc<T>(n)`).
 *
 * The question the "buffer kept across iterations" warning asks: an assignment whose value
 * allocates is the one that can leave a buffer behind, while an assignment of an existing value
 * cannot. The walk shares the AST traversal with the allocation analyses, so a new expression
 * kind is covered in one place.
 *
 * @param e  Expression; NULL returns false.
 * @return   True when some node in the tree is `new` or `EX_GENCALL`.
 */
bool exprContainsNew(Expr *e);

/**
 * @brief Tell whether the write target is reached **through a named reference** (`(*a).f` / `*a`)
 *        and, if so, return that binding.
 *
 * The field slot of `(*a).f = v` hangs off `a` (`placeRoot` does not step through a dereference),
 * and promotion along a cycle or chain must reach from there into the field table of the object
 * being stored into.
 *
 * @param c  Checker.
 * @param e  Place expression of the write target.
 * @return   The named reference binding behind the final `*`; NULL otherwise.
 */
Sym *destDerefSym(Checker *c, Expr *e);

/**
 * @brief Tell whether C can compare values of this type directly.
 *
 * Numbers, `bool`, and payload-free enums (plain integers in C) can be compared directly; `str` is
 * excluded because its `==` would degrade to pointer comparison; an enum with payloads is a tagged
 * struct in C, and structs have no `==`.
 *
 * @param t  Type to classify.
 * @return   True when C's `==` compares values rather than addresses.
 */
 _Bool cmpIsNative (Type *t);
/**
 * @brief Tell whether an enum has at least one variant with a payload.
 *
 * @param td  Enum definition.
 * @return    True when some variant has a payload; false when `td` is empty or all variants are
 *            payload-free.
 */
 _Bool enumHasPayload (TypeDef *td);
/**
 * @brief Tell whether a name is a comparison operator.
 *
 * @param op  Operator name.
 * @return    True for one of `==`, `!=`, `<`, `<=`, `>`, `>=`.
 */
 _Bool isCmpOp (const char *op);
/**
 * @brief Tell whether a name is an equality operator.
 *
 * `==` and `!=` share one native-comparison rule, and `!=` is also rewritten as a negated `==`.
 *
 * @param op  Operator name.
 * @return    True for `==` or `!=`.
 */
 _Bool isEqualityOp (const char *op);
/**
 * @brief Tell whether a name is an overloadable operator that a type may define more than once.
 *
 * The overloadable set is the language's operator set and also the set the parser accepts as
 * method names; one predicate keeps the parser, the duplicate-definition check, and lookups from
 * disagreeing.
 *
 * @param name  Method name.
 * @return      True for comparison operators, arithmetic operators, and the stream operators
 *              `<<` and `>>`.
 */
 _Bool isOverloadableOp (const char *name);
/**
 * @brief Tell whether a name is an overloadable arithmetic operator.
 *
 * `-` means binary subtraction only: extC has no unary operator overloading, so a method named `-`
 * is reached only by `a - b`.
 *
 * @param op  Operator name.
 * @return    True for one of `+`, `-`, `*`, `/`, `%`.
 */
 _Bool isArithOp (const char *op);
/**
 * @brief Tell whether a name is a logical operator.
 *
 * @param op  Operator name.
 * @return    True for `&&` or `||`.
 */
 _Bool isLogicOp (const char *op);
/**
 * @brief Tell whether the address of this expression may be taken.
 *
 * A place is a binding, a field, `*p`, an element of a fixed-size array, or an element of a view
 * whose storage the current frame owns (`new T[n]` taken here). A container-owned view is refused:
 * growing the container resizes or replaces the plate behind it.
 *
 * @param c  Checker; storage provenance is looked up through it.
 * @param e  Expression.
 * @return   True when the expression is a place a reference may point at.
 */
 _Bool isLvalue (Checker *c, Expr *e);
/**
 * @brief Tell whether this expression names storage the current frame owns.
 *
 * @param c  Checker.
 * @param e  Expression.
 * @return   True for `new T[n]`, a slice of such a block, and a binding that holds one.
 */
 _Bool exprIsFrameStorage (Checker *c, Expr *e);
/**
 * @brief Tell whether a generated name is proven non-null at the current position.
 *
 * Non-null proofs follow bindings rather than the names written in the source, so the query uses
 * the binding's generated C name.
 *
 * @param c      Checker, which holds the proof table.
 * @param cname  The binding's generated C name.
 * @return       True when the proof is still valid; false when `cname` is NULL or was never
 *               proven.
 */
 _Bool isNarrowed (Checker *c, const char *cname);
/**
 * @brief Tell whether an expression is an integer or floating-point literal.
 *
 * @param e  Expression; must be non-NULL.
 * @return   True for `EX_INT` or `EX_FLOAT`, whose types are decided by context.
 */
 _Bool isNumericLit (Expr *e);
/**
 * @brief Tell whether an expression is a place.
 *
 * A place is a chain of bindings, fields, indexes, and slices. Slicing a fixed-size array requires
 * a place as its operand, because it takes the element's address; otherwise it would slice the
 * temporary holding the return value. Slicing a string literal is the exception: its bytes have
 * static storage duration.
 *
 * @param e  Expression.
 * @return   True when the chain is rooted at a binding and every step is a field, index, or
 *           slice; false otherwise.
 */
 _Bool isPlace (Expr *e);
/**
 * @brief Tell whether a value of this type may be passed to `print` or `println`.
 *
 * Structs, generic instances, and arrays are printed recursively by compiler-generated `_debug`
 * helpers; a payload-free enum always has a name to print.
 *
 * @param t  Argument type.
 * @return   True when a way to print it exists; false when `t` is empty or of an unsupported type.
 */
 _Bool isPrintable (Type *t);
/**
 * @brief Tell whether a type is the prelude container with both a matching name and argument count.
 *
 * @param t      Type to classify.
 * @param name   Reserved container name, such as `option`, `result`.
 * @param nargs  Required number of type arguments.
 * @return       True when the declaration name of a generic struct or generic enum equals `name`
 *               and its type-argument count equals `nargs`.
 */
 _Bool isProtoType (Type *t, const char *name, size_t nargs);
/**
 * @brief Tell whether this expression may be written through.
 *
 * Write permission has three sources: bindings follow `var` versus `let`, parameters follow
 * `mut ref` versus `ref`, and fields and elements follow their root. `*p` is judged separately,
 * with permission coming from the reference type itself; a read-only view also blocks writes.
 *
 * @param c  Checker.
 * @param e  Place expression; NULL is not writable.
 * @return   True when the write is allowed; false when the path crosses a read-only reference, the
 *           view is read-only, or the root is a `let`.
 */
 _Bool isWritablePlace (Checker *c, Expr *e);
/**
 * @brief Tell whether a literal's value fits the destination type.
 *
 * A literal has no type of its own until context assigns one, so `3.14` becomes `f32` in an `f32`
 * context and `200` becomes `u8` in a `u8` context. An unsigned destination rejects a negative
 * integer literal; the error type accepts any literal so that one diagnostic does not cascade into
 * more.
 *
 * @param e     A literal, including an optional single numeric minus.
 * @param want  Type the context expects.
 * @return      True when the literal's value is representable in `want`.
 */
 _Bool literalFits (Expr *e, Type *want);
/** @brief Substitute the build arguments of a projected type used in a function signature. */
Type *ckSignatureProjection(Checker *, Type *);
/** @brief Publish the nominal identity before instantiating the fields or variants of a type procedure. */
Type *ckBuildShape(Checker *c, Ctx *ctx, FuncDef *proc, Vec *args, Type *recipe, Type **identity);
/** @brief Apply the target's build-time reader to the original token when one is available. */
Type *ckParseLiteral(Checker *c, Type *target, Expr *site, Expr *token);
/** @brief Type-check explicit construction or projection of a compound representation. */
Type *ckWrap(Checker *c, Type *target, Expr *site, Vec args, bool extract);
/** @brief Resolve the prelude option type with the requested payload. */
Type *ckOptionOf(Checker *c, Type *elem);
/** @brief Register a build-time value with its concrete result type for evaluation and freezing. */
void ckCtRecord(Checker *c, Expr *e, FuncDef *f, Type *ret);
/** @brief Resolve integer and boolean constraints in parent-before-child order. */
void ckValueDomains(Checker *c);
/** @brief Require lexical access and a static proof, allowing deferred checks of frozen inputs. */
bool ckProveConstruction(Checker *c, Type *to, Expr *value, Expr *site);
/** @brief Plan an optional conversion, keeping only the tests undecided at the call site. */
Type *ckTryConstruction(Checker *c, Type *to, Expr *site);
/** @brief Refine integer facts on a path where the condition has the given truth value. */
void ckAssumeCondition(Checker *c, Expr *condition, bool positive);
/** @brief Remember a new binding's proven values independently of later writes to the initializer. */
void ckRememberInteger(Checker *c, Sym *binding, Expr *value);
/** @brief Discard path evidence made stale by mutation or a writable alias. */
void ckInvalidateInteger(Checker *c, Expr *place);
/** @brief Check a specific operation against concrete type, domain and visibility constraints. */
bool ckConcreteUse(Checker *c, Type *t, const char *scope, int line, DerivedUse use);
/** @brief Record the original lexical authority for representation checks during specialization. */
bool ckDerivedUse(Checker *c, Type *t, Expr *e, int line, DerivedUse use);
/**
 * @brief Tell whether the name a struct literal writes refers to the struct behind the context
 *        type.
 *
 * @param sd       Struct behind the context type.
 * @param written  Name written in the literal.
 * @return         True when they are the same struct.
 */
_Bool structLitNameMatches (const struct StructDef *sd, const char *written);
/**
 * @brief Run one S1 element-chain fusion pass over a function body (function bodies do not go
 *        through `checkBlockBody`).
 *
 * @param c     Checker.
 * @param body  Function body block statement.
 */
void checkFuseFuncBody (Checker *c, Stmt *body);
/**
 * @brief Check the subject, pattern domain and exhaustiveness of a match.
 *
 * Shared by the statement spelling and the value spelling, so both give the same diagnostics.
 *
 * @param c          Checker.
 * @param scrutinee  The value being matched; its type is filled in here.
 * @param arms       `MatchArm *` table, in source order.
 * @param line       Line of the `match` keyword, for the coverage error.
 * @param definition Receives the enum definition, or NULL for a value domain.
 * @return           True for a valid head. Only enum subjects set the output definition.
 */
bool checkMatchHead (Checker *c, Expr *scrutinee, Vec *arms, int line, TypeDef **definition);
/**
 * @brief Declare one arm's payload bindings in the scope the caller has already opened.
 *
 * @param c          Checker.
 * @param sb         Base type of the scrutinee: the enum instance being matched.
 * @param td         The enum's definition (from `checkMatchHead`).
 * @param scrutinee  The value being matched, for the payload's borrow depth.
 * @param arm        Arm whose bindings are declared; its names are rewritten to C names.
 * @return           True when the bindings fit the payload; false after reporting an error.
 */
_Bool checkMatchArmBinds (Checker *c, Type *sb, TypeDef *td, Expr *scrutinee, MatchArm *arm);

/**
 * @brief Tell whether a type mentions a type parameter directly or indirectly.
 *
 * @param t  Type to check.
 * @return   True when the type itself is `TY_PARAM` or contains a type parameter inside.
 */
 _Bool mentionsParam (Type *t);
/**
 * @brief Tell whether every reference crossed on the path to this place is `mut ref`.
 *
 * There are only two ways to cross: explicitly through `*p`, or implicitly when `p` in `p.f` or
 * `v[i]` is a reference, landing in the storage it points at. The place's own type does not count,
 * so retargeting a binding is still writable.
 *
 * @param e        Place expression.
 * @param crossed  Out parameter: set to true when the storage lies behind a crossed reference.
 * @return         True when every crossed reference is `mut ref`; false on a read-only reference.
 */
 _Bool pathRefsAllMut (Expr *e, _Bool *crossed);
/**
 * @brief Tell whether the path to this place crosses or lands on a read-only reference.
 *
 * Not the same question as `pathRefsAllMut`: this one also counts the place's own type, as when
 * `c` in `c.bump()` is a `ref counter`. Both answers are needed because the diagnostics are worded
 * differently.
 *
 * @param e  Place expression.
 * @return   True when the place's own type or any reference on the path is read-only.
 */
 _Bool pathHasReadonlyRef (Expr *e);
/** @brief Identify the read-only projection that blocks a write to this place, if any. */
 Expr *pathReadonlyView(Expr *e);
/**
 * @brief Reject dereferencing a nullable reference without a non-null proof.
 *
 * A nullable reference cannot be dereferenced directly; it must first be compared against null, so
 * the proof lives in the syntax rather than in inference.
 *
 * @param c     Checker.
 * @param t     Type being dereferenced.
 * @param node  That expression, used for the line number.
 * @param what  The operation being checked; appears in the diagnostic.
 * @return      True when `t` is a nullable reference (an error is reported); false otherwise.
 */
 _Bool rejectNullableDeref (Checker *c, Type *t, Expr *node, const char *what);
/**
 * @brief Tell whether re-evaluating this expression is unobservable.
 *
 * The body of the conditional expression generated by `??` appears twice, so a body with side
 * effects would run twice. The test is a conservative syntactic one: any expression containing a
 * call, `?`, or `??` is rejected rather than reasoning about purity.
 *
 * @param e  Expression to check.
 * @return   True when the expression consists only of literals, bindings, fields, indexes, slices,
 *           and unary/binary operations.
 */
 _Bool repeatablePure (Expr *e);
/**
 * @brief Check that a place may be written.
 *
 * Each of the three causes has its own diagnostic: writing `*p` needs `mut ref`; a path crossing a
 * read-only reference or read-only view needs `mut` in its type; reassigning a `let` binding is
 * forbidden outright.
 *
 * @param c     Checker.
 * @param e     Place being written.
 * @param line  Source line number, for diagnostics.
 * @param what  The operation being checked; appears in the diagnostic.
 * @return      True when the write is rejected and the error has been reported; false when it is
 *              allowed.
 */
 _Bool requireMutable (Checker *c, Expr *e, int line, const char *what);
/**
 * @brief Tell whether a type may carry a reference.
 *
 * A reference counts directly, and so does one reached through an array element, the payload of
 * any variant, or a struct field. Recursion is depth-limited and answers "yes" once the limit is
 * exceeded, conservatively. Generic instances are handled by substituting the type arguments
 * first; otherwise `T` looks harmless and the check would let a reference through.
 *
 * @param tt  Type table, for substituting the arguments of generic instances.
 * @param t   Type to check; NULL carries no reference.
 * @return    True when any part of the type can hold a reference.
 */
 _Bool typeContainsRef (TypeTable *tt, Type *t);

/** @brief Tell whether a type is, or contains, a `@noCopy` struct (boxing would copy an identity). */
 _Bool typeHoldsNoCopy (TypeTable *tt, Type *t);
/**
 * @brief Find the struct whose ownership makes a by-value copy of a type unsafe.
 *
 * A `@noCopy` value has one owner, and an `@value` value is copied by its `clone`, which the
 * implicit copy of an aggregate cannot call. Both make a field, an element or a payload of the
 * type uncopyable, so the aggregate that holds it has no copy either.
 *
 * @param tt  Type table, for substituting the arguments of generic instances.
 * @param t   Type to check; NULL is copyable.
 * @return    The blocking struct, or NULL when a plain copy is safe.
 */
 StructDef *typeCopyBlocker (TypeTable *tt, Type *t);
/** @brief Tell whether a type owns every piece of storage it points at (containers do). */
 _Bool typeOwnsStorage (TypeTable *tt, Type *t);
/**
 * @brief Tell whether a type may hold a **counted rc reference** (`typeContainsRef` without the
 *        view-handle layer).
 *
 * One difference from `typeContainsRef`: the **view handle itself does not count** (`data` of
 * `slice<T>` is not a counted rc slot; the storage a view points at is managed by its slab, pool,
 * or region), but a reference inside the view's type argument still counts. Region acyclicity rule
 * (iv) uses this so that a shape found everywhere, such as "print one line of a string", is not
 * treated as holding a heap reference.
 *
 * @param tt  Type table.
 * @param t   Type to check; NULL holds no reference.
 * @return    True when the type can hold a counted rc reference.
 */
 _Bool typeHoldsCountedRef (TypeTable *tt, Type *t);
/**
 * @brief Tell whether a type is a function type or contains one internally.
 *
 * Same walk family as `typeContainsRef`; it exists for the wording of one diagnostic:
 * `fn(i64) -> i64` has no zero value, but not because of a reference. Recursion is depth-limited
 * and answers "yes" once the limit is exceeded, conservatively.
 *
 * @param tt  Type table, for substituting the arguments of generic instances.
 * @param t   Type to check; NULL contains no function type.
 * @return    True when the type itself is TY_FN, or an array, variant payload, or struct field
 *            holds one.
 */
 _Bool typeContainsFn (TypeTable *tt, Type *t);
/**
 * @brief Tell whether a type has no zero value.
 *
 * A non-null reference and a function type both lack one (zeroing the latter yields a null function
 * pointer), and so does an aggregate containing either. An enum with payloads only looks at its
 * first variant, because its zero value is tag 0 with the payload zeroed, so variant order matters.
 * Recursion is depth-limited and answers "yes" once the limit is exceeded, conservatively.
 *
 * @param tt  Type table, for substituting the arguments of generic instances.
 * @param t   Type to check.
 * @return    True when zeroing this type would produce a null reference or null function pointer.
 */
 _Bool typeLacksZeroValue (TypeTable *tt, Type *t);
/** @brief Check non-null reference and function fields after accounting for nested empty constructors. */
bool typeLacksDefaultValue(TypeTable *tt, Type *t);
/**
 * @brief Tell whether dropping a value of this type runs a hook.
 *
 * True when the type has its own `@drop` hook or one of its fields does. The code generator has a
 * twin of this walk (`typeNeedsDrop`) and the two must agree: this one decides whether an element
 * store is legal, the other decides whether a drop call is emitted.
 *
 * @param c      Checker (for the instantiation context).
 * @param t      Type to check; may be NULL.
 * @param depth  Nesting already walked, capped against a pathological type.
 * @return       True when a drop has an effect.
 */
bool typeHasDrop (Checker *c, Type *t, int depth);
/**
 * @brief Tell whether a value of this type may take part in an operation with operator `op`.
 *
 * Native rules are decided per family: `==` and `!=` are native for numbers, `bool`, and
 * payload-free enums; ordering comparisons are native for numbers only; arithmetic is native for
 * numbers, with `%` for integers only. Array `==` is derived by the compiler, but requires the
 * right operand to be the same array type and the elements to be comparable; everything else looks
 * up an operator method matching the operand type exactly.
 *
 * @param tt   Type table, for substituting the arguments of a generic receiver.
 * @param t    Type the operator acts on.
 * @param op   Operator name, such as `==`, `<`, `+`, or `<<`.
 * @param rhs  Type of the right operand.
 * @return     True when the operation is native, or when the type defines a matching operator
 *             method.
 */
 _Bool typeSupportsOp (TypeTable *tt, Type *t, const char *op, Type *rhs);
/**
 * @brief Give a source name the name it will have in the generated C.
 *
 * A `let` only names a value rather than allocating storage, so a second `let` with the same name
 * in one scope is renamed in the generated C while the source name stays as written. Suffixes
 * increase monotonically within a function and are never reused; module-level names and C keywords
 * must be avoided, or a local would shadow a function name or keyword in the generated C. The
 * returned string lives in the checker's arena.
 *
 * @param c     Checker, which holds the per-function name-use counts.
 * @param name  Name as written in the source.
 * @return      Name to use in the generated C; the original name on first use.
 */
 const char *cNameFor (Checker *c, const char *name);
/**
 * @brief Fetch the binding a condition proves non-null.
 *
 * `p != null` holds in the true branch and `p == null` holds in the false branch; the latter is
 * what turns `if p == null { return }` into a guard. A field path `h.p` only holds while the root
 * is a local whose address was not taken, since otherwise an alias could change it.
 *
 * @param c         Checker.
 * @param cond      Condition expression to inspect.
 * @param whenTrue  Out parameter: set true when the proof holds in the true branch, false when it
 *                  holds in the false branch.
 * @return          The binding's generated C name, or the field-path key `root.field`; NULL when
 *                  the condition proves nothing.
 */
 const char *narrowTarget (Checker *c, Expr *cond, _Bool *whenTrue);
/**
 * @brief Render a type as the source text the user writes, for diagnostics.
 *
 * A lambda's type is a generated closure struct while the user wrote a signature, so diagnostics
 * show the signature.
 *
 * @param c  Checker; the text is allocated in its arena.
 * @param t  Type to render; NULL renders as `void`.
 * @return   NUL-terminated string that stays valid for the rest of the run.
 */
 const char *typeStr (Checker *c, Type *t);
/* Check a whole module: the declarations, the function bodies, the deferred rules, and the arena
 * decisions that wait for closed effect summaries. */
/**
 * @brief Transitively close a function's effect summary.
 *
 * A summary is computed and cached only when actually needed; a function whose summary is being
 * computed means a cycle, and it is marked incomplete; an unresolvable call keeps the summary
 * incomplete forever. A summary collected from a signature for an extern declaration counts as
 * complete and does not become empty for lack of a body. Only a summary that returns true may be
 * trusted to skip checks.
 *
 * @param c  Checker.
 * @param f  Function to close and cache; NULL is unusable.
 * @return   True when the summary is complete; false when there is a cycle, an unresolved call, or
 *           an incomplete callee.
 */
 bool computeEffectsTransitive (Checker *, FuncDef *);
/**
 * @brief Fetch the depth slot of a field in a binding's field table.
 *
 * The table grows on demand; `otherDepth` is the conservative fallback for writes that cannot be
 * attributed to a named field (element writes and whole-value writes). Slot names come from the
 * AST and outlive the binding record, so the pointers cannot dangle.
 *
 * @param c       Checker; unused, kept for the checker-parameter convention.
 * @param s       Binding to look up.
 * @param field   Field name.
 * @param create  Whether to create the slot when it is missing.
 * @return        Pointer to the field's depth slot; NULL when `create` is false or the binding is
 *                NULL.
 */
 int *fieldDepthEntry (Checker *, Sym *, const char *, bool);
/**
 * @brief Path key for writing and reading field slots (the whole field chain from the root binding
 *        to this projection).
 *
 * The key string is built in the checker's arena: `bx.mid.next` is recorded as `mid.next`, and a
 * constant element index is written into the name (`arr[0]` becomes `[0]`). Reads and writes of
 * the field table must use the same key, or the source of a two-level projection cannot be
 * recorded and cannot be promoted.
 *
 * @param c  Checker.
 * @param e  Projection expression (`EX_FIELD` / `EX_INDEX` chain).
 * @return   The path key; NULL when it cannot be named (a dereference or slice step is included).
 */
 const char *fieldSlotKey (Checker *, Expr *);
/**
 * @brief Record the depth of one write to a binding's field or element.
 *
 * A non-empty field name updates its slot; a binding whose address was taken may only take the
 * maximum, a complete field table may be updated strongly, and an incomplete table forbids any
 * decrease. Element writes and whole-value writes go through `otherDepth`; the depth a reference
 * binding itself points at may only rise, so that "what I point at" is not overwritten by "what is
 * inside the object I point at".
 *
 * @param c      Checker; the written expression is held on `c->curStoreVal`.
 * @param root   Binding whose field table is updated; may be NULL.
 * @param field  Field name; NULL means a whole-value write or an element write.
 * @param d2     Depth of the value being written.
 */
 void noteFieldDepthWrite (Checker *, Sym *, const char *, int);
/**
 * @brief Record a whole-value assignment and keep its per-field sources.
 *
 * When the destination's address was not taken, the source is a named binding, and its field table
 * is complete, the whole field table is copied over, so every field's allocation site is still
 * reachable from the container; otherwise this degrades to a conservative whole-value update.
 *
 * @param c      Checker.
 * @param dst    Destination binding.
 * @param value  Source expression.
 * @param d2     Depth of this write.
 */
 void noteWholeValueDepthWrite (Checker *, Sym *, Expr *, int);
/**
 * @brief Fetch the identifier name at the root of a place expression.
 *
 * Walks to the root identifier through fields, indexes, and dereferences only; it neither resolves
 * names nor consults scopes, so unresolved nodes still work. That is the key difference from
 * `placeRoot`.
 *
 * @param e  Place expression; may be NULL.
 * @return   The root identifier's name; NULL when the expression is not such a chain.
 */
 const char *placeRootName (Expr *);
/**
 * @brief Compute the arena depth a call passes, from its `mut ref` arguments.
 *
 * Whatever the callee allocates must live at least as long as the object it may be stored into, so
 * this takes the depth of the object behind the shallowest `mut ref` argument. When that argument
 * is this function's parameter or a global (depth 0), or a local in the escape set, the caller's
 * home arena is passed instead. The answer depends on the escape set, so the site is recorded into
 * `eSites` and recomputed by the last pass after summaries close.
 *
 * @param c         Checker.
 * @param args      Argument expressions in call order.
 * @param params    Declared parameters of the callee, in the same order.
 * @param callNode  Call expression; NULL means no site is recorded.
 * @return          Arena depth to pass; 0 when there is no `mut ref` argument, -1 when the
 *                  caller's home arena is passed.
 */
  int callHomeDepth(Checker *c, Vec *args, Vec *params);
/**
 * @brief Compute the reference depth of the value a store records.
 *
 * Takes the larger of the reference depth and the structural upper bound, so a value carrying a
 * live pointer is never underestimated. The structural upper bound is consulted only when the type
 * may carry a reference, so a pure value copy is not constrained by the lifetime of the source
 * object and storing bytes in a container does not drag an allocation site into the caller's arena.
 *
 * @param c  Checker.
 * @param e  Value being stored.
 * @return   Upper bound on the reference depth carried by the stored bytes.
 */
int valDepthForStore (Checker *, Expr *);
/**
 * @brief Compute how deep the storage a value's references point at is.
 *
 * Smaller numbers live longer; 0 means a parameter or a global, that is, outside this frame. That
 * number is what the reference rules compare against the destination's store depth, so every
 * approximation must err large: too large only rejects a valid program, too small lets a dangling
 * reference through. The result may be cached on the node, except for nodes whose type mentions a
 * type parameter.
 *
 * @param c  Checker.
 * @param e  Expression to check.
 * @return   Depth of the references in the value; 0 when the type cannot carry a reference.
 */
 int targetDepth (Checker *c, Expr *e);
/**
 * @brief Compute the depth of the storage a place expression refers to.
 *
 * A local gets its block depth; a parameter or global gets 0 (outside this frame); a reference
 * binding gets the depth of the object it points at rather than the depth of its own slot; `*p`
 * creates no storage and takes the reference's own depth. A shape whose root cannot be named falls
 * back to `targetDepth`, so the fallback lands on the longer-lived side instead of recording
 * depth 0.
 *
 * @param c  Checker, which provides the scope stack and the type table.
 * @param e  Place expression.
 * @return   Lexical depth of the storage; 0 when `e` is NULL.
 */
 int slotDepth (Checker *c, Expr *e);
/**
 * @brief Tell whether an expression's storage is provably outside every frame.
 *
 * Only two sources qualify: a name chain rooted at a global (static storage outlives every frame),
 * and a call whose declaration carries `effects Ret=0` ("the reference I return does not point into
 * the caller's frame"). Everything else answers no, keeping the conservative rule: `new`, arena
 * allocations, stack arrays, and callees without such a declaration may all disappear with the
 * frame.
 *
 * @param c  Checker.
 * @param e  Initializer or right-hand side of a binding.
 * @return   True when the storage definitely outlives this frame; false otherwise.
 */
 bool exprOutOfFrame (Checker *c, Expr *e);
/**
 * @brief Tell whether an initializer expression is a constant expression.
 *
 * Literals, negation, arithmetic between literals, enum constants, struct
 * literals whose fields are all constant, function addresses, `null`, and conversions that need no
 * run-time check all count as constant.
 *
 * @param c  Checker providing the MIR proof of constant conversions.
 * @param e  Initializer expression to classify; may be NULL.
 * @return   True for a constant expression; false for NULL and every other shape.
 */
 bool isConstInit (Checker *c, Expr *e);
/**
 * @brief Find the arena layer of the storage a write target names.
 *
 * Not the same question as `slotDepth`: this asks how long the storage itself lives, not how long
 * the object a reference points at lives.
 *
 * @param c  Checker.
 * @param e  Place expression of the write target.
 * @return   Layer the storage is in: a local binding gets the depth of its block, a copy-in
 *           parameter gets 1, a global gets 0; a projection from a reference or a parameter falls
 *           back to `slotDepth`'s answer.
 */
 int storeLayer (Checker *c, Expr *e);
/**
 * @brief Tell whether a value's root comes from one of a function's parameters.
 *
 * If so, the lifetime obligation passes to the call site, which knows how long the argument lives.
 *
 * @param c    Checker; unused here, kept for shape consistency with the sibling predicates.
 * @param f    Function definition providing the parameter list.
 * @param val  Value to trace.
 * @return     True when the value's root is a parameter name of `f`; false when the value is NULL,
 *             the function is NULL, or the root cannot be named.
 */
 _Bool valTracesToParam (Checker *c, FuncDef *f, Expr *val);
/**
 * @brief Record the source of a binding's value and flatten the carrier chain to its root.
 *
 * The source must be flattened: a binding in the middle of the chain may already be out of scope by
 * the time the chain is traced again. A binding whose address was taken is not recorded.
 *
 * @param c    Checker.
 * @param sy   Binding being assigned or initialized.
 * @param val  Expression to record as its source.
 */
 void noteOrigin (Checker *c, Sym *sy, Expr *val);
/**
 * @brief Find a value's root source (flattening the binding chain to the root expression).
 *
 * The sources written into the field table are flattened this way: a middle binding may be out of
 * scope by the time promotion runs, so `lookup` would fail, the source chain would break, and the
 * site could not be promoted. A root expression (such as `new`) has no scope problem.
 *
 * @param c     Checker.
 * @param val   Expression to find the source of.
 * @param hops  Binding steps already walked; stops once the limit is exceeded.
 * @return      The root expression; `val` itself when there is no source to trace.
 */
 Expr *originOf (Checker *c, Expr *val, int hops);
/**
 * @brief Give the type the context expects to expressions that cannot state their own.
 *
 * Only bare `null`, array literals, and unqualified struct literals are handled, and only when the
 * context determines the type uniquely; `null` is accepted only in a nullable-reference context,
 * since it has no way to know the target type.
 *
 * @param e     Expression to fill in the type of.
 * @param want  Type the context expects.
 */
 void adoptContextType (Expr *e, Type *want);
/** @brief Is this the desugared outer block of a sequential range? */
bool ckRangeBlock(Stmt *block);
/** @brief Return the range variable type given the two bound types, or NULL without both. */
Type *ckRangeIndexType(Type *lo, Type *hi);
/** @brief Apply the read-only permissions of an unannotated let binding. */
Type *ckInferredLetType(TypeTable *tt, Type *init);
/** @brief Compute the result of a resolved scalar operator. */
Type *ckNumericResult(Expr *e, Type *left, Type *right);
/** @brief Substitute known arguments only if the result is fully concrete. */
Type *ckKnownType(Checker *c, Type *formal, Vec *params, Vec *args);
/** @brief Does this lambda still need a parameter type? */
bool ckImplicitLambda(Expr *e);
/** @brief Query a callback consumer after its other arguments have been inferred. */
bool ckInferCallback(Checker *c, Expr *literal, FuncDef *fn, size_t index, Vec *args);
/**
 * @brief Check that a call's reference arguments outlive the call, and fix the arena level from
 *        that.
 *
 * Returns immediately when the argument and parameter counts differ. An extern callee is a black
 * box on the C side: the signature's effect bits are read position by position to decide which
 * parameters may be saved, and a saved reference argument must live to level 0. A callee with a
 * body first gets its effects closed, then its address flow and its content flow are judged
 * separately, each deciding whether to run; a promotable value is promoted first and only an
 * unpromotable one is an error. A `mut ref` argument grants write permission, and its non-null
 * proof is invalidated here.
 *
 * @param c           Checker.
 * @param callee      Callee definition; NULL means the callee is unresolved and treated
 *                    conservatively.
 * @param args        Argument expression table.
 * @param params      Callee's parameter table, in the same order as `args`.
 * @param homeDepth   Arena level declared by the callee; less than or equal to 0 means none.
 * @param line        Source line for the diagnostic.
 * @param fname       Callee name, for the diagnostic.
 */
 void checkCallRefArgs (Checker *, FuncDef *, Vec *, Vec *, int, int, const char *);
/**
 * @brief Check an operator method's signature at its definition.
 *
 * Only comparison and arithmetic operators in the overloadable set (including `<<` and `>>`) are
 * checked; every other name is let through. Exactly two parameters are required, and the first must
 * be a reference to the owning type; a comparison operator must return `bool`, an arithmetic
 * operator must return the owning type's value, and only `<<` and `>>` may return a reference to
 * that type.
 *
 * @param c  Checker.
 * @param f  Function definition to check.
 */
 void checkOperatorSig (Checker *c, FuncDef *f);
/**
 * @brief Check one statement and apply the depth and narrowing consequences it has.
 *
 * Clears this statement's side-effect counter on entry, then dispatches by kind: a declaration
 * resolves its annotations and registers bindings, an assignment goes through the write-point
 * entry, `if` / `while` record the facts their condition proves and check their branches, `match`
 * opens a scope per arm, and blocks and domain blocks each take their own scope path.
 *
 * @param c  Checker.
 * @param s  Statement to check.
 */
 Type *checkTerminalExpr(Checker *c, Expr *e, Type *want);
/** @brief Check a lexical block, producing its tail value before popping the scope. */
 Type *checkValueBlock(Checker *c, Stmt *body, Expr *tail, Type *want);
/** @brief Test whether a checked statement can finish normally. */
 bool ckFallsThrough(Stmt *body);
/** @brief Resolve names, types and flow facts in a single statement. */
 void checkStmt (Checker *c, Stmt *s);
/**
 * @brief Re-check a worker body synthesized by `par` desugaring, rejecting what is outside the
 *        restricted set.
 *
 * The desugaring happens in the checker, and the synthesized worker goes through the ordinary
 * function check path, so it gets exactly the types and plan marks a hand-written worker gets. An
 * ordinary function may call, allocate, and return early; a worker may not -- this re-checks the
 * body **after** it has been checked, against its resolved shape: a form such as `io::cout << x`
 * only becomes a method call in the checker, and the shape at desugaring time does not reveal it.
 *
 * @param c  Checker.
 * @param f  Worker that has just been checked; the caller guarantees `planIsParWorker(f)`.
 */
 void parWorkerAudit (Checker *c, FuncDef *f);
/**
 * @brief Resolve the type names in a signature to type-table entries in place.
 *
 * Runs before any function body is checked, so later checks need not resolve type names again. A
 * method sees its owning type's type parameters, a free function sees its own, and type names are
 * resolved in the context of the file the declaration lives in. A `void` return type becomes NULL.
 *
 * @param c  Checker.
 * @param f  Function whose parameter and return types are resolved in place.
 */
 void resolveSignature (Checker *c, FuncDef *f);

/** @brief Return an error type carrying the latest diagnostic when the source has one. */
 Type *ckReportedError(Checker *c);
/** @brief Count required arguments from `first` up to the suffix of defaulted parameters. */
 size_t ckMinArgsFor(FuncDef *f, size_t first);
/** @brief Report a fixed-arity method mismatch at the offending method name. */
 void ckMethodArityError(Checker *c, Expr *e, size_t want);
/** @brief Attach an unambiguous spelling fix to one fresh diagnostic, subject to visibility and type. */
 void ckSuggest(Checker *c, int before, Expr *e, const char *bad, StructDef *sd, Type *want);
/**
 * @brief Report a semantic error using a matching active span when available.
 *
 * @param c     Checker collecting the diagnostics.
 * @param line  Source line or zero when the position is unknown.
 * @param note  Additional context or NULL.
 * @param fmt   printf format of the message.
 * @param ...   Format arguments for `fmt`.
 */
 void ckError (Checker *c, int line, const char *note, const char *fmt, ...);
/**
 * @brief Report a warning at one source line.
 *
 * The only difference from reporting an error is that a warning does not set the error flag:
 * compilation continues and the exit status is unchanged.
 *
 * @param c     Checker issuing the warning.
 * @param line  Source line the warning points at.
 * @param note  Extra note printed under the message, or NULL.
 * @param fmt   printf format of the message.
 * @param ...   Format arguments for `fmt`.
 */
 void ckWarn  (Checker *c, int line, const char *note, const char *fmt, ...);
/** @brief Report a semantic error at an explicit byte range in the current source. */
void ckErrorAt(Checker *c, int line, SourceSpan span, const char *note, const char *fmt, ...);
/** @brief Report a semantic warning at an explicit source range when warnings are enabled. */
void ckWarnAt(Checker *c, int line, SourceSpan span, const char *note, const char *fmt, ...);

/**
 * @brief Warn when narrow arithmetic (`+`, `-`, `*`) is widened at a use site.
 *
 * extC does not promote narrow integers to `int` the way C does: `x * 8` with `x: i8` is an
 * `i8` expression that wraps at 8 bits before anything widens it. The two languages agree while
 * the result stays narrow and disagree the moment it is widened, which is where this fires.
 *
 * @param c     Checker.
 * @param want  Type the use site expects.
 * @param node  The expression being used.
 * @param other The other operand of a comparison, or NULL for an assignment / argument / return.
 */
void ckWarnNarrowWiden(Checker *c, Type *want, Expr *node, Expr *other);
/**
 * @brief Resolve a compound assignment's operator and return the type of `target op value`.
 *
 * The statement stays as written and the operation goes through the same arithmetic check `x + y`
 * takes, so arithmetic rules, literal adaptation, reference rejection, and user-defined operators
 * each have exactly one answer. A user-defined operator takes the receiver as a reference, so the
 * generated call must name the target again; when the target contains a call this is an error that
 * suggests splitting it into two lines.
 *
 * @param c       Checker.
 * @param op      Compound operator as written; its first character is the binary operator.
 * @param target  Left-hand target, already checked.
 * @param value   Right-hand value, already checked.
 * @param tgt     Target type.
 * @param val     Value type.
 * @param out     Receives the resolved `EX_BIN` node.
 * @return        Type of `target op value`; the error type when the operator does not apply or the
 *                target contains a call.
 */
 Type *checkCompoundOp(Checker *c, const char *op, Expr *target, Expr *value,
                       Type *tgt, Type *val, Expr **out);
/** @brief Recognize a bare variant first, then rewrite in place once the
 * specialized destination is known. Visible value names take precedence. */
 const char *ckBareCtorName(Checker *c, Expr *e, Type *want);
/** @brief Rewrite a confirmed bare variant using its concrete destination. */
 void desugarBareCtor (Checker *c, Expr *e, Type *want);
/**
 * @brief Require a condition expression to have type `bool`, reporting an error otherwise.
 *
 * extC has no implicit truthiness: an integer or reference used as a condition is reported rather
 * than converted.
 *
 * @param c     Checker.
 * @param t     Type of the condition.
 * @param node  Condition expression, used for the source position.
 */
 void expectBool (Checker *c, Type *t, Expr *node);

/** @brief Track field and whole-value writes for reference depth checks. */
 void noteStore(Checker *c, Expr *value, Expr *target);
/**
 * @brief Record which parameter a returned view borrows its storage from.
 *
 * The call site reads the record to give the result the depth of that storage rather than the
 * depth of the call's own block. A body whose `return` statements name different sources keeps no
 * single answer, and the call site then keeps the conservative rule.
 *
 * @param c      Checker.
 * @param value  Returned value.
 */
 void noteReturnBorrow (Checker *c, Expr *value);

/**
 * @brief Check a constructor's signature at its definition.
 *
 * Only the associated function of the owning type named `new` is checked. The return type must be
 * the owning type itself, or `result<T, E>` whose first type argument is the owning type (a fallible
 * constructor); otherwise the error is reported at the definition, even if nobody calls it yet.
 *
 * @param c  Checker.
 * @param f  Function definition to check.
 */
 void checkCtorSig (Checker *c, FuncDef *f);

/**
 * @brief Report using another module's name without the module qualifier.
 *
 * The same file, the current module, and the auto-imported prelude are exempt; a name brought into
 * the current module scope by `use mod::*` or `use mod::{name}` is let through too. `@private` is
 * still enforced at the declaration, and opening a module is not a way around it.
 *
 * @param c          Checker.
 * @param what       Name being referenced.
 * @param whatMod    Module that owns the name.
 * @param home       Lexical module of the unqualified expression, NULL for the root.
 * @param line       Source line for the error.
 */
 void requireQualified (Checker *c, const char *what, const char *whatMod, const char *home, int line);
/**
 * @brief Tell whether an import brought a name into the current module's scope.
 *
 * A wildcard entry covers every public name of the module; a listed entry covers only the one it
 * names. The comparison is on the module-name pair the loader recorded, so a `use` in one file does
 * not leak into another file. Scans the `opens` table linearly.
 *
 * @param m         Merged module whose `opens` table the loader filled in.
 * @param importer  Module doing the reference; NULL for the root file.
 * @param opened    Module that owns the name.
 * @param what      Name to look for.
 * @return          True when the module brought the name in with `use opened::*` or
 *                  `use opened::{what}`; false otherwise, including when `m` is NULL.
 */
 bool nameBrought (Module *m, const char *importer, const char *opened, const char *what);
/**
 * @brief Fetch the type parameter table visible to a function.
 *
 * A method defined in a struct sees its owning type's type parameters, a free function sees its own;
 * both answers come from here.
 *
 * @param f  Function or method to inspect; may be NULL.
 * @return   The function's own type parameters, or its owning type's; NULL when it is not generic.
 */
 Vec *funcTParams (FuncDef *f);
/**
 * @brief Fetch a concrete instance of a generic free function, creating one when absent.
 *
 * One template plus one set of type arguments maps to exactly one instance; an existing match is
 * returned. A new instance is a shallow copy of the template, points back at it, has its type
 * arguments filled in and its C name adapted to them, its parameter and return types substituted one
 * by one, and is appended to the checker's instance table and the module's function table. It
 * reports an internal error and returns NULL when the type arguments nest too deeply or the total
 * instance count exceeds the limit.
 *
 * @param c      Checker; the instance is appended to `c->funcInsts` and the module's function table.
 * @param tmpl   Generic template; NULL returns NULL.
 * @param targs  Concrete type arguments.
 * @param line   Source line of the call site, for the limit diagnostic.
 * @return       A standalone `FuncDef` that codegen emits like an ordinary function; NULL when the
 *               template is empty or a limit is hit.
 */
 FuncDef *funcInstance (Checker *c, FuncDef *tmpl, Vec *targs, int line);
/**
 * @brief Unify parameter types with argument types, filling the type arguments into `targs`.
 *
 * A type parameter fills its slot directly, and an already-filled slot must equal the new type;
 * references and generic instances are descended level by level. A shape mismatch that still
 * mentions a type parameter counts as inference failure.
 *
 * @param tt     Type table.
 * @param tp     Type parameter names, in the same order as `targs`.
 * @param targs  One slot per type parameter, filled in during unification.
 * @param want   Parameter type that may mention type parameters.
 * @param got    Argument type.
 * @return       False when inference fails and the call site must spell out the type arguments;
 *               true otherwise.
 */
 _Bool unifyTParams (TypeTable *tt, Vec *tp, Vec *targs, Type *want, Type *got);
/**
 * @brief Record every non-null fact a condition proves.
 *
 * For `&&`, use only the facts still true after evaluating both operands.
 *
 * @param c     Checker.
 * @param cond  Condition to take facts from; NULL is ignored.
 */
 void narrowFactsOf (Checker *c, Expr *cond);
/**
 * @brief Leave the innermost lexical scope, dropping its bindings and revoking the non-null facts it
 *        established.
 *
 * The narrowing table is truncated back to the water mark recorded when the scope was entered, so
 * narrowing is lexically scoped like every other binding.
 *
 * @param c  Checker.
 */
 void popScope (Checker *c);
/**
 * @brief Record that a binding is proven non-null at the current position.
 *
 * The binding's generated C name is recorded rather than the name written in the source, because
 * narrowing follows bindings. Recording the same name twice changes nothing.
 *
 * @param c      Checker.
 * @param cname  The binding's generated C name; NULL is ignored.
 */
 void pushNarrow (Checker *c, const char *cname);
/**
 * @brief Enter a new lexical scope.
 *
 * Also records the current narrowing-table length as a water mark, which restores the table when the
 * block ends: a nullable-reference fact proven inside the block disappears with it.
 *
 * @param c  Checker.
 */
 void pushScope (Checker *c);
/**
 * @brief Defer the size check of `new T[n]` until instantiation.
 *
 * It is recorded only when currently inside a generic body (the visible type parameters are
 * non-empty); a concrete type can be decided on the spot, and deferring would only make the error
 * arrive later.
 *
 * @param c     Checker; the record is appended to `c->refChecks`.
 * @param t     Declared element type.
 * @param line  Source line, for diagnostics.
 */
 void recordNewSizeCheck (Checker *c, Type *t, int line);
/**
 * @brief Defer the zero-value check of a declaration without an initializer until instantiation.
 *
 * Whether `T` has a zero value is only known from the type arguments in a generic body, so it is
 * recorded here and decided at instantiation. Recorded only when the visible type parameters are
 * non-empty.
 *
 * @param c     Checker; the record is appended to `c->refChecks`.
 * @param t     Declared type.
 * @param line  Source line, for diagnostics.
 * @param name  Binding name, for diagnostics.
 */
 void recordZeroCheck (Checker *c, Type *t, int line, const char *name);
/**
 * @brief Drop the non-null proofs of a binding and of every path prefixed by it.
 *
 * Mark revoked slots in place so restoring a lexical watermark cannot revive them.
 *
 * @param c      Checker.
 * @param cname  The binding's generated C name; NULL is ignored.
 */
 void unNarrow (Checker *c, const char *cname);
/** @brief Invalidate the written slot after reading the right hand side. */
void ckNarrowWrite(Checker *c, Expr *place);
/** @brief Revoke facts about borrowed storage. A named reference keeps its own pointer identity. */
void ckNarrowBorrow(Checker *c, Expr *arg);

typedef struct { size_t factCount; const char **facts; } NarrowFork;

/** @brief Read a narrowed place and register any reliance on a loop entry proof. */
bool ckNarrowRead(Checker *c, const char *key, Expr *site);
/** @brief Begin tracking the entry facts used by the loop condition and body. */
void ckNarrowBeginLoop(Checker *c, int line);
/** @brief Contribute the current state to a backedge or to the loop exit. */
void ckNarrowEdge(Checker *c, bool repeat);
/** @brief Validate entry-dependent uses and restore the loop exit facts. */
void ckNarrowEndLoop(Checker *c);
/** @brief Merge one normal match arm, then return to the shared input state. */
void ckNarrowArm(Checker *c, NarrowFork entry, NarrowFork *joined, bool normal);

/** @brief Save the incoming facts for a pair of mutually exclusive arms. */
NarrowFork ckNarrowFork(Checker *c);
/** @brief Enter the second arm with the original facts, keeping the first exit for the join. */
void ckNarrowElse(Checker *c, NarrowFork split, bool firstContinues);
/** @brief Keep only facts valid on every continuing path. */
void ckNarrowJoin(Checker *c, NarrowFork split, bool secondContinues);

/** @brief Depth of a borrowing call result, for the store rule (see check_escape.c). */
bool borrowDepthOf(Checker *c, Expr *e, int *out);
/** @brief Does any part of this value borrow storage? `out` gets the deepest borrowed depth. */
bool borrowDepthAnywhere(Checker *c, Expr *e, int *out);

/* ---------------------------------------------------------------- tasks and channels ----
 *
 * The checker half of the concurrency design: what a thread may touch, what may cross a channel, and
 * where a task handle is allowed to live. Code generation lands in M2; these predicates are what
 * the syntax and the rules are checked against until then.
 */

/** @brief Synthesise the `task`/`chan` method sets once per program (no-op when already done). */
void ckThreadsSetup(Checker *c);
/**
 * @brief Build `task<elem>` for a `spawn` call whose body returns `elem`.
 *
 * @param c     Checker.
 * @param elem  Element type; NULL means the call returns nothing, and `unit` is used.
 * @return      The interned `task<elem>` instance.
 */
Type *ckTaskType(Checker *c, Type *elem);
/**
 * @brief Check a `nursery { ... }` statement: the body's scoping, and the early-exit rules.
 *
 * @param c  Checker.
 * @param s  The `ST_NURSERY` statement.
 */
void ckCheckNursery(Checker *c, Stmt *s);
/**
 * @brief Validate a type annotation against the thread rules (R6/R7/R8).
 *
 * A `task<T>` stays in its nursery (R6). Signature resolution handles
 * direct borrowed MIR parameters separately. A `chan<X>` element type must be
 * something that can be moved between threads (R7). Called wherever a written type is resolved,
 * so the rule is stated once instead of per syntax position.
 *
 * @param c     Checker.
 * @param t     The resolved type; NULL is ignored.
 * @param line  Source line for the diagnostic.
 */
void ckValidateThreadType(Checker *c, Type *t, int line);
/**
 * @brief Tell whether a value of this type can cross a thread boundary (R7).
 *
 * @param c  Checker.
 * @param t  The type to ask about.
 * @return   true when a copy of a value of this type can be handed to another thread.
 */
bool ckTransferable(Checker *c, Type *t);
/** @brief Whether a task's result may cross back to its parent thread (views allowed). */
bool ckTaskResult(Checker *c, Type *t);
/**
 * @brief Fill a block task's parameters with the names its block captures.
 *
 * `spawn { ... }` is parsed into a private function whose body is the block (see
 * `parseSpawnBlock`); the names the block reads from its surroundings are only knowable while
 * the enclosing body is being checked, and this is that moment. Each captured name becomes one
 * parameter of the block task and one argument at the spawn site, so every rule that already
 * judges a `spawn` argument -- R2 (no mutable view), R8 (only types that own what they point at),
 * R3 (a read-only view is frozen for the nursery) and the ordinary call check -- applies without
 * a second copy. That is the whole reason the block is lowered into a call instead of given a
 * path of its own.
 *
 * Two things a block task cannot capture, both refused here: a module-level binding that is not
 * a `const` (it is not a value to copy but storage shared with every thread, which is what R4
 * forbids), and a lambda (its environment points into the enclosing frame).
 *
 * @param c  Checker.
 * @param e  The `spawn { ... }` call expression.
 * @param f  The private function the parser made for that block.
 * @return   True when the capture set was filled in completely; false after a diagnostic (the
 *           caller then reports the expression's type as an error).
 */
bool ckTaskBlockLower(Checker *c, Expr *e, FuncDef *f);

/**
 * @brief Ask whether a type may cross the build-time boundary as a value.
 *
 * `@comptime` is the same language at another time; the one special rule is the boundary. A value may
 * cross it, a reference may not: there is nothing in the product for it to point at.
 *
 * @param c     The checker, for the diagnostic.
 * @param t     Type to walk; NULL counts as a value.
 * @param line  Source line the diagnostic points at.
 * @param what  What is crossing, for the message (`a comptime result`, `a comptime argument`).
 * @return      True when the type may cross.
 */
bool ckCtValueType(Checker *c, Type *t, int line, const char *what);

/**
 * @brief Check the declaration half of a `@comptime` function: it has to hand a value back.
 *
 * @param c  The checker.
 * @param f  The function declaration being checked.
 */
void ckCtFuncDecl(Checker *c, FuncDef *f);

/**
 * @brief Check one `@comptime` call made from run-time code, and record its site.
 *
 * The result has to be a value, every argument has to be a value and a constant expression, and the
 * site is recorded so emission can run the closure once and put the answer into the product.
 *
 * @param c  The checker.
 * @param e  The call expression, already type checked.
 * @param f  The `@comptime` function being called.
 */
void ckCtCall(Checker *c, Expr *e, FuncDef *f);
/** @brief Expand only the requested concrete function, before checking its body. */
bool ckExpandBody(Checker *c, FuncDef *f);
/** @brief Expand the selected statements into an instance-owned body using its lexical bindings. */
bool ckExpandSelection(Checker *c, FuncDef *f, FuncDef *source, Vec *choices);
/** @brief Canonicalize inferred array lengths before selecting a body. */
void ckNormalizeLengths(Checker *c, FuncDef *tmpl, Vec *targs);
/** @brief Preview only the active callbacks on a private copy of the body. */
Stmt *ckCallbackSelection(Checker *c, FuncDef *source, Vec *args);
/** @brief Register type procedures and remove them from the runtime overload set before signature checking. */
void ckTypeProcedures(Checker *c);
/** @brief Resolve set definitions and declaration bounds in their lexical environments. */
bool ckBindTypeSets(Checker *c);
/** @brief Resolve the constraints on a function before testing any concrete arguments. */
bool ckBindFunctionBounds(Checker *c, FuncDef *fn);
/** @brief Bind the constraints of type procedures in the current module. */
bool ckBindProcedureBounds(Checker *c);
/** @brief Validate bounds of concrete type instances created during signature resolution. */
void ckCheckTypeInstances(Checker *c);
/** @brief Check concrete arguments against their type-set bounds and defer open instances. */
bool ckCheckBounds(TypeTable *tt, Ctx *ctx, TypeBound *bounds, Vec *params, Vec *args,
                   const char *declaration, int line);
/** @brief Decide membership of a concrete type using a bound set expression. */
bool ckTypeInSet(Checker *c, const char *scope, Type *type, Type *syntax, int line);
/** @brief Generate a method that delegates an authorized operator to the direct representation. */
bool ckForwardOperator(Checker *c, FuncDef *m, Type *type);
/** @brief Check the visibility of a selected operator at the originating expression. */
void ckOperatorAccess(Checker *c, FuncDef *caller, FuncDef *m, Expr *e);
/** @brief Check a closed scalar prefix operation through all nominal boundaries. */
bool ckUnarySupported(Type *t, const char *op);
/** @brief Register a representation operator and check unary-only declarations. */
bool ckForwardUnary(Checker *c, FuncDef *m, Type *t);
/** @brief Resolve a type capability or defer the query when a concrete answer is unavailable. */
CapabilityAnswer ckTypeCapability(TypeTable *tt, Ctx *ctx, void **cache, Type *type, const char *key);
/** @brief Check a generated type or field selector in its own scopes and restore result ownership. */
void ckCheckSelector(Checker *c, FuncDef *code);
/** @brief Resolve a type argument or, when allowed, fold an erased boolean or integer value. */
Type *ckTypeArgument(Checker *c, Expr *e, bool scalar);
/** @brief Recognize a registered field-selection procedure without evaluating any call arguments. */
bool ckHasFieldSelection(Checker *c, const char *name);
typedef struct { FieldDef *field; size_t order; } SelectedField;
/** @brief Translate selected ordinals to concrete fields visible to the consumer. */
bool ckSelectedFields(Checker *c, Type *application, const char *consumer, Type **owner, Vec *items);
/** @brief Batch independent type applications in declarations without visiting unselected bodies. */
void ckCollectSignatures(Checker *c);
/** @brief Batch resolvable type annotations from a concrete function body outside any active collection. */
void ckCollectTypes(Checker *c, FuncDef *f);
/** @brief Evaluate an integer constant in a specialization context. */
bool ckFoldInteger(Checker *c, Expr *e, int64_t *out, const char **why);
/** @brief Evaluate a boolean constant in a specialization context. */
bool ckFoldBoolean(Checker *c, Expr *e, bool *out);
/** @brief Split erased arguments from the actual run-time parameters before inference. */
bool ckBuildArguments(Checker *c, Expr *e, FuncDef *f);
/** @brief Extract static arguments and preserve the relative order of all other inputs. */
bool ckSplitBuildArguments(Checker *c, FuncDef *f, int line, Vec *args, Vec *types);
/** @brief Resolve a staged application to a vector of concrete build arguments. */
bool ckGeneratorArguments(Checker *c, Expr *application, FuncDef *f, Vec *out);
/** @brief Match a written argument against its generic formal before substitution. */
Type *ckWrittenArgument(Checker *c, FuncDef *f, size_t index, Type *arg, int line);


/**
 * @brief Tell whether a module-level initializer can be evaluated at build time.
 *
 * @param c  The checker and its visible module bindings.
 * @param e  The initializer expression.
 * @return   True when every leaf is a constant or a materialised `@comptime` call.
 */
bool ckCtConstInit(Checker *c, Expr *e);

/**
 * @brief Check the declared type of one `@comptime` module-level binding.
 *
 * @param c  The checker.
 * @param g  The binding, with its annotation already resolved.
 */
void ckCtGlobal(Checker *c, GlobalDef *g);

/**
 * @brief Check one function that carries an `inline_c` body.
 *
 * The signature, the shape and the place are checked here; the C text itself is checked by the C
 * compiler, through the `tools/check_inline_c.py` gate.
 *
 * @param c  The checker.
 * @param f  The function whose body is C.
 */
void checkCBodyDecl(Checker *c, FuncDef *f);

/**
 * @brief Check the C body declarations of a whole module against each other.
 *
 * @param c  The checker.
 * @param m  The module, with every loaded unit merged into it.
 */
void checkCBodies(Checker *c, Module *m);

#endif /* EXTC_CHECK_INTERNAL_H */
