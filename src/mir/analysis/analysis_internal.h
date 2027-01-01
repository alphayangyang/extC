#ifndef EXTC_ANALYSIS_INTERNAL_H
#define EXTC_ANALYSIS_INTERNAL_H
#include "analysis.h"

struct MirAnalyses {
    MirModule *moduleIR;
    struct MirReuse *reuse; /* optional Forge-only procedure snapshot */
    MirOrigins *origins;
    size_t revision;
    MirFacts *facts;
    MirPaths **paths;
    MirProvenance *values;
    MirRegions **regions;
    MirConstraints **constraints;
    MirCallRegions *calls;
    MirAbiLayout **layouts;
    MirCapabilities *capabilities;
    MirGlobalEffects *globalEffects;
    MirControl *control; /* stable block reachability precedes heap flow */
    bool controlComplete; /* trap and guard proofs are available only after flow */
    MirValidity *validity;
    MirActivity **activity;
    MirSuspension **suspension;
    MirExecution **execution;
    MirCompletionOutcomes *outcomes; /* allocated on the first conditional proof */
    MirSet *completed; /* formal leaf slots discharged on every normal return */
    MirBorrow **borrows;
    MirStorage *storage;
    MirValueCapabilities **valueCaps;
    MirParamContract **contracts;
    MirCallContract **bounds;
    MirTransfers **transfers;
    MirInlineAdvice *inlining;
    MirReclamation *reclamation;
};

typedef struct MirLoanRanges MirLoanRanges;
/** @brief Index stable local bindings on the first apparent overlap in a body. */
MirLoanRanges *mirLoanRanges(MirModule *m, MirBody *fn);
/** @brief Prove two accesses disjoint for the entire lifetime of a task group. */
bool mirLoansSeparate(const MirLoanRanges *r, MirRegionId group, const MirInst *a, const MirInst *b);

/* A verified wrapper's address and its single dependent storage range. */
typedef struct {
    const MirInst *view;
    const char *field;
    MirSet slot;
} MirLoanCarrier;

/** @brief Recover the two origins of an exclusively borrowed user wrapper. */
MirLoanCarrier mirLoanCarrier(MirAnalyses *a, MirBody *fn, const MirInst *arg);

/* Structural limits for one function and a single flow-state row. */
enum { MIR_FLOW_MAX_CELLS = 8 * 1024 * 1024, MIR_FLOW_MAX_NAMES = 65536 };

/** @brief Classify a local trap using only the supplied guards and proofs. */
unsigned mirLocalTrapReasons(MirModule *m, const MirValidity *access, MirInst *i, MirCheckProof proven);
/** @brief Determine whether a previous snapshot passed validation for this target. */
bool mirHasPrior(const MirAnalyses *a);
/** @brief Distinguish a current scalar-only validation from replayed facts. */
void mirRecordScalarCheck(MirAnalyses *a);

/* Local results are positional within the checked function. Returned records
 * never contain a prior-revision pointer or a module-wide temporary UID. */
/** @brief Replay exact integer folds at current body-local positions. */
bool mirReplayFold(MirAnalyses *a, MirBody *fn);
/** @brief Tell the pass manager whether replay changed this body. */
bool mirFoldReplayedChange(MirAnalyses *a, MirBodyId id);
/** @brief Save one exact fold with its local instruction ordinal. */
void mirRecordFold(MirAnalyses *a, MirBody *fn, size_t ordinal, int64_t value);
/** @brief Rebind a closed return proof to the current blocks and source lines. */
bool mirReplayReturns(MirAnalyses *a, MirBody *fn, MirControl *out, MirBlockControl *blocks);
/** @brief Encode return witnesses and terminal calls from the fixed point. */
void mirRecordReturns(MirAnalyses *a, const MirControl *all, const size_t *witness);
/** @brief Restore global access flags only for a closed call graph. */
bool mirReplayEffects(MirAnalyses *a, MirBodyId id, MirGlobalEffects *e, unsigned char *access);
/** @brief Save final global access rows for all freshly solved bodies. */
void mirRecordEffects(MirAnalyses *a, const MirGlobalEffects *all);
/** @brief Restore proven range and guard bits for this optimization phase. */
bool mirReplayRanges(MirAnalyses *a, MirBody *fn, MirCheckProof *proofs);
/** @brief Query guard reuse separately before and after constant folding. */
bool mirRangesReused(MirAnalyses *a, MirBodyId id);
/** @brief Save local proofs before validity-sensitive reads are considered. */
void mirRecordRanges(MirAnalyses *a, MirBody *fn, const MirCheckProof *proofs);

/* GC fixed points use local bindings and body-local temporary ordinals.
 * Rebind all canonical sets into this revision's pool before verification. */
/** @brief Rebuild live sets in the current pool after matching the root layout. */
bool mirReplayRoots(MirAnalyses *a, MirBody *fn, bool plan, MirSetPool *pool, size_t width,
                    const Buf *layout, MirSet *sets, size_t count);
/** @brief Save live sets with shared tails and body-local temporary IDs. */
void mirRecordRoots(MirAnalyses *a, MirBody *fn, bool plan, size_t width, const Buf *layout,
                    const MirSet *sets, size_t count);

/** @brief A pass-by-pass record of the borrow paths visible to callers. */
typedef struct { const size_t *wave; size_t width; } MirFieldWaves;
/** @brief Restore field paths with their original fixed-point discovery rounds. */
void mirReplayFields(MirAnalyses *a, MirBodyId id, size_t limit,
                     const char ***fields, MirFieldWaves *waves);
/** @brief Append paths discovered in one round or discard an incomplete table. */
void mirRecordFields(MirAnalyses *a, MirBodyId id, size_t wave, size_t before,
                     size_t after, const char **fields);

/* Compare the actual caller-local graphs after all target substitutions. */
/** @brief Restore per-exit reachability after comparing current heap graphs. */
bool mirReplayEscapes(MirAnalyses *a, MirBody *fn, const MirFacts *f, MirRegion *sites,
                      MirRegionExit *exits, Buf *key);
/** @brief Save exit-specific parameter and return closures. */
void mirRecordEscapes(MirAnalyses *a, MirBody *fn, const MirFacts *f,
                      const MirRegionExit *exits, Buf *key);
/** @brief Check the full unpropagated graph before applying a lifetime solution. */
bool mirReplayLifetimes(MirAnalyses *a, MirBody *fn, const MirFacts *f, MirRequirement *q, Buf *key);
/** @brief Save the fixed point before choosing concrete storage. */
void mirRecordLifetimes(MirAnalyses *a, MirBody *fn, const MirFacts *f,
                        const MirRequirement *q, Buf *key);

/** @brief Reuse owner liveness only under identical alias and cleanup facts. */
bool mirReplayOwners(MirAnalyses *a, MirBody *fn, Vec *names, MirActivity *out, Buf *key);
/** @brief Encode successful activity tests and guarded owner names. */
void mirRecordOwners(MirAnalyses *a, MirBody *fn, Vec *names, MirActivity *out, Buf *key);

/* Reclamation plan. Every pointer is borrowed from one checked revision. */
typedef enum {
    GP_SKIP, GP_SCALAR, GP_DELETE, GP_STATIC, GP_EMPTY,
    GP_SLOT, GP_STACK, GP_GLOBAL, GP_PROJECT, GP_BACKING, GP_READ,
    GP_RETURN, GP_COMPOSE, GP_LITERAL, GP_PUBLISH, GP_BULK, GP_EXTERNAL,
    GP_DIRECT, GP_OUTPUT, GP_FOREIGN, GP_INTRINSIC, GP_HANDOFF, GP_RETIRE,
    GP_REPEAT, GP_DISPATCH, GP_TAG, GP_WEAK, GP_PICK,
    GP_NO_HOME, GP_UNKNOWN, GP_NO_TARGET, GP_NO_TYPE
} GcRule;

typedef struct {
    GcRule allocation, origin, effect;
    MirArenaArg home;
    const MirInst *base;
    const MirProvenance *sources;
    const MirCallContract *call;
    MirSet roots; /* before this instruction, local ordinals then binding count + uid */
    bool poll;
} GcInstruction;

typedef struct {
    MirSet entry, exit; /* exit includes the terminator operand */
} GcBlockPlan;

typedef struct {
    Vec bindings; /* MirField in parameter/declaration order */
    MirSet pinned; /* address-exposed or resource positions, guarded by validity */
    GcBlockPlan *blocks;
    const MirStorage *storage;
    const MirSuspension *suspension;
    const MirExecution *execution;
    const MirTransfers *transfers;
    const MirValidity *validity;
} GcBodyPlan;

typedef struct GcPlan {
    MirAnalyses *analysis;
    size_t revision;
    MirSetPool *pool;
    GcBodyPlan *bodies;
    GcInstruction *instructions;
    GcRule *globals;
    GcRule *layouts; /* descriptor recipe keyed by concrete MIR type */
} GcPlan;

/** @brief Build a GC plan tied to this analysis instance and revision. */
GcPlan *mirGcPlan(MirAnalyses *a);
/** @brief Project the fixed-point layout rules onto plain sum types. */
const bool *mirGcScalarSums(MirModule *m);
/** @brief Reject stale plans or inconsistencies in layouts, bindings and instruction obligations. */
bool mirVerifyGcPlan(MirAnalyses *a, const GcPlan *plan);
/** @brief Find an instruction's local binding ordinal, or SIZE_MAX if it names none. */
size_t gcBinding(const GcBodyPlan *p, const MirInst *i);
/** @brief Include each nonzero type unless its GC layout is proven scalar. */
static inline bool gcRootType(const GcPlan *p, MirTypeId id) {
    return id && p->layouts[id] != GP_SCALAR;
}

/** @brief Prove a nullable field empty on every path to this local record snapshot. */
bool mirEmptyField(MirModule *m, MirBody *fn, MirBlock *b, MirInst *at, MirInst *base, const char *key);
/** @brief Recognize a non-null use of a unique snapshot known to be null. */
bool mirEmptyRefinement(MirModule *m, MirBody *fn, MirInst *base);
/** @brief Record per-instruction roots and return the binding slots indexed by UID. */
const MirSet *mirInferGcFacts(MirAnalyses *a, MirReclamation *gc);
/** @brief Prove bounded isolated lexical allocations within a managed body. */
void mirInferLocalBounds(MirAnalyses *a, MirBody *fn, MirReclamation *gc, const MirSet *local, MirSet pinned);
/** @brief Choose idle, event collection or sweep and preserve the event proof gap. */
MirGcTier mirRefineTier(MirAnalyses *a, MirReclamation *gc);
/** @brief Select reclamation requirements across the closed module. */
MirReclamation *mirInferReclamation(MirAnalyses *a);
/** @brief Decide lexical, explicit lifetime and tracing obligations per site. */
void mirPlanJoint(MirAnalyses *a, MirReclamation *r);
/** @brief Prove a single issue or an anchored batch per physical home. */
MirGcRoute mirBatchRoute(MirAnalyses *a, MirBody *fn, const MirStorage *s, MirInst *site,
                         MirBlock *start, MirArenaArg home, bool *seen, MirBlock **todo);
/** @brief Compute cost, recursion and call-site advice for every concrete body. */
MirInlineAdvice *mirInferInlining(MirAnalyses *a);

/** @brief Follow each guarded binding through the reachable CFG. */
MirActivity *mirInferActivity(MirAnalyses *a, MirBody *fn);
/** @brief Require definite writes before observing a reserved value or single-object allocation. */
bool mirCheckInitialization(MirAnalyses *a, MirBody *fn, MirBlock *start, MirInst *site, MirActivity *out);
/** @brief Query mutable call mappings before solving placement to avoid circular dependencies. */
MirCallRegions *mirFlowCall(MirAnalyses *a, MirCallSiteId id);
/** @brief Find the nearest common ancestor, treating SIZE_MAX as an absent requirement. */
size_t mirCommonScope(MirBody *fn, size_t x, size_t y);
/** @brief Replace formal sites with actual source sets and the fresh site with its call result. */
MirSet mirSubstituteSites(MirSet mask, const MirSet *args, MirSet fresh);
/** @brief Recover borrowed leaves captured by a store, including nested aggregate members. */
MirSet mirBindingSources(MirAnalyses *a, const MirFacts *f, MirInst *store);
/** @brief Check local address escapes against solved binding and holder lifetimes. */
MirBorrow *mirCheckBorrow(MirAnalyses *a, MirBody *fn, const MirConstraints *solution);
/** @brief Solve per-site lifetime constraints using the reached bindings and region exits. */
MirConstraints *mirSolveConstraints(MirAnalyses *a, MirBody *fn, const MirRegions *r);
/** @brief Ordered effects shared by the call summary and flow analysis. */
unsigned mirOutputEffects(MirOutput output);
/** @brief Read/write/retain modes of one verified storage primitive operand. */
unsigned mirPrimitiveAccess(Primitive op, size_t k);
/** @brief Derive the required argument permissions of a typed provider call. */
unsigned mirProviderAccess(MirModule *m, const MirInst *i, size_t k);
/** @brief Derive ordered external effects and possible shared access from a C boundary. */
unsigned mirForeignEffects(const MirBoundary *b);
/** @brief Interpret operand permissions and retention masks at a C call site. */
unsigned mirForeignAccess(MirModule *m, const MirInst *i, size_t k);
/** @brief Compose call-site evidence without changing the underlying function summaries. */
MirCallContract *mirResolveCall(MirAnalyses *a, const MirInst *i);
/** @brief Solve native parameter forwarding over all specialized bodies. */
void mirInferContracts(MirAnalyses *a);
/** @brief Build transfer decisions for a single verified body. */
MirTransfers *mirResolveTransfers(MirAnalyses *a, MirBody *fn);
/** @brief Solve invalidations over local and interprocedural edges. */
MirValidity *mirInferValidity(MirAnalyses *a);
/** @brief Propagate ordinary scalar state effects over reachable call edges. */
MirGlobalEffects *mirInferGlobals(MirAnalyses *a);
/** @brief Read an exact integer literal or immutable static scalar representable in int64_t. */
bool mirFixedInteger(MirModule *m, const MirInst *i, int64_t *value);
/** @brief Bound a small signed expression without assuming any incoming local facts. */
bool mirIntegerUpper(MirModule *m, MirBlock *b, const MirInst *value, int64_t *upper);
/** @brief Record proven integer bounds and arithmetic guards by instruction id. */
void mirProveRanges(MirAnalyses *a, MirCheckProof *safe, Arena *scratch);
/** @brief Incoming edge count plus both origins when at most two edges reach a block. */
typedef struct {
    MirBlock *first, *second;
    size_t count;
} MirIncoming;

/** @brief Build a per-block predecessor table in caller-provided scratch space. */
MirIncoming *mirPredecessors(Arena *arena, MirBody *fn);
/** @brief Solve normal exits and reachable continuations without querying heap flow. */
MirControl *mirInferReturns(MirAnalyses *a);
/** @brief Complete the cached control summaries with local checks and transitive traps. */
void mirInferControl(MirAnalyses *a);
/** @brief Select the physical operand for one symbolic allocation need. */
MirArenaArg mirArenaTarget(const MirRequirement *q);
/** @brief Substitute one Native owner slot at the caller. */
MirArenaArg mirCallTarget(const MirConstraints *solution, const MirCallRegions *map, size_t formal);
/** @brief Assign physical storage or a blocking reason to each function. */
MirStorage *mirInferStorage(MirAnalyses *a);
/** @brief Propagate Arena and parameter demands to a fixed point over mapped calls. */
MirCapabilities *mirInferCapabilities(MirAnalyses *a);
/** @brief Solve heap flow over normal continuations and populate per-instruction provenance. */
MirFacts *mirSolve(MirAnalyses *a);
/** @brief Compute region use and escape sets separately for each normal exit. */
MirRegions *mirInferRegions(MirAnalyses *a, MirBody *fn, const MirFacts *facts);
/** @brief Collect explanatory retention witnesses within the traversal budget. */
MirPaths *mirCollectPaths(MirModule *unit, MirOrigins *origins, MirBody *fn);
#endif
