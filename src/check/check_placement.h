#ifndef EXTC_PLACEMENT_INPUTS_H
#define EXTC_PLACEMENT_INPUTS_H
#include "check_internal.h"

typedef enum {
    REACH_HOME,     /* `FuncDef.needsHome`: the body reaches a callee that needs a home arena */
    REACH_POOL,     /* `FuncDef.makesPool`: the body may create a pool                       */
    REACH_ALLOC,    /* `FuncDef.allocState`: the body may allocate (also asked lazily)        */
    REACH_USES_HOME /* `FuncDef.usesHome`: the body really reads the home arena it is given  */
} ReachKind;

/* What a round needs: the module being closed, and the type table (`makesPool` resolves protocol
 * methods on generic instances through it). The closures never needed a `Checker *` -- their
 * criterion is `planCallee(e)`, which the checker filled in while the bodies were checked -- and the
 * pointer is here for one reason only: `EXTC_DBG_FX` counts the rounds this driver runs. */
typedef struct { Module *m; TypeTable *tt; Checker *c; } CloseCtx;

/** @brief Iterate a call-graph property until it reaches a fixed point. */
void closeReach(CloseCtx *cx, ReachKind k, void (*round)(CloseCtx *, ReachKind, bool *));
/** @brief Propagate requirements for a caller-provided Arena. */
void roundNeedsHome(CloseCtx *cx, ReachKind k, bool *changed);
/** @brief Propagate actual use of the incoming Arena. */
void roundUsesHome(CloseCtx *cx, ReachKind k, bool *changed);
/** @brief Propagate pool creation through the call graph. */
void roundMakesPool(CloseCtx *cx, ReachKind k, bool *changed);
/** @brief Test whether a statement invokes a function needing a home Arena. */
bool callsNeedsHome(Stmt *body);
/** @brief Count overwrite sites in a statement tree. */
int countOwSites(Stmt *s);
/** @brief Detect stores through dereferenced parameters. */
bool stmtStoresThroughDeref(Checker *c, Stmt *s, FuncDef *f);
/** @brief Explain solved placement choices for the checked functions. */
void reportMemory(Checker *c, Vec *all);
/** @brief Trace a storage depth to its originating allocation. */
bool depthComesFromAlloc2(Checker *c, Expr *e, int hops);
/** @brief Return the depth selected for a checked expression. */
int solvedDepth(Expr *e);
/** @brief Collect the module's functions for placement analysis. */
void allFunctions(Arena *arena, Module *m, Vec *out);
/** @brief Compute the shallowest destination reached by a call result. */
int callSiteMinDestDepth(Checker *c, EArenaSite *rec);
/** @brief Test whether a statement contains an allocation. */
bool stmtHasNew(Stmt *s);
/** @brief Check coroutine constraints deferred until effects are known. */
void coroCheckDeferred(Checker *c, Module *m);
/** @brief Find a parameter's position in its function declaration. */
int paramIndexByName(FuncDef *f, const char *name);
/** @brief Insert a name in the escape-analysis lookup table. */
void escPlace(const char **slots, size_t cap, const char *n);
/** @brief Rebuild the escape lookup table at the requested capacity. */
void escRehash(Checker *c, size_t cap);
#endif
