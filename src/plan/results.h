/**
 * @file results.h
 * @brief The result side: analysis results live here, addressed by a dense node id.
 *
 * It is a separate layer because the syntax tree must be frozen once the parser has built it, so
 * everything later stages compute about it lives **beside** the tree, not on it. Shape:
 *
 *   - one result slot per owner, not N fields per node;
 *   - addressed by a **dense integer id**, allocated once per node, so a lookup is an array index
 *     instead of a pointer hash;
 *   - pointers cannot serve as cache keys once a node may disappear -- so a result stores the
 *     name as an id, not a pointer.
 *
 * The id is allocated the first time a node needs a result and never moves afterwards. `NodeId`
 * is deliberately a plain integer: it can be stored, compared, and logged without dragging a
 * pointer along.
 *
 * Lookup:
 *
 *   nodeIdOf(node, create)   - the node's id (create = allocate one for a new node)
 *   resultsOf(node, create)  - the node's result slot, by pointer
 *
 * When not creating, a node that has no result yet is looked up as NULL, and every accessor in
 * `plan.c` reads NULL as "the default value".
 */
#ifndef EXTC_RESULTS_H
#define EXTC_RESULTS_H

#include "provider.h"
#include <stdint.h>

#include "ast.h"

/** @brief Declaration selected by name resolution for a static binding. */
typedef struct {
    GlobalDef *moduleSlot;
    Stmt *blockSlot;
} PlanStaticBinding;

/* A dense node index. 0 is never handed out, so it doubles as "no id". */
typedef unsigned NodeId;

/* Which kind of node a result slot belongs to. The first writer stamps it, and every
 * later access checks it -- rustc does the same with `validate_hir_id_for_typeck_results`
 * ("this table is from function A, this node is from function B"). A mismatch is a
 * compiler bug, not a program error, so it aborts under `EXTC_DBG=1` rather than
 * returning a default. */
typedef enum { RKIND_NONE = 0, RKIND_EXPR, RKIND_STMT, RKIND_FUNC, RKIND_OTHER } ResultKind;

/* Everything the plan side knows about one node, in one object -- the "one result slot
 * per owner" shape. A node that is only a call site uses two of these fields; a function
 * uses another set; nothing forces a node to spread its results across the tree. */
typedef struct {
    /* expression sites */
    int  arenaLevel;
    const struct MatchDomain *matchDomain;
    const struct Construction *construction;
    unsigned char primitive; /* resolved generic or marked builtin declaration */
    unsigned char output; /* PlanOutput for a declaration or checked expression */
    /* function summary */
    bool makesPool;
    /* statements: this loop's condition allocates (released per round) */
    bool condAllocs;
    /* A desugared `for` carries its step statement as **syntax** (`Stmt.forStep`, written by
     * the parser). The checker drops that step when it retargets the loop onto an iterator,
     * and that decision is a result, not syntax -- so it is recorded here. */
    bool forStepDropped;
    /* coroutines */
    bool isCoro;
    Type *yieldType, *coroFrameType;
    int  coroProto;
    ProviderId provider; /* Closed prelude method identity. */
    /* The compile-time site this call expression materialises (see `planCtSite`): the checker
     * records it when run-time code calls a `comptime` function, and code generation reads it
     * to emit the constant instead of a call. -1 means "an ordinary run-time call". */
    int  ctSite;
    /* A `spawn { ... }` block is parsed into a private function and the checker fills its
     * parameters with the block's captures. "The captures have been filled" is a **result**
     * (it depends on a site in another body), so it is recorded here rather than on the AST;
     * the second body pass reads it to know which block tasks have a signature to check. */
    bool taskBlockLowered;
    /* identity */
    const char *instName;
    FuncDef    *tmpl;          /* instance -> template */
    FuncDef    *func;          /* the callee a call site / function value resolves to */
    bool        used;          /* was this function called? the emission gate reads it */
    bool        stdlib;        /* declared by the standard library: its extern! calls are the traced boundary */
    const char *captureField; /* resolved environment field of a captured identifier */
    union {
        PlanStaticBinding staticBinding; /* expression: the selected declaration */
        uint64_t staticInteger;          /* GlobalDef: normalized integer value */
    };
    const char *cname;         /* the C name a binding is emitted under */
    /* ---- plan facts about a struct definition ---- */
    bool        builtinHolder; /* the struct behind a builtin name needs no C definition */
    FuncDef    *coroOf;        /* this frame struct belongs to that coroutine */
    /* A synthesized lambda environment: the function whose body the literal is written in. Code
     * generation needs it to lay the environment out once per *instance* of that body, and the
     * deferred-recheck passes need it because a check recorded inside a lambda body carries the
     * lambda's `call` method -- not the enclosing function -- as its `func`. */
    FuncDef    *lamScope;
    TraitDef   *implTrait;     /* the trait an `impl` block implements (NULL = inherent) */
    Type       *implTarget;    /* the type an `impl` block resolves to */
    FuncDef    *builtinDecl;   /* checked @builtin identity, separate from ordinary body calls */
    FuncDef    *parWorker;     /* `parallel::run(worker, ...)`: the worker, for the trampoline */
    bool        isParWorker;   /* used as a `parallel::run` worker */
    bool        parFullOut;    /* the worker gets the whole output view, not a [lo,hi) slice */
    /* A synthesized `par` worker records the function whose body holds the loop that made it.
     * The trampoline is legal only next to the call site in that body, so generation asks this
     * before writing either one out: an unemitted owner would leave a static function behind
     * that nothing names (`-Werror=unused-function`). */
    FuncDef    *parOwner;
    bool        dynTable;      /* its body is named by a `dyn` vtable thunk, from outside */
    Type       *coroRetProto;  /* the declared return type of a coroutine, before substitution */
    bool        boxedCoro;     /* a coroutine call stored as a handle: codegen boxes it */
    /* A lambda literal whose environment is empty and that is used where a `fn(...)` value is
     * expected: the value is the code pointer, so codegen emits a plain function and not the
     * (empty) environment literal. Set by the checker when it accepts the conversion. */
    bool        lamFnPtr;
    /* `any` conversions the checker accepted. Boxing needs no payload (the source type is the
     * operand's own type); unboxing needs the type the context asked for, because the value is
     * checked against it at run time and that check's message names it. */
    const Type *anyTo;
    bool        anyBox;
    bool        dynCall;        /* a method call on an `any`: dispatch by the receiver's descriptor */
    /* `x += y` on a type that defines `fn +=`: the statement is a call, so codegen emits the call and
     * writes nothing back (assigning the result would need the hook to return a value). */
    bool        compoundCall;
    /* PLAN_LEN_PARAM: which `const` parameter this identifier names, or -1. */
    int         lenParam;
    /* `new T[n]` in the context of a `@buffer` type: the initializer is that type's one-argument
     * constructor, not an allocation. Set by the checker, read by codegen. */
    bool        newAsBuffer;
    FieldDef   *field;         /* the field an `EX_FIELD` resolved to */
    Type       *assocOwner;    /* `EX_ASSOC`: the instance type it resolved to */
    bool        callViaFn;     /* the call goes through a function value, not a declaration */
    const Vec  *methodTypes; /* inferred method type arguments, excluding receiver */
    int         padKind;       /* `__extc_pad`: the padder the slot's value type picked (PlanPadKind) */

    /* ---- the checker's own analysis facts (code generation never reads these) ----
     *
     * Same storage shape, different audience: these are working state the checker needs to
     * carry between its passes, and no later phase may depend on them. Keeping them in the
     * same slot keeps one id space and one arena; the field list in `plan.c`
     * (ANALYSIS_FIELDS) is what keeps the two audiences from quietly merging. */
    struct {
        const char *lamSig;    /* a lambda's written signature, for diagnostics */
        /* depth and origin facts. `refDepth` exists on an `Expr` **and** on the checker's
         * `Sym`: one question, one slot, one accessor for both. */
        int  refDepth;
        int  homeDepth;
        int  lexicalLevel;
        /* operator / comparison facts */
        bool reuse;            /* the value may be reused at the same site */
        bool borrowed;         /* the value is borrowed (mirrors `Sym.borrowed`) */
        bool qualified;        /* the user wrote a qualified name (`a::b`) */
        bool convCheck;        /* a narrowing conversion whose runtime check is emitted */
        bool needOp;           /* a comparison over a type parameter, resolved at instantiation */
        /* per-function facts (staged: call sites still use the fields) */
        bool isAssoc; bool lamChecked; bool lamInferRet; bool needsHome;
        int  freshCount;
        int  nParamSyms; void *paramSyms[64]; /* capacity 64: see the
                                                            * static assertion below */
        /* The `return`-side borrow summary: which parameter a returned view takes its storage
         * from, and which field of that parameter holds it. `PLAN_RET_BORROW` says the pair was
         * recorded; `CHECK_RET_BORROW_CONFLICT` in the first slot means two `return` statements
         * named different sources. */
        int  retBorrowArg;
        int  retBorrowField;
        /* The effect summary itself: one bit per parameter, "a call to
         * this function may store that parameter's address / contents into the caller's
         * frames (`…Addr` / `…Cont`), into this function's home arena (`home…`), or
         * somewhere else (`otherMask`)". `addrFromLocal` is the same question for a value
         * whose storage is a local. Read only by the checker. */
        uint64_t addrMask, contMask, otherMask;
        uint64_t homeAddrMask, homeContMask;
        bool     addrFromLocal;
        /* The effect closure's state. `effState` is **work state**: it is
         * written and read only while the closure runs (`EFF_RAW` says the raw summary is
         * collected and the closure is pending, `EFF_MARK_BASE` and up mark the reachable set),
         * and nothing outside `computeEffectsTransitive` reads it. It lives here
         * rather than in a local table because the closure is a memoised recursion over a
         * shared call graph -- the variant a per-call table would need is a `FuncDef*` hash,
         * which is what this slot already is. `effComplete`/`effUnknown` are real results:
         * later passes (and the closure itself) ask whether the summary can be trusted. */
        int  effState;
        bool effComplete;
        bool effUnknown;
        /* Work state of the `@inline` recursion test (see `funcReachesItself`): "this
         * walk has entered me". The walk marks every function it pops, so it enters each reachable
         * function once instead of once per path -- walking paths on a shared subgraph is what
         * makes such a walk exponential. The mark is cleared before the walk returns, so the slot
         * looks untouched afterwards and no residue survives into another request or another
         * module. */
        bool inlSeen;
    } an;
    /* Unset facts read as their defaults. PLAN_BIT_COUNT checks that the
     * plan and analysis flags fit into these two words. */
    uint64_t loMask, hiMask;
    ResultKind kind;           /* which kind of node this slot belongs to (see ResultKind) */
    const FuncDef *owner;      /* the body whose results this slot holds (NULL = module level) */
    bool shared;               /* more than one body legitimately reaches this slot */
    int line;                  /* where the first write happened, for the guard's message */
} NodeResults;

/* `paramSyms` in a function's result slot is a fixed array; the effect summary caps the number of
 * parameters at `EFF_MAX_PARAMS` when the function is declared. Keep the two in step at compile
 * time: raising the macro without resizing the array would overrun it. */
_Static_assert(EFF_MAX_PARAMS <= 64, "NodeResults.paramSyms has room for 64 parameters");

/**
 * @brief Get `node`'s id, allocating one for it when `create` is true.
 *
 * @param node    The node; NULL has no id.
 * @param create  When true, allocate one if the node has no id yet (dense, starting at 1).
 * @return        The node's id; 0 when `node` is NULL, or when it has no id and none is created.
 */
NodeId nodeIdOf(const void *node, bool create);

/* ---- Owners: partitioning the result space ------------------------------------------
 *
 * Ids are dense, and a dense id is only useful when the scope is structured: an id belongs to one
 * function body (its "owner"), and access across bodies is a compiler bug, not a program error.
 */

/**
 * @brief Enter a function body; result slots created afterwards carry its owner stamp.
 *
 * @param owner  The function body being checked now; NULL means "in no function body"
 *               (module-level work), where slots have no owner and no access to them ever
 *               mismatches.
 */
void resultsEnterOwner(const FuncDef *owner);

/**
 * @brief Get the current owner.
 * @return  The function body being checked; `NULL` for module-level work.
 */
const FuncDef *resultsCurrentOwner(void);

/**
 * @brief Get `node`'s result slot.
 *
 * @param node    The node.
 * @param create  When true, create a slot if there is none.
 * @return        The result slot; `NULL` when there is none and none is created.
 */
NodeResults *resultsOf(const void *node, bool create);

/**
 * @brief Get `node`'s result slot and declare which node kind the caller believes it is.
 *
 * The first write stamps `kind` and the then-current `owner` onto the slot, and every later
 * access checks them: a slot dressed as another node kind, or a slot whose owner differs from the
 * current function body, are compiler bugs rather than program errors -- abort under
 * `EXTC_DBG=1`, ignore in release builds (the value is returned as usual, behaviour unchanged).
 *
 * A crossing is a **first-class result, not a failure**: a node inside a generic body is reached
 * by every instance of that body, so the first crossing marks the slot `shared` and counts it and
 * nothing is reported afterwards -- the same source produces the same set of shared slots, which
 * is deterministic.
 *
 * @param node    The node.
 * @param create  When true, create a slot if there is none.
 * @param kind    The node kind the caller assumes; `RKIND_NONE` skips the check.
 * @param line    Where the first write happened, for the guard's message.
 * @return        The result slot; `NULL` when there is none and none is created.
 */
NodeResults *resultsAs(const void *node, bool create, ResultKind kind, int line);

/**
 * @brief Read bit `bit` of the mask.
 *
 * The bit is `(hi << 6) | lo`: `bit < 64` lands in `loMask` and the rest in `hiMask`, so callers
 * need not know which word they land in.
 *
 * @param r    The result slot; `NULL` counts as "no record", so every bit reads as 0.
 * @param bit  Bit number, using the same constants as the setter.
 * @return     `true` when the bit is 1.
 */
bool resultsBit(const NodeResults *r, uint64_t bit);

/**
 * @brief Set bit `bit` of the mask.
 *
 * @param r    The result slot; a `NULL` slot has no record to set, so the call does nothing.
 * @param bit  Bit number.
 */
void resultsSetBit(NodeResults *r, uint64_t bit);

#endif /* EXTC_RESULTS_H */
