/**
 * @file plan.h
 * @brief The compilation plan: the one read port through which code generation learns what the
 * checker decided.
 *
 * The plan lives in side tables addressed by node, and every read and write goes through the
 * accessors and setters below. Each field's comment states who writes it, when it is valid, and
 * what goes wrong in the emitted output when it is stale.
 *
 * Layering contract and invariants:
 *   - The checker writes plan fields only through setters; code generation reads them only
 *     through accessors. codegen reading a plan field directly is caught by
 *     `tools/check_plan_seam.py`.
 *   - A new plan field goes into the side table (with a setter and an accessor); do not add it to
 *     an AST node.
 *   - A few fields still read AST nodes: the resolved callee (`Expr.func`, `planCallee`) and the
 *     `for` step (`Stmt.forStep`, `planForStep`). The pointer in `Expr.func` is produced by
 *     instance materialisation itself, and moving it into the side table waits for the instance
 *     set to become explicit; `forStep` is half syntax (the parser owns the other half), so
 *     leaving it on the node is a division of labour.
 */
#ifndef EXTC_PLAN_H
#define EXTC_PLAN_H

#include "ast.h"
#include "results.h"
#include "constfold.h"
#include "primitive.h"
#include "types.h"

/* Ordered keys use the same increasing order for every signedness.
 * Source spelling and nominal construction are resolved before lowering. */
typedef enum { MATCH_INTEGER, MATCH_BOOLEAN, MATCH_BYTES } MatchKeyKind;
typedef struct {
    uint64_t lo, hi; /* both equal byte length for exact byte keys */
    int frozen, frozenHi; /* one-based build sites for unresolved endpoints */
    bool range, upperOpen; /* only significant while an endpoint is pending */
    const unsigned char *bytes;
    const char *literal;
    size_t arm;
    SourceSpan span;
    int line;
} MatchRegion;
typedef struct MatchDomain {
    const struct MatchDomain *next; /* other specializations of a shared subject */
    const char *keyType;
    MatchKeyKind kind;
    bool pending; /* runner consumes symbolic keys, product uses validated regions */
    uint64_t first, last, bias;
    size_t selected; /* SIZE_MAX unless a literal subject selects one arm */
    size_t fallback; /* SIZE_MAX for exhaustive explicit arms */
    Vec regions; /* disjoint MatchRegion entries in key order */
} MatchDomain;

/** @brief Checked domain for this scrutinee, or NULL for enum dispatch. */
const MatchDomain *planMatchDomain(const Expr *e);
/** @brief Publish a verified, normalized set of cases. */
void planSetMatchDomain(Expr *e, const MatchDomain *domain);

/* An explicitly fallible, single-evaluation checked construction. */
typedef struct Construction {
    Type *scalar;
    const struct ValueTest *test; /* NULL for a statically decided result */
    bool success;
} Construction;
/** @brief Look up the checked success case or residual predicate of an optional constructor. */
const Construction *planConstruction(const Expr *e);
/** @brief Attach an optional scalar construction decision to its call expression. */
void planSetConstruction(Expr *e, const Construction *plan);

/* ---- identity and instances ------------------------------------------------------- */

/**
 * @brief Get the callee a call site currently resolves to.
 *
 * One call site inside a generic body is shared by every instance of that body; code generation
 * uses `planEnterFunc` / `planEnterInst` to bracket the function body or type instance it is
 * emitting, and this function prefers the resolution recorded for that body. A call site that
 * belongs to no instance returns the one recorded on the node.
 *
 * @param e  The call-site (or function-value) expression.
 * @return   The resolved function definition; NULL for a builtin, an operator, a call that is not
 *           resolved yet, and a call with no recorded resolution.
 */
FuncDef *planCallee(const Expr *e);
/** @brief Look up the declaration selected for a specially lowered call. */
FuncDef *planBuiltinDecl(const Expr *e);
/** @brief Selected operation on a generic use or library declaration. */
Primitive planPrimitive(const void *node);
/** @brief Publish the generic fallback selected after ordinary lookup. */
void planSetPrimitive(Expr *e, Primitive kind);
/** @brief Mark one privileged declaration during loading. */
void planDeclarePrimitive(FuncDef *f, Primitive kind);
/** @brief Associate a resolved declaration with a call that bypasses ordinary lowering. */
void planSetBuiltinDecl(Expr *e, FuncDef *decl);

/**
 * @brief Tell whether a function is ever called.
 *
 * Code generation emits only the functions that are called, plus the roots: `main`, `@export`
 * entries, and `dyn` table entries. A function with no recorded call reads as unused, which is the
 * safe direction: a missed call site cannot leave an unreferenced function body in the output.
 *
 * @param f  The function definition.
 * @return   true when a call is recorded; false when there is none.
 */
bool planUsed(const FuncDef *f);

/**
 * @brief Record whether a function is ever called.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether it is called.
 */
void planSetUsed(FuncDef *f, bool v);

/**
 * @brief Record that a function was declared by the standard library.
 *
 * @param f  The function definition; NULL ignores this write.
 */
void planSetStdlib(FuncDef *f);

/**
 * @brief Tell whether a function was declared by the standard library.
 *
 * @param f  The function definition.
 * @return   true when it came from the standard library tree.
 */
bool planIsStdlib(const FuncDef *f);

/**
 * @brief Record that method `m` was used on this receiver **type instance**.
 *
 * The method bodies of a generic struct are shared by all instances, so the template-level
 * `planUsed` has a single bit; but the checker's instance replay and code generation both expand
 * per instance. Without this bit, one `slice<u8> == ...` anywhere would require the element type
 * of `slice<map::bnode<...>>` to define `!=` as well.
 *
 * The key is the type instance's name (the mangled name `ttGeneric` puts in), compared as a string
 * only, without depending on the type layer.
 *
 * @param m         The method/operator template definition; NULL ignores this write.
 * @param recvName  The receiver type instance's name; NULL ignores this write.
 */
void planSetInstUsed (const FuncDef *m, const char *recvName);

/**
 * @brief Was method `m` used on this receiver type instance.
 *
 * @param m         The method/operator template definition.
 * @param recvName  The receiver type instance's name.
 * @return          true when recorded; false when there is no record (conservative: no redundant
 *                  instance body is emitted).
 */
bool planInstUsed (const FuncDef *m, const char *recvName);

/**
 * @brief How many "(method, instance) used" records exist (the instance-use closure reads it to
 * detect growth).
 *
 * @return  The number of records.
 */
size_t planInstUseCount (void);

/**
 * @brief Get the C name used when emitting a binding or a variable statement.
 *
 * Parameters are not here: they are stored by value and carry their own field, so this function
 * does not accept a parameter node.
 *
 * @param node  A binding expression or variable declaration statement node.
 * @return      The recorded C name; NULL when there is no record or the record is the empty
 *              string, in which case the caller should fall back to the declaration's own name.
 */
const char *planCName(const void *node);

/** @brief Record the closure environment field and whether access requires dereferencing it. */
void planSetCaptureField(Expr *e, const char *field, bool byAddress);
/** @brief Return the captured field name and set the addressing mode on success. A missing
 * field returns NULL. */
const char *planCaptureField(const Expr *e, bool *byAddress);
/** @brief An explicit reference retained when a closure is stored in a dynamic environment. */
void planRetainCapture(FieldDef *field);
/** @brief Test whether the environment must retain the captured value. */
bool planRetainedCapture(const FieldDef *field);

/**
 * @brief Record the C name used when emitting a binding or a variable statement.
 *
 * @param node  A binding expression or variable declaration statement node; NULL ignores this
 *              write.
 * @param name  The C name.
 * @param kind  The node's kind (`RKIND_EXPR` or `RKIND_STMT`), used for the result slot's type
 *              check.
 */
void planSetCName(void *node, const char *name, ResultKind kind);
/** @brief Freeze identifier resolution, including the identity of static storage. */
void planSetBinding(Expr *e, const char *name, GlobalDef *moduleSlot, Stmt *blockSlot);
/** @brief Return the resolved static declaration, or two nulls for an automatic binding. */
PlanStaticBinding planStaticBinding(const Expr *e);
/** @brief Publish a checked builtin integer constant at its declaration. */
void planSetStaticInteger(GlobalDef *g, uint64_t value);
/** @brief Get the value at the declaration's width, without expanding the initializer. */
bool planStaticInteger(const GlobalDef *g, CxFoldValue *value);
/** @brief Resolve a checked expression using declaration identity, even under shadowing. */
CxFoldEnv planStaticEnv(Arena *arena);
/** @brief Fold builtin integer arithmetic in a checked initializer. */
CxFold planFoldInteger(Arena *arena, Expr *e);

/* ---- struct-definition facts -------------------------------------------------------
 *
 * `builtinHolder` / `coroOf` are plan facts because code generation reads them; the two `anXxx`
 * fields are the checker's own working state, with no later stage reading them. They share one
 * slot but have different readers (the analysis-side list is `planAnalysisFields`). */

/**
 * @brief Tell whether this struct definition is the synthetic placeholder struct of a builtin type.
 *
 * Such a placeholder has no fields and no layout, so no struct is declared for it when emitting C;
 * its methods are emitted as ordinary functions as usual.
 *
 * @param sd  The struct definition.
 * @return    true for a builtin placeholder struct; false otherwise.
 */
bool     planBuiltinHolder(const StructDef *sd);

/**
 * @brief Record whether a struct definition is the synthetic placeholder struct of a builtin type.
 *
 * @param sd  The struct definition; NULL ignores this write.
 * @param v   Whether it is a builtin placeholder struct.
 */
void     planSetBuiltinHolder(StructDef *sd, bool v);

/**
 * @brief Get the coroutine function a coroutine frame struct belongs to.
 *
 * The frame struct is synthesised by the checker for each coroutine; when emitting C, the function
 * name recorded here joins the frame type to the `$step` / `$next` functions.
 *
 * @param sd  The struct definition (a synthesised frame struct).
 * @return    The owning coroutine function; NULL when this struct is not a coroutine frame.
 */
FuncDef *planCoroOf(const StructDef *sd);

/**
 * @brief Record the coroutine function a coroutine frame struct belongs to.
 *
 * @param sd  The synthesised frame struct; NULL ignores this write.
 * @param f   The owning coroutine function.
 */
void     planSetCoroOf(StructDef *sd, FuncDef *f);

/**
 * @brief Get the function whose body a lambda's environment struct is laid out in.
 *
 * A lambda written inside a generic body sees that body's type parameters, so an environment with a
 * parameter-dependent field has to exist once per *instance* of the body. This records which body
 * that is: code generation re-emits the environment and its `call` method inside each instance's
 * substitution, and the deferred-recheck passes use it to find those instances (a check recorded in
 * a lambda body names the lambda's `call` method, not the enclosing function).
 *
 * @param sd  The struct definition (a synthesized lambda environment struct).
 * @return    The function the literal is written in; NULL when the struct is not one.
 */
FuncDef *planLamScope(const StructDef *sd);

/**
 * @brief Record the function whose body a lambda's environment struct is laid out in.
 *
 * @param sd  The synthesized environment struct; NULL ignores this write.
 * @param f   The function the literal is written in.
 */
void     planSetLamScope(StructDef *sd, FuncDef *f);

/**
 * @brief Get the user-written signature recorded on a lambda's environment struct.
 *
 * The environment struct is compiler-synthesised; diagnostics show this string, so the user sees
 * the `fn(i64) -> i64` they wrote rather than the generated type name.
 *
 * @param sd  The struct definition (the lambda's environment struct).
 * @return    The recorded signature string; NULL when it is not a lambda environment struct or
 *            there is no record.
 */
const char *anLamSig(const StructDef *sd);

/**
 * @brief Record the user-written signature on a lambda's environment struct.
 *
 * @param sd   The lambda's environment struct; NULL ignores this write.
 * @param sig  The signature string the user wrote.
 */
void        anSetLamSig(StructDef *sd, const char *sig);

/* ---- the effect closure's state ----------------------------------------------------
 *
 * `effState` is the closure's working state (`EFF_NONE` = raw summary not collected, `EFF_RAW` =
 * collected and waiting for the closure, `EFF_DONE` = closed, `EFF_MARK_BASE` and up = a temporary
 * mark of the reachable set); `effComplete` / `effUnknown` are the results ("is this
 * summary trustworthy"). Code generation reads none of the three; they belong to the analysis
 * side. */

/**
 * @brief Get the effect closure's computation state.
 *
 * The value is `EFF_NONE` (raw summary not collected), `EFF_RAW` (collected, closure pending),
 * `EFF_DONE` (closed; see `anEffComplete` for whether it is trustworthy), or `EFF_MARK_BASE` and up
 * (a temporary mark of the reachable set). Only the effect closure itself reads and writes this
 * value.
 *
 * @param f  The function definition.
 * @return   The state value; `EFF_NONE` when there is no record.
 */
int  anEffState(const FuncDef *f);

/**
 * @brief Record the effect closure's computation state.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  The state value: `EFF_NONE`, `EFF_RAW`, `EFF_DONE`, or `EFF_MARK_BASE` and up.
 */
void anSetEffState(FuncDef *f, int v);

/**
 * @brief Tell whether a function's effect summary is trustworthy.
 *
 * When the closure merges its callees' summaries, a single callee that cannot be finished (it is
 * on a cycle, or calls something that was never resolved) sets this to false; call sites then take
 * the most conservative check.
 *
 * @param f  The function definition.
 * @return   true when the summary is trustworthy; false when there is no record.
 */
bool anEffComplete(const FuncDef *f);

/**
 * @brief Record whether a function's effect summary is trustworthy.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether the summary is trustworthy.
 */
void anSetEffComplete(FuncDef *f, bool v);

/**
 * @brief Tell whether a function's effect summary contains an unresolved call.
 *
 * When it does, the summary never completes and call sites are treated at the most conservative
 * level.
 *
 * @param f  The function definition.
 * @return   true when an unresolved call exists; false when there is no record.
 */
bool anEffUnknown(const FuncDef *f);

/**
 * @brief Record whether a function's effect summary contains an unresolved call.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether an unresolved call exists.
 */
void anSetEffUnknown(FuncDef *f, bool v);

/**
 * @brief Tell whether the `@inline` recursion test has already entered a function in this walk.
 *
 * The mark is **work state**: the test that refuses `@inline` on a recursive function marks every
 * function it pops, which is how the walk stays linear in the reachable subgraph instead of
 * exponential in the number of paths through it. It is cleared before the walk returns, so outside
 * the test the value is false for every function. No other pass reads or writes it.
 *
 * @param f  The function definition.
 * @return   true while the current walk has entered `f`.
 */
bool anInlSeen(const FuncDef *f);

/**
 * @brief Mark a function as entered by the `@inline` recursion test's walk.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  true while the walk runs; false when it clears its marks.
 */
void anSetInlSeen(FuncDef *f, bool v);

/* ---- effect summary ----------------------------------------------------------------
 *
 * The masks after the transitive closure: one call to some function may store a parameter's
 * address/contents into the caller's frame (`Addr`/`Cont`), into this function's own home arena
 * (`home…`), or elsewhere (`otherMask`). Only the checker reads them. The closure's own state and
 * the call graph it walks (`callees`) are a different matter, belonging to pass state. */

/**
 * @brief Get the parameter bit mask for "may store a parameter's address into the caller's frame".
 *
 * Bit i means the address of parameter i (or of a field reachable through it) may be stored into
 * the caller's frame, so the storage that argument points at must outlive the destination. Only
 * the checker reads it.
 *
 * @param f  The function definition.
 * @return   The bit mask; 0 when there is no record.
 */
uint64_t anAddrMask(const FuncDef *f);

/**
 * @brief Record the parameter bit mask for "may store a parameter's address into the caller's
 * frame".
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  The bit mask.
 */
void anSetAddrMask(FuncDef *f, uint64_t v);

/**
 * @brief Get the parameter bit mask for "may store a pointer read out of a parameter into the
 * caller's frame".
 *
 * Bit i means a pointer read out of parameter i may be stored into the caller's frame, so the
 * storage it points at must outlive the destination. Only the checker reads it.
 *
 * @param f  The function definition.
 * @return   The bit mask; 0 when there is no record.
 */
uint64_t anContMask(const FuncDef *f);

/**
 * @brief Record the parameter bit mask for "may store a pointer read out of a parameter into the
 * caller's frame".
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  The bit mask.
 */
void anSetContMask(FuncDef *f, uint64_t v);

/**
 * @brief Get the bit mask for "flows that cannot be attributed to a parameter".
 *
 * Anything unclear is recorded here; a call site that reads a non-zero value takes the strictest
 * level. Only the checker reads it.
 *
 * @param f  The function definition.
 * @return   The bit mask; 0 when there is no record.
 */
uint64_t anOtherMask(const FuncDef *f);

/**
 * @brief Record the bit mask for "flows that cannot be attributed to a parameter".
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  The bit mask.
 */
void anSetOtherMask(FuncDef *f, uint64_t v);

/**
 * @brief Get the parameter bit mask for "may store a parameter's address into this function's own
 * home arena".
 *
 * Bit i means the address of parameter i (or of a field reachable through it) may be stored into
 * this function's own home arena. Only the checker reads it.
 *
 * @param f  The function definition.
 * @return   The bit mask; 0 when there is no record.
 */
uint64_t anHomeAddrMask(const FuncDef *f);

/**
 * @brief Record the parameter bit mask for "may store a parameter's address into this function's
 * own home arena".
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  The bit mask.
 */
void anSetHomeAddrMask(FuncDef *f, uint64_t v);

/**
 * @brief Get the parameter bit mask for "may store a pointer read out of a parameter into this
 * function's own home arena".
 *
 * Bit i means a pointer read out of parameter i may be stored into this function's own home arena.
 * Only the checker reads it.
 *
 * @param f  The function definition.
 * @return   The bit mask; 0 when there is no record.
 */
uint64_t anHomeContMask(const FuncDef *f);

/**
 * @brief Record the parameter bit mask for "may store a pointer read out of a parameter into this
 * function's own home arena".
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  The bit mask.
 */
void anSetHomeContMask(FuncDef *f, uint64_t v);

/**
 * @brief Tell whether a function stores the address of one of its frame's locals somewhere.
 *
 * Such a call is one the call site must reject: a local's storage does not outlive this frame,
 * while the stored address does.
 *
 * @param f  The function definition.
 * @return   true when it stores a frame-local address; false when there is no record.
 */
bool     anAddrFromLocal(const FuncDef *f);

/**
 * @brief Record whether a function stores the address of one of its frame's locals somewhere.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether it stores a frame-local address.
 */
void anSetAddrFromLocal(FuncDef *f, bool v);

/**
 * @brief Tell whether this function's body is named from outside by a `dyn` vtable thunk.
 *
 * Such a reference is invisible to the trimming rule "emit only what some name mentions", so it
 * has to be recorded here and the function body has to be kept.
 *
 * @param f  The function definition.
 * @return   true when a `dyn` vtable names it; false when there is no record.
 */
bool     planDynTable(const FuncDef *f);

/**
 * @brief Record whether this function's body is named from outside by a `dyn` vtable thunk.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether a `dyn` vtable names it.
 */
void planSetDynTable(FuncDef *f, bool v);

/**
 * @brief Get a coroutine declaration's return type (the one not yet substituted with type
 * arguments).
 *
 * Materialising a generic instance uses it to substitute the type arguments into the instance's
 * real return type.
 *
 * @param f  The coroutine function definition (the template).
 * @return   The declared return type; NULL when it is not a coroutine or there is no record.
 */
Type    *planCoroRetProto(const FuncDef *f);

/**
 * @brief Record a coroutine declaration's return type (the one not yet substituted with type
 * arguments).
 *
 * @param f  The coroutine function definition; NULL ignores this write.
 * @param t  The declared return type; NULL when it is not a coroutine.
 */
void     planSetCoroRetProto(FuncDef *f, Type *t);

/**
 * @brief Tell whether this coroutine call has to be boxed into a handle for storage.
 *
 * True means the coroutine's value is stored somewhere that outlives the current C scope: the
 * generated C puts the frame into the task's own place and makes the value a `{frame, kind, task}`
 * handle.
 *
 * @param e  The coroutine call expression.
 * @return   true when boxing is needed; false when there is no record.
 */
bool     planBoxedCoro(const Expr *e);

/**
 * @brief Record whether this coroutine call has to be boxed into a handle for storage.
 *
 * @param e  The coroutine call expression; NULL ignores this write.
 * @param v  Whether boxing is needed.
 */
void planSetBoxedCoro(Expr *e, bool v);

/**
 * @brief Tell whether this function is used as a worker by `parallel::run`.
 *
 * The language layer has no function pointers, so when emitting C only such a function gets a
 * static trampoline whose address is taken.
 *
 * @param f  The function definition.
 * @return   true when it is used as a worker; false when there is no record.
 */
bool     planIsParWorker(const FuncDef *f);

/**
 * @brief Record whether this function is used as a worker by `parallel::run`.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether it is used as a worker.
 */
void planSetIsParWorker(FuncDef *f, bool v);

/**
 * @brief Tell whether the output view this worker receives is the whole one (rather than the
 * `[lo, hi)` slice).
 *
 * The one-dimensional `par` slices the output view by the worker's row range, and the worker writes
 * `out[i - lo]`; a worker of a two-dimensional fold has to write absolute slots
 * `out[r * cols + c]`, where a slice does not line up with the row numbers, so that shape passes
 * the whole view instead.
 *
 * @param f  The function definition.
 * @return   true when the whole output view is passed; false when there is no record.
 */
bool     planParFullOut(const FuncDef *f);

/**
 * @brief Record whether this worker's output view is passed whole.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether the whole output view is passed.
 */
void planSetParFullOut(FuncDef *f, bool v);

/**
 * @brief Get the function whose body holds the `par` loop that synthesized this worker.
 *
 * A worker's only call site is inserted into the body of the function that wrote the loop, so its
 * trampoline and prototype may only be written when that body is written: an unused stdlib function
 * that merely contains `par` must not leave a static function nothing names behind.
 *
 * @param f  The function definition (a synthesized `par` worker).
 * @return   The function whose body owns the loop; NULL when there is no record.
 */
FuncDef *planParOwner(const FuncDef *f);

/**
 * @brief Record the function whose body holds the `par` loop that synthesized this worker.
 *
 * @param f     The synthesized worker; NULL ignores this write.
 * @param owner The function whose body owns the loop.
 */
void     planSetParOwner(FuncDef *f, FuncDef *owner);

/* Per-function analysis facts. */

/**
 * @brief Tell whether this function is an associated function.
 *
 * A function without a `self` parameter belongs to a type but does not act on a value
 * (`point::origin()`), so a call site has to write the full type name.
 *
 * @param f  The function definition.
 * @return   true when it is an associated function; false when there is no record.
 */
bool anIsAssoc(const FuncDef *f);

/**
 * @brief Record whether this function is an associated function.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether it is an associated function.
 */
void anSetIsAssoc(FuncDef *f, bool v);

/**
 * @brief Tell whether this function body was already checked in the scope where the lambda is
 * written.
 *
 * The `call` method body a lambda synthesises is checked in place, in the scope holding the capture
 * set, so this pass over struct methods must skip it.
 *
 * @param f  The function definition (the lambda's `call` method).
 * @return   true when it was already checked; false when there is no record.
 */
bool anLamChecked(const FuncDef *f);

/**
 * @brief Record whether this function body was already checked in the scope where the lambda is
 * written.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether it was already checked.
 */
void anSetLamChecked(FuncDef *f, bool v);

/**
 * @brief Tell whether this lambda's return type is still unwritten and has to be decided by the
 * first `return`.
 *
 * While true, the first `return` carrying a value fills its type in; once filled, the flag is set
 * back to false.
 *
 * @param f  The function definition (the lambda's `call` method).
 * @return   true when the return type is to be inferred; false when there is no record.
 */
bool anLamInferRet(const FuncDef *f);

/**
 * @brief Record whether this lambda's return type is still unwritten and has to be decided by the
 * first `return`.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether the return type is to be inferred.
 */
void anSetLamInferRet(FuncDef *f, bool v);

/**
 * @brief Tell whether this function needs a home arena of its own.
 *
 * The body contains `new`, and the return type contains a reference or a view, or the function
 * stores outward through an out-parameter: such a function takes one more hidden home arena
 * parameter. The question is closed over the call graph, so "needs" is transitive.
 *
 * @param f  The function definition.
 * @return   true when it needs its own home arena; false when there is no record.
 */
bool anNeedsHome(const FuncDef *f);

/**
 * @brief Record whether this function needs a home arena of its own.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  Whether it needs its own home arena.
 */
void anSetNeedsHome(FuncDef *f, bool v);

/**
 * @brief Get the number of fresh local names recorded while collecting this function's effects.
 *
 * "Fresh" means the object the name was bound to at the time was produced by `new`; storing such a
 * value into a container needs no lifetime constraint.
 *
 * @param f  The function definition.
 * @return   The number of names recorded; 0 when there is no record.
 */
int  anFreshCount(const FuncDef *f);

/**
 * @brief Record the number of fresh local names recorded while collecting this function's effects.
 *
 * @param f  The function definition; NULL ignores this write.
 * @param v  The number of names.
 */
void anSetFreshCount(FuncDef *f, int v);

/**
 * @brief Get the number of parameter symbols registered for a function.
 *
 * @param f  The target function.
 * @return   The registered count; 0 when there is no record, capped at `EFF_MAX_PARAMS`.
 */
int  anParamSymCount(const FuncDef *f);

/**
 * @brief Set the number of parameter symbols registered for a function.
 *
 * @param f  The target function.
 * @param v  The new count.
 */
void anSetParamSymCount(FuncDef *f, int v);

/**
 * @brief Get the writable array a function stores its parameter symbols in.
 *
 * The array has a fixed capacity; the first `anParamSymCount` elements are live. The call also
 * builds the result slot on the way.
 *
 * @param f  The target function.
 * @return   The array's first address; NULL when `f` is NULL or the slot cannot be built.
 */
void **anParamSyms(FuncDef *f);

/* ---- operator / comparison facts ---------------------------------------------------
 *
 * `planConvCheck` / `planNeedOp` are read by code generation (to know that there are still
 * deferred operators to re-resolve, and that a narrowing conversion needs a runtime check); the
 * remaining `anXxx` fields are the checker's own state. */

/**
 * @brief Tell whether a value's storage is reused round after round (an `@overwrite` initialiser).
 *
 * @param node  The node to look up.
 * @return      `true` when it is; `false` when there is no record.
 */
bool anReuse(const void *node);

/**
 * @brief Mark a value's storage as reused round after round.
 *
 * @param node  The target node.
 * @param v     `true` pins its level to layer 1 of the current frame.
 */
void anSetReuse(void *node, bool v);

/**
 * @brief Tell whether a value is a reference borrowed from somewhere else.
 *
 * @param node  The node to look up.
 * @return      `true` when it is a borrowed reference; `false` when there is no record.
 */
bool anBorrowed(const void *node);

/**
 * @brief Record whether a value is a reference borrowed from somewhere else.
 *
 * @param node  The target node.
 * @param v     `true` for a borrowed reference.
 */
void anSetBorrowed(void *node, bool v);

/**
 * @brief Tell whether a name has been resolved as qualified (the source wrote `a::b`, or the
 * qualified-name pass already fixed it).
 *
 * @param node  The node to look up.
 * @return      `true` when it is qualified; `false` when there is no record.
 */
bool anQualified(const void *node);

/**
 * @brief Mark a name as resolved by qualified name, so later passes do not rewrite it through this
 * module's name table.
 *
 * @param node  The target node.
 * @param v     `true` for qualified.
 */
void anSetQualified(void *node, bool v);

/**
 * @brief Tell whether an explicit conversion needs a range check at run time.
 *
 * An integer widening, a float-to-float conversion, and a reference to a 64-bit integer need no
 * check; every other narrowing, sign change, and float-to-integer conversion does.
 *
 * @param e  The conversion expression.
 * @return   `true` when a runtime check has to be emitted; `false` when there is no record.
 */
bool planConvCheck(const Expr *e);

/**
 * @brief Record whether an explicit conversion needs a range check at run time.
 *
 * @param e  The conversion expression.
 * @param v  `true` when a check is needed.
 */
void planSetConvCheck(Expr *e, bool v);

/**
 * @brief Tell whether a binary operation is deferred to instantiation because an operand is a type
 * parameter.
 *
 * @param e  The binary expression.
 * @return   `true` when it has to be re-resolved; `false` when there is no record.
 */
bool planNeedOp(const Expr *e);

/* Loader-owned identities for standard declarations and checker-owned
 * resolution for expressions. A spelling alone grants no contract. */
typedef enum {
    OUTPUT_NONE, OUTPUT_PRINT, OUTPUT_LINE, OUTPUT_FLUSH, OUTPUT_BYTES,
    OUTPUT_FLUSH_COUT,
    OUTPUT_STRING_FROM, OUTPUT_STRING_APPEND, OUTPUT_STRING_VIEW,
    OUTPUT_STDOUT_PRINT, OUTPUT_STDOUT_LINE,
    OUTPUT_STRING_WRITE, OUTPUT_STRING_PARTS
} PlanOutput;
/** @brief Read the loader's output contract for a declaration, defaulting to OUTPUT_NONE. */
PlanOutput planDeclaredOutput(const FuncDef *f);
/** @brief Bind a standard library output contract to the declaration's identity. */
void planSetDeclaredOutput(FuncDef *f, PlanOutput kind);
/** @brief Query the resolved output operation for an expression, or OUTPUT_NONE for an ordinary
 * call. */
PlanOutput planOutput(const Expr *e);
/** @brief Remember the output operation selected during checking so emission needs no name
 * lookup. */
void planSetOutput(Expr *e, PlanOutput kind);

/**
 * @brief Record that a binary operation has to be deferred to instantiation for re-resolution.
 *
 * @param e  The binary expression.
 * @param v  `true` when re-resolution is needed.
 */
void planSetNeedOp(Expr *e, bool v);

/* ---- call / receiver facts ---------------------------------------------------------
 *
 * All read by code generation: whom a task is handed to (`EX_EXT`), which field an `EX_FIELD`
 * resolved to, which instance type an `EX_ASSOC` resolved to, and how a `dyn` call reaches its
 * receiver. */

/**
 * @brief The pad primitive an f-string format specifier selects.
 *
 * The specifier itself carries no type; which primitive is selected follows from the **static**
 * type of the value in the slot: integers go through `padInt`, floats through `padF`, and text
 * (`slice<u8>`) through `padText`. The checker records the choice on the node and code generation
 * emits the call accordingly.
 */
typedef enum {
    PLAN_PAD_NONE = 0,
    PLAN_PAD_TEXT,
    PLAN_PAD_INT,
    PLAN_PAD_FLOAT,
    /* @B@u64@B@ has no @B@i64@B@ value in its upper half, so it cannot share @B@padInt@B@
     * (which formats signed digits). It gets its own primitive and its own
     * kind, and the code generation follows this number. */
    PLAN_PAD_UINT
} PlanPadKind;

/**
 * @brief Get the field definition a field-access node resolves to.
 *
 * An `fn` value stored in a table field goes through this same slot, so a call site can obtain the
 * slot's effect clause from it.
 *
 * @param e  The field-access node.
 * @return   The matching field definition; NULL when there is no record.
 */
FieldDef *planField(const Expr *e);

/**
 * @brief Record the field definition a field-access node resolves to.
 *
 * @param e   The field-access node.
 * @param fd  The matching field definition.
 */
void planSetField(Expr *e, FieldDef *fd);

/**
 * @brief Get the concrete type an associated-item call or an enum-value node resolves to.
 *
 * Code generation uses it to obtain the type name after instantiation.
 *
 * @param e  The associated-item call or enum-value node.
 * @return   The resolved type; NULL when there is no record.
 */
Type     *planAssocOwner(const Expr *e);

/**
 * @brief Record the concrete type an associated-item call or an enum-value node resolves to.
 *
 * @param e  The associated-item call or enum-value node.
 * @param t  The resolved type.
 */
void planSetAssocOwner(Expr *e, Type *t);

/**
 * @brief Tell whether a call is made through a function value rather than a named declaration.
 *
 * @param e  The call node.
 * @return   `true` when it goes through a function value; `false` when there is no record.
 */
bool     planCallViaFn(const Expr *e);

/**
 * @brief Record that a call is made through a function value.
 *
 * @param e  The call node.
 * @param v  `true` when it goes through a function value.
 */
void planSetCallViaFn(Expr *e, bool v);

/**
 * @brief Record a conversion from a capture-free closure to a function pointer.
 *
 * This decision belongs to one expression. MIR evaluates a stored closure
 * or projection before supplying the statically known code pointer. Other
 * uses of the same binding keep the original closure type.
 *
 * @param e  Expression supplying the closure.
 * @param v  Whether the context expects the code pointer here.
 */
void planSetLamFnPtr(Expr *e, bool v);
/**
 * @brief Record that a compound assignment is a call of the type's `fn +=` hook.
 *
 * `x += y` means `x = x + y` by default. A type that defines the compound form turns the statement
 * into a call that may write the receiver in place, and then the result is not assigned back: the
 * hook's job is the write. Codegen reads this bit to emit the call alone.
 *
 * @param s  The assignment statement.
 * @param v  true when this statement is an in-place call.
 */
void planSetCompoundCall(Stmt *s, bool v);

/**
 * @brief Which `const` parameter an identifier names, or -1 when it names none.
 *
 * `[N]T` makes `N` usable inside the body (`for i in 0..N`). A body is checked once, as a
 * template, so the checker records *which* parameter it is; the value belongs to the instance,
 * and codegen emits one function per length.
 *
 * @param e  Identifier expression.
 * @return   Index into the function's type-parameter list, or -1.
 */
int planLenParam(const Expr *e);

/**
 * @brief Record that an identifier names a `const` parameter.
 *
 * @param e    Identifier expression.
 * @param idx  Index of the parameter in the function's type-parameter list.
 */
void planSetLenParam(Expr *e, int idx);
/**
 * @brief Is this compound assignment an in-place call?
 *
 * @param s  The assignment statement.
 * @return   true when the type defines the compound form.
 */
bool planCompoundCall(const Stmt *s);
/**
 * @brief Record that a `new T[n]` initializer is the constructor of a `@buffer` type.
 *
 * `let b: buf<T> = new T[n]` says the annotation names the **owning** form of the buffer, so the
 * initializer is that type's one-argument constructor: same element type, storage that the value
 * owns, and a `@drop` that hands it back. Codegen reads this bit and emits the call instead of an
 * allocation.
 *
 * @param e  The `new` expression.
 * @param v  true when the context asked for the owning form.
 */
void planSetNewAsBuffer(Expr *e, bool v);
/**
 * @brief Is this `new` expression the constructor of a `@buffer` type?
 *
 * @param e  The `new` expression.
 * @return   true when codegen must emit the constructor call.
 */
bool planNewAsBuffer(const Expr *e);

/** @brief Does this move require a proof that all address uses are temporary? */
bool planMoveBorrowCheck(const Expr *e);
/** @brief Defer a move's borrow check until specialized call contracts are available. */
void planRequireMoveBorrowCheck(Expr *e);

/**
 * @brief Check whether this use supplies a bare function pointer.
 *
 * @param e  Expression supplying the closure.
 * @return   True for a checked conversion at this expression.
 */
bool planLamFnPtr(const Expr *e);

/**
 * @brief Get whether this expression is boxed into an `any`.
 *
 * @param e  The expression the checker accepted for boxing.
 * @return   `true` when code generation must wrap the value in an `ExtcAny`.
 */
bool planAnyBox(const Expr *e);

/**
 * @brief Record that an expression is boxed into an `any`.
 *
 * @param e  The expression; its own type is what gets boxed.
 * @param v  `true` to box it.
 */
void planSetAnyBox(Expr *e, bool v);

/**
 * @brief Get the concrete type an `any` expression is unboxed into.
 *
 * @param e  The expression whose type is `any`.
 * @return   The type the context asked for, or NULL when this is not an unboxing site.
 */
const Type *planAnyTo(const Expr *e);

/**
 * @brief Record that a method call dispatches on the run-time type of an `any` receiver.
 *
 * Such a call resolves no `FuncDef` at compile time, so code generation has to emit a dispatcher
 * that switches on the value's descriptor; this bit is what marks the call site for it.
 *
 * @param e  The `EX_METHOD` expression.
 * @param v  true when the callee is chosen by the receiver's descriptor.
 */
void planSetDynCall(Expr *e, bool v);

/**
 * @brief Whether this call site dispatches on the run-time type of an `any` receiver.
 *
 * @param e  The `EX_METHOD` expression.
 * @return   true when code generation must emit (or reuse) a dispatcher for it.
 */
bool planDynCall(const Expr *e);

/**
 * @brief Record that an `any` expression is unboxed into a concrete type.
 *
 * @param e   The expression; its own type stays `any`.
 * @param to  The type the context asked for, checked at run time.
 */
void planSetAnyTo(Expr *e, const Type *to);

/**
 * @brief Get the pad primitive an f-string format-specifier slot selects.
 *
 * @param e  The method-call node (`__extc_pad`).
 * @return   The selected primitive; `PLAN_PAD_NONE` when there is no record.
 */
PlanPadKind planPadKind(const Expr *e);

/**
 * @brief Record the pad primitive an f-string format-specifier slot selects.
 *
 * @param e  The method-call node (`__extc_pad`).
 * @param v  The selected primitive.
 */
void planSetPadKind(Expr *e, PlanPadKind v);

/** @brief Borrow the instance's method type arguments. An unresolved call yields an empty
 * vector. */
Vec planMethodTypes(const Expr *e);
/** @brief Retain the method type argument vector by pointer for the remaining lifetime of the
 * plan. */
void planSetMethodTypes(Expr *e, const Vec *types);

/* ---- depth and origin facts --------------------------------------------------------
 *
 * The parameter is `void *`: `refDepth` lives both on an `Expr` and on the checker's `Sym`, and one
 * accessor answers for both. */

/**
 * @brief Get the reference/escape depth recorded on a node.
 *
 * A larger number means a deeper block and therefore a shorter lifetime; `0` means the layer
 * outside this frame, i.e. the lifetime the caller chose, and is also the default when there is no
 * record. The same accessor serves expressions and the checker's bindings, hence the `void *`
 * parameter.
 *
 * @param node  The node to look up.
 * @return      The recorded depth; 0 when there is no record.
 */
int  anRefDepth(const void *node);

/**
 * @brief Record a node's reference/escape depth.
 *
 * @param node  The target node.
 * @param v     The depth; 0 means the layer outside this frame.
 */
void anSetRefDepth(void *node, int v);

/**
 * @brief Get the layer a call's result stays in.
 *
 * `-1` means the result outlives this frame and the call has to hand out its own home arena;
 * `>= 1` means the result stays at that explicit block level; `0` means no `mut ref` argument gave
 * a reason and the final pass decides from the current block.
 *
 * @param node  The call node.
 * @return      The recorded depth; 0 when there is no record.
 */
int  anHomeDepth(const void *node);

/**
 * @brief Record the layer a call's result stays in.
 *
 * It must be updated together with the arena argument the call actually passes down; the two may
 * not disagree.
 *
 * @param node  The call node.
 * @param v     The layer the result is in; `-1` means longer than this frame.
 */
void anSetHomeDepth(void *node, int v);

/**
 * @brief Get the lexical block level an allocation point sits in.
 *
 * The arena level may be rewritten to the home sentinel, so the lexical level keeps a slot of its
 * own.
 *
 * @param node  The allocation-point node.
 * @return      The recorded level; 0 when there is no record.
 */
int  anLexicalLevel(const void *node);

/**
 * @brief Record the lexical block level an allocation point sits in.
 *
 * @param node  The allocation-point node.
 * @param v     The block level.
 */
void anSetLexicalLevel(void *node, int v);

/* ---- call-site markers for builtin forms -------------------------------------------
 *
 * A builtin form has no callee pointer to recognise it by, so the checker marks the **call node**
 * and code generation recognises it by the mark. */

/**
 * @brief Get the worker function in a `parallel::run(worker, ...)` call.
 *
 * @param e  The call node.
 * @return   The worker function; NULL when it is not such a call.
 */
FuncDef *planParWorker(const Expr *e);

/**
 * @brief Record the worker function in a `parallel::run(worker, ...)` call.
 *
 * @param e   The call node.
 * @param wf  The worker function.
 */
void     planSetParWorker(Expr *e, FuncDef *wf);

/* ---- impl / trait / module facts ---------------------------------------------------
 *
 * All four are read by code generation. `trait` / `target` are resolved while the checker interns
 * type names; `usedDyn` / `usesDyn` are set at the moment a `dyn` form is seen and decide whether
 * the dyn runtime is emitted. */

/**
 * @brief Get the trait an `impl` block implements.
 *
 * @param im  The `impl` block definition.
 * @return    The implemented trait; NULL for an inherent `impl` or before resolution.
 */
TraitDef *planImplTrait(const ImplDef *im);

/**
 * @brief Record the trait an `impl` block implements.
 *
 * @param im  The `impl` block definition.
 * @param tr  The implemented trait.
 */
void      planSetImplTrait(ImplDef *im, TraitDef *tr);

/**
 * @brief Get the concrete type an `impl` block resolves to.
 *
 * @param im  The `impl` block definition.
 * @return    The target type; NULL when there is no record.
 */
Type     *planImplTarget(const ImplDef *im);

/**
 * @brief Record the concrete type an `impl` block resolves to.
 *
 * @param im  The `impl` block definition.
 * @param t   The target type.
 */
void      planSetImplTarget(ImplDef *im, Type *t);

/**
 * @brief Get the template a function instance was generated from.
 *
 * @param f  The target function.
 * @return   The template function; NULL when `f` is not an instance.
 */
FuncDef *planTemplate(const FuncDef *f);

/**
 * @brief Get an instance's C name.
 *
 * @param f  The target function.
 * @return   The C name; NULL when there is no record.
 */
const char *planInstName(const FuncDef *f);

/* ---- arena and zone plan ----------------------------------------------------------- */

/**
 * @brief Get the arena level an allocation point should use.
 *
 * The `ARENA_HOME` sentinel means "use the home arena the caller passed"; a larger number means a
 * shorter lifetime.
 *
 * @param e  The allocation-point expression.
 * @return   The recorded level; 0 when there is no record.
 */
int  planArenaLevel(const Expr *e);
/**
 * @brief Tell whether a function creates a pool, either directly or through a callee.
 *
 * The value is only final once the call-graph closure has run.
 *
 * @param f  The function to query.
 * @return   true when it creates a pool; false when there is no record.
 */
bool planMakesPool(const FuncDef *f);
/**
 * @brief Parameter a returned view borrows its storage from.
 *
 * A call site that sees a record treats the result as storage that already exists, so the result
 * reaches the level of that storage rather than the level of the call's own block.
 *
 * @param f  The function to query.
 * @return   The parameter index (a method receiver is 0), `RET_BORROW_CONFLICT` when two `return`
 *           statements named different sources, or -1 when no source is recorded.
 */
int planRetBorrowArg(const FuncDef *f);
/**
 * @brief Field of the parameter a returned view borrows its storage from.
 *
 * @param f  The function to query.
 * @return   The field index, or -1 for the parameter's own storage and when no source is recorded.
 */
int planRetBorrowField(const FuncDef *f);
/**
 * @brief Tell whether a loop's condition allocates storage.
 *
 * When true, code generation wraps the loop in an arena reclaimed every round, so allocations in
 * the condition return at the end of the round.
 *
 * @param s  The loop statement to query.
 * @return   true when the condition allocates; false when there is no record.
 */
bool planCondAllocs(const Stmt *s);

/**
 * @brief Get the step statement of a desugared `for`.
 *
 * The step statement is syntax and is stored on the loop body, because `continue` must reach it;
 * once the loop is rewritten into an iterator there is no step any more, and this returns NULL.
 *
 * @param s  The loop-body statement to query.
 * @return   The step statement; NULL when the step has been dropped, `s` is NULL, or there is no
 *           step.
 */
Stmt *planForStep(const Stmt *s);

/* ---- coroutine family -------------------------------------------------------------- */

/**
 * @brief Tell whether a function is a coroutine.
 *
 * A coroutine's value is a frame handle rather than an ordinary C function.
 *
 * @param f  The function to query.
 * @return   true when it is a coroutine; false when there is no record.
 */
bool   planIsCoro(const FuncDef *f);
/**
 * @brief Get the type of the value a coroutine `yield`s.
 *
 * For `coroutine<A, B>` this is the last type argument; for the single-argument `coroutine<T>` it is
 * that one argument.
 *
 * @param f  The function to query.
 * @return   The yielded value's type; NULL when it is not a coroutine or there is no record.
 */
Type  *planYieldType(const FuncDef *f);
/**
 * @brief Get the C struct type of a coroutine frame.
 *
 * The frame struct's field layout matches the fields code generation emits, and the protocol
 * methods driving the coroutine hang off it.
 *
 * @param f  The function to query.
 * @return   The frame struct type; NULL when it is not a coroutine or the frame is not set up yet.
 */
Type  *planCoroFrameType(const FuncDef *f);
/**
 * @brief Get the protocol number of a synthesised protocol method.
 *
 * A protocol method has no body and is expanded inline at the call site by code generation; the
 * number says which method it is: next/value/send on the frame are 1/2/5, and on the handle they are
 * 3/4/6.
 *
 * @param f  The function to query.
 * @return   The protocol number; 0 for an ordinary function.
 */
int planCoroProto(const FuncDef *f);
/** @brief Find the trusted method selected by resolution, or zero. */
ProviderId planProvider(const FuncDef *f);
/**
 * @brief Tell whether a block task's captured names have been filled in as its parameters.
 *
 * A `spawn { ... }` block becomes a private function at parse time; the names the block
 * captures are only known once the enclosing body is checked, so that function is checked in a
 * second body pass, and only when this bit is set.
 *
 * @param f  The function to query.
 * @return   True when the checker has filled the captures in.
 */
bool planTaskBlockLowered(const FuncDef *f);

/* ---- setters (written by the checker) ----------------------------------------------
 *
 * Every write goes through a setter, so the write sites are the single place where assertions can be
 * added or the storage swapped uniformly. A setter with a NULL node is a no-op: some plan questions
 * are asked about nodes that do not exist. */

/**
 * @brief Record the arena level an allocation site should use.
 *
 * @param e  The allocation-site expression (`new`, or a call that may allocate).
 * @param v  The arena level: ARENA_HOME means the home arena, k >= 1 the arena of the block at
 *           level k.
 */
void planSetArenaLevel(Expr *e, int v);

/**
 * @brief Record whether a function creates a pool, either directly or through a callee.
 *
 * @param f  The function.
 * @param v  true when it creates a pool.
 */
void planSetMakesPool(FuncDef *f, bool v);
/**
 * @brief Record which parameter a returned view borrows its storage from.
 *
 * @param f      The function; NULL ignores this write.
 * @param arg    Parameter index the storage comes from, or `RET_BORROW_CONFLICT`.
 * @param field  Field of that parameter, -1 for the parameter's own storage.
 */
void planSetRetBorrow(FuncDef *f, int arg, int field);
/**
 * @brief Record whether a loop's condition allocates storage.
 *
 * @param st  The loop statement.
 * @param v   true when the condition allocates.
 */
void planSetCondAllocs(Stmt *st, bool v);
/**
 * @brief Record that the step statement of a desugared `for` is dropped.
 *
 * Once the loop is rewritten into an iterator it is advanced by the iterator's `next()`, `continue`
 * does not have to jump to the step label, and the label is not emitted either.
 *
 * @param st  The loop-body statement that carried the step statement.
 */
void planSetForStepDropped(Stmt *st);

/**
 * @brief Record whether a function is a coroutine.
 *
 * @param f  The function.
 * @param v  true when it is a coroutine.
 */
void planSetIsCoro(FuncDef *f, bool v);

/**
 * @brief Record the type of the value a coroutine `yield`s.
 *
 * @param f  The coroutine function.
 * @param v  The yielded value's type.
 */
void planSetYieldType(FuncDef *f, Type *v);

/**
 * @brief Record the C struct type of a coroutine frame.
 *
 * @param f  The coroutine function.
 * @param v  The frame struct type.
 */
void planSetCoroFrameType(FuncDef *f, Type *v);

/**
 * @brief Record the protocol number of a synthesised protocol method.
 *
 * @param f  The synthesised protocol method.
 * @param v  The protocol number: next/value/send on the frame are 1/2/5, and on the handle 3/4/6.
 */
void planSetCoroProto(FuncDef *f, int v);
/** @brief Bind a prelude method at synthesis time. */
void planSetProvider(FuncDef *f, ProviderId id);
/**
 * @brief Record that a block task's captured names have been filled in as its parameters.
 *
 * @param f  The block task's private function.
 * @param v  True once the checker has filled the captures in.
 */
void planSetTaskBlockLowered(FuncDef *f, bool v);
/**
 * @brief Record the C name used when emitting an instance.
 *
 * The name is built from the template name followed by each type argument's rewritten string, is
 * written once at instantiation, and is used both for the emitted definition and for the call sites.
 * Only the pointer is stored, so the string must stay valid until it is read later.
 *
 * @param f     The instance function definition; NULL ignores this write.
 * @param name  The C name.
 */
void planSetInstName(FuncDef *f, const char *name);

/* ---- writing the resolved callee (the checker) ------------------------------------- */

/**
 * @brief Record the callee a call site resolves to, as the default answer.
 *
 * A call site inside a generic body is shared by all instances of that body, and each instance's
 * answer is recorded per body by `planSetAltCallee`; this function writes the one read when the site
 * belongs to no instance, and `planCallee` returns it when there is no emission context.
 *
 * @param e       The call-site (or function-value) expression; NULL ignores this write.
 * @param callee  The resolved function definition; may be NULL when there is no resolution.
 */
void planSetCallee(Expr *e, FuncDef *callee);
/**
 * @brief Record the callee a call site resolves to, per enclosing function body or type instance.
 *
 * One call site inside a generic body is shared by all instances of that body, and each instance may
 * resolve to a different function (`wrap<i32>` calls `pick_i32`, `wrap<meter>` calls `pick_meter`),
 * so the answer is recorded per (call site, enclosing body) pair and at least one of `enclosing` and
 * `inst` has to be given. Repeating the write for the same pair only overwrites the callee, because
 * the deferred-call closure replays several rounds.
 *
 * @param e          The call-site expression; NULL ignores this write.
 * @param enclosing  The function instance containing the call site; NULL when resolving inside a
 *                   method body.
 * @param inst       The type instance containing the call site; NULL when resolving inside a free
 *                   function body.
 * @param callee     The function definition resolved inside that enclosing body.
 */
void planSetAltCallee(Expr *e, FuncDef *enclosing, const Type *inst, FuncDef *callee);

/* ---- the emission context (code generation) ----------------------------------------
 *
 * Code generation brackets "which function is being emitted" with this pair of functions, so that
 * `planCallee` can answer "inside this instance's body, what does this call site resolve to". Leaving
 * is not optional: without leaving, emitting the next function keeps seeing the previous instance's
 * answers. */

/**
 * @brief Record the function code generation is emitting.
 *
 * Once set, `planCallee` prefers the callee resolution recorded for that body; after emitting one
 * body `planLeaveFunc` has to be called to clear it, otherwise the next body reads the previous
 * instance's answers.
 *
 * @param f  The function definition being emitted.
 */
void planEnterFunc(const FuncDef *f);

/**
 * @brief Clear the function code generation is emitting.
 *
 * Used as a pair with `planEnterFunc`: clear it after emitting a body so that `planCallee` stops
 * answering for the previous instance.
 */
void planLeaveFunc(void);
/**
 * @brief Record the type instance whose method body code generation is emitting.
 *
 * A generic struct's method bodies are shared by every type instance of that struct, so call sites
 * inside a method body are recorded per type instance and `planCallee` answers from that. Use it as
 * a pair with `planLeaveInst`.
 *
 * @param t  The type instance whose method body is being emitted.
 */
void planEnterInst(const Type *t);

/**
 * @brief Clear the type instance whose method body code generation is emitting.
 *
 * Used as a pair with `planEnterInst`; after clearing, `planCallee` stops answering for that type
 * instance.
 */
void planLeaveInst(void);
/**
 * @brief Record which template function an instance was instantiated from.
 *
 * The template pointer is kept in a plan side table rather than in a node field: the same pointer
 * decides the instance's name, its type arguments, and which body it shares. Instantiation writes it
 * after the shallow copy of the instance, because the shallow copy cannot carry this pointer.
 *
 * @param f     The instance function definition; NULL ignores this write.
 * @param tmpl  The template function definition used for the instantiation.
 */
void planSetTemplate(FuncDef *f, FuncDef *tmpl);

/* ---- compile-time evaluation (comptime) --------------------------------------------
 *
 * A `comptime` function runs at build time. The checker records every place run-time code asks
 * for such a value; the driver runs those calls in a separate program built by the same code
 * generator; code generation then emits each result as one `static const` object that the site
 * reads. One entry per site, in checker order, so the id is the index. */

/** Pending evidence for a representation produced by the build runner. */
typedef struct CtRequirement {
    const struct CtRequirement *next;
    Type *target;
    int line;
} CtRequirement;
/** @brief Record each distinct target domain that a frozen result must satisfy at its use sites. */
void planCtRequire(Arena *arena, int id, Type *target, int line);
/** @brief Check a packed scalar against every deferred consumer constraint, including on cache hits. */
bool planCtAccepts(int id, const unsigned char *bytes, size_t n);

/** @brief One place where run-time code asks a `comptime` function for its value. */
typedef struct {
    const char *scopeOrder; /**< Lexical declaration and concrete arguments for deterministic scheduling. */
    bool sequence; /**< Ordered ordinals with a length prefix. */
    size_t choices; /**< Nonzero only in a type-selection batch. */
    const CtRequirement *requirements;
    GlobalDef *siteBinding; /**< A snapshot of a module initializer, or NULL for a call. */
    FuncDef *siteCallee; /**< The `comptime` function that is called. */
    Expr *siteCall;      /**< The call expression; its arguments are constant expressions. */
    Type *siteType;      /**< The result type, already checked against the value boundary. */
    int line;            /**< Source line of the call site, for diagnostics and the emitted comment. */
    const char *siteFile;/**< Source file of the call site. */
    const unsigned char *res; /**< Result bytes from the runner; NULL until it ran. */
    size_t resLen;            /**< How many bytes `res` holds. */
    const char *extSym;       /**< Non-NULL when the value lives in a side file under this symbol. */
} CtSite;

/**
 * @brief Empty the site table, so a new build starts from id zero.
 */
void planCtReset(void);

/** @brief Suspend ordinary requests while checking a pure group of type choices. */
typedef struct { CtSite *sites; int count; int cap; } CtGroup;
/** @brief Save pending compile-time sites and start a separate group with independent result
 * indices. */
CtGroup planCtBeginGroup(void);
/** @brief Release results owned by the current group and restore the saved site table. */
void planCtEndGroup(CtGroup saved);
/** @brief Register a compile-time selector and its choice count. Reject an empty set or an
 * unregistered call. */
bool planCtSelect(FuncDef *code, Expr *call, size_t choices);

/** @brief Record a named initial snapshot for the build-time program. */
int planCtAddBinding(GlobalDef *binding, const char *path);
/** @brief Assign a stable order among independent requests in different instances. */
void planCtSetOrder(int id, const char *key);
/** @brief Find the site's initial snapshot, or -1 when the binding is ordinary. */
int planCtBinding(const GlobalDef *binding);

/**
 * @brief Record one call site that asks a `comptime` function for its value.
 *
 * @param fn    The `comptime` function being called.
 * @param call  The call expression; its arguments were checked as constant expressions.
 * @param type  The result type, already checked against the value boundary.
 * @param line  Source line of the call, for diagnostics and the emitted comment.
 * @param path  Source file of the call.
 * @return      The new site's id, or -1 when the table could not grow.
 */
int planCtAddCall(FuncDef *fn, Expr *call, Type *type, int line, const char *path);

/**
 * @brief How many call sites the checker recorded.
 *
 * @return The number of entries in the site table.
 */
int planCtCount(void);

/**
 * @brief Read one site by id.
 *
 * @param id  Site id, from zero to `planCtCount()` minus one.
 * @return    The site, or NULL when the id is out of range.
 */
const CtSite *planCtAt(int id);

/**
 * @brief Store the bytes the runner produced for one site.
 *
 * @param id     Site id.
 * @param bytes  The value's bytes; copied, so the caller may free its buffer.
 * @param n      Byte count; zero frees whatever the site held.
 */
void planCtSetResult(int id, const void *bytes, size_t n);

/**
 * @brief Read back the bytes the runner produced for one site.
 *
 * @param id  Site id.
 * @param n   Out-parameter: byte count; `NULL` ignores it.
 * @return    The stored bytes, or NULL when the site has no result.
 */
const unsigned char *planCtResult(int id, size_t *n);

/**
 * @brief Mark a site's value as living outside the generated C.
 *
 * A value too large to spell as an initializer is written to a side file and reaches the
 * product as one externally defined constant object; the C file only declares it. The symbol
 * name is what both the declaration and the assembly use, so it is recorded per site.
 *
 * @param id   Site id; out of range ignores this call.
 * @param sym  The C symbol that holds the bytes; NULL puts the value back inline.
 */
void planCtSetExternal(int id, const char *sym);

/**
 * @brief The side-file symbol of a site, if it has one.
 *
 * @param id  Site id; out of range answers NULL.
 * @return    The symbol name, or NULL when the value is emitted inline.
 */
const char *planCtExternal(int id);

/**
 * @brief Record which compile-time site a call expression materialises.
 *
 * The id lives in the plan's side table, not on the AST node: the checker computes it while the
 * scopes are live, and code generation only reads it.
 *
 * @param e  The call expression; NULL ignores this write.
 * @param v  The site id, or -1 for "this call has no site".
 */
void planSetCtSite(Expr *e, int v);

/**
 * @brief Get the compile-time site a call expression materialises.
 *
 * @param e  The call expression.
 * @return   The site id, or -1 when it is an ordinary run-time call.
 */
int planCtSite(const Expr *e);

#endif /* EXTC_PLAN_H */
