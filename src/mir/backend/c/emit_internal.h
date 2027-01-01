#ifndef EXTC_MIR_EMIT_INTERNAL_H
#define EXTC_MIR_EMIT_INTERNAL_H
#include "mir_c.h"
#include <stdio.h>

/* Sections are opened by the semantic emitter, never guessed from generated
 * braces or comments. Slot indices refer to the actual emitter local table. */
typedef struct {
    size_t prototype, begin, signature, end;
    Vec locals;
    const char *sourcePath;
} McFunction;

typedef struct {
    MirModule *module;
    MirOrigins *origins;
    size_t attributes, attributesEnd, typeOffset, layouts, imports, helpers, data, adapters;
    McProject *project;
    McFunction *functions;
    const char ***memberNames;
} McReadable;

/** @brief Render the shared product with private, source-derived identifiers. */
void mcRenderReadable(McReadable *, Buf *, MirCProduct *);


/* Most member accesses go through mcLvalue. Keep its normal numeric path
 * allocation-free. Other emitters pass their record identity here too. */
extern _Thread_local McReadable *mcReadable;
/** @brief Select the named member without changing the record layout. */
const char *mcReadableMember(const MirRecord *, size_t);
static inline const char *mcMember(const MirRecord *r, size_t k, char *scratch) {
    if (mcReadable) return mcReadableMember(r, k);
    if (k < 10) return (const char *[]){"m0","m1","m2","m3","m4","m5","m6","m7","m8","m9"}[k];
    snprintf(scratch, 32, "m%zu", k);
    return scratch;
}
#define MC_MEMBER(r,k) mcMember((r), (k), (char[32]){0})
#include <math.h>

/** @brief Verify target requirements before emitting service-specific operations. */
const char *mcHostPlan(MirModule *, MirAnalyses *, MirOrigins *, Buf *, const MirRuntime *,
                       MirBody *, bool, bool, bool, bool, bool);
/** @brief Emit compiler-resource headers and the terminal failure adapter. */
void mcBarePreamble(Buf *, MirModule *);
/** @brief Emit the platform-callable single-thread entry. */
void mcBareEntry(Buf *, MirBody *, bool, const MirRuntime *);
#include <string.h>

/** @brief Emit extC string contents as a C literal with exact escape boundaries. */
void mcByteLiteral(Buf *out, const char *s);

typedef struct {
    const char *name;
    MirTypeId typeId;
    bool indirect, guarded;
    MirRegionId scope;
    bool retained;
    const MirInst *initial;
} Local;

typedef struct {
    size_t uses;
    bool borrow, constant, direct, fieldWrite, arrayCall, zeroLocal;
    bool checked; /* Body policy is distinct from analysis proofs. */
    MirCheckProof proven;
    const char *location;
    const MirAbiLayout *callee;
} OperandPlan;

/* Emitter-only state. A local's address is stable within a basic block. */
typedef struct {
    MirSet live;
    size_t uid, capacity;
} McJointMap;

/** @brief Emit visitors for value fields, active variants and global roots. */
void mcJointLayouts(Buf *, MirModule *, const char **, const MirReclamation *, const MirRuntime *, bool);
/** @brief Publish a live root frame when an instruction can collect. */
bool mcJointPush(Buf *, MirModule *, const MirReclamation *, MirBody *, MirBlock *,
                 MirInst *, Vec *, const OperandPlan *, McJointMap *);
/** @brief Keep outgoing references of lexical allocations visible. */
void mcJointWatch(Buf *, MirModule *, const MirReclamation *, const MirStorage *, MirInst *);

enum { MC_SCALAR_FIELDS = 8 };
typedef struct {
    Buf allocation;
    const MirBlock *skip;
    const MirRecord *record;
    MirTypeId ref;
    const MirInst *values[MC_SCALAR_FIELDS]; /* latest scalar defining each initialized field */
} BranchAllocation;

typedef struct {
    BranchAllocation *allocation;
    const char *bypass;
} BranchPlan;

/** @brief Defer private records and prove common scalar exits across alternatives. */
BranchPlan *mcPlanBranches(MirModule *m, MirAnalyses *a, MirBody *fn, Vec *locals, OperandPlan *scratch,
                           const MirStorage *storage, const MirReclamation *gc,
                           const MirValidity *access, const MirControl *control, const bool *weak);
/** @brief Forward a private record's scalar field operations within one block. */
bool mcBranchValue(Buf *out, const char **types, BranchAllocation *branch, const MirInst *i);
/** @brief Publish a fresh record on the only edge that can observe its identity. */
void mcBranchExit(Buf *out, BranchAllocation *branch, MirBlock *b, const char *term);

typedef struct {
    const char *name, *ctype;
    int bits;
    bool isSigned;
} Integer;

/** @brief Look up width, signedness and C spelling for an integer type. */
const Integer *mcIntegerType(const MirType *t);
/** @brief Select the target floating-point spelling for a MIR type. */
const char *mcFloatType(const MirType *t);
/** @brief Select small field lists made of native scalars and fixed arrays thereof. */
bool mcScalarRecord(MirModule *m, MirTypeId id, const MirRecord *r, bool integers);
/** @brief Return the generation fields required by a tracked view. */
const char *mcStampFields(bool tracked);
/** @brief Emit a type and its dependencies once and return its C name. */
const char *mcEmitType(Buf *out, MirModule *m, MirTypeId id, const char **names, bool *seen, const bool *tracked, bool viewRoots, const bool *jointSlots);
/** @brief Emit the exact array type shared by declarations and definitions. */
void mcArrayLayout(Buf *out, MirTypeId id, const MirType *t, const char **names);
/** @brief Resolve a checked local name to its numeric slot. */
size_t mcLocalId(Vec *locals, const char *name);
static inline size_t mcSlot(Vec *locals, const MirInst *i) {
    /* During declaration, a new local is not in the emitted prefix yet. */
    if (i->localId) return i->localId <= locals->len ? (size_t)i->localId - 1 : SIZE_MAX;
    return mcLocalId(locals, i->place.key);
}
/** @brief Internal entry for direct calls on fixed scalar array snapshots. */
bool mcInlineArray(MirModule *m, MirAnalyses *a, MirBody *fn);
/** @brief Emit a private inlined array interface with a fresh result and read-only inputs. */
void mcArraySignature(Buf *out, const char **types, MirBody *fn);
/** @brief Implement the value ABI in terms of the private array interface and open its definition. */
void mcArrayBridge(Buf *out, const char **types, MirBody *fn);
/** @brief Write a function signature with its hidden ABI parameters. */
bool mcSignature(Buf *out, const char **types, MirBody *fn, const MirAbiLayout *layout, bool neverReturns, const MirInlineAdvice *advice, const MirCallSite *spareCall, bool separate);
/** @brief Emit the terminal error path for the selected I/O and threading mode. */
void mcTrapRuntime(Buf *out, bool console, bool threads, bool runner);
/** @brief Embed the Arena operations required by this program. */
void mcArenaRuntime(Buf *out, bool slots, bool weak, bool accounting, bool frames, const MirReclamation *gc);
/** @brief Restore a dead local integer array when all writes have known subscripts. */
void mcRestoreArray(Buf *out, MirModule *m, MirBlock *b, const MirInst *exit,
                    const MirStorage *storage, const OperandPlan *plan, bool counted);
/** @brief Plan sparse zero restoration of one local record at its lexical exit. */
const char *mcPlanRecordRestore(MirModule *m, MirBlock *b, const MirStorage *storage,
                                const OperandPlan *plan, const MirValidity *access,
                                const bool *weak, const bool *queues);
/** @brief Emit helpers for reusable allocation slots. */
void mcReuseRuntime(Buf *out);
/** @brief Recognize operators emitted using C infix syntax. */
bool mcBinaryOp(const char *op);
/** @brief Return the instruction supplying a numbered input. */
MirInst *mcInput(MirInst *i, size_t id);
/** @brief Resolve an addressable projection with its checked storage path. */
const char *mcLvalue(Buf *out, MirModule *m, Vec *locals, MirInst *i, MirOrigins *o, const char *path, const OperandPlan *plan);
/** @brief Lower a supported output operation. */
bool mcOutputCall(Buf *out, MirModule *m, MirInst *i, MirOutput op, bool checked, const char *path, int line);
/** @brief Select a precomputed term or a named instruction result. */
const char *mcOperand(MirModule *m, MirInst *i, size_t j, const char **terms);
/** @brief Recognize division and remainder operations. */
bool mcDivision(const char *op);
/** @brief Recognize bit shifts requiring a checked count. */
bool mcShift(const char *op);
/** @brief Emit a fatal diagnostic with its source path and line. */
void mcSnapshotBytes(Buf *out, MirModule *m, size_t global, const char *loc,
                     const bool *tracked, const char *path, int line);
/** @brief Emit a runtime failure with its original source path and line. */
void mcEmitTrap(Buf *out, const char *path, int line, const char *message);
/** @brief Generate the required checks for an element access. */
void mcCheckElement(Buf *out, MirModule *m, MirTypeId item, const char *loc, const char *path, int line);
/** @brief Lower a checked memory primitive. */
bool mcMemoryOperation(Buf *out, MirModule *m, const char **types, MirInst *i, Primitive op, const MirReclamation *gc, const MirValidity *access, bool checked, const char *path, int line);
/** @brief Generate arithmetic guards that the analysis could not discharge. */
bool mcArithmeticChecks(Buf *out, MirModule *m, MirInst *i, MirOrigins *o, const char *path, MirCheckProof proven);
/** @brief Preserve finite and nonfinite values in C literal form. */
void mcEmitRealLiteral(Buf *out, double value);
/** @brief Emit a value expression for a supported MIR instruction. */
bool mcExpression(Buf *out, MirModule *m, MirInst *i, const char *type, const char *loc, const char *arena, const char **terms, OperandPlan *plan);
/** @brief Build an inline scalar term while preserving evaluation order. */
const char *mcScalarTerm(MirModule *m, MirBlock *b, size_t codeLen, Vec *locals, const MirStorage *storage, const MirCallSite *spareCall, bool parameter);
/** @brief Emit a view with the storage and generation selected for its base. */
bool mcViewValue(Buf *out, MirModule *m, const char **types, MirInst *i, MirOrigins *o, const char *path, bool checked, bool tracked, Vec *locals, const MirReclamation *gc, MirCheckProof proven);
/** @brief Determine which operands can be used directly within a block. */
void mcPlanOperands(MirModule *m, MirAnalyses *a, MirBlock *b, Vec *locals, OperandPlan *plan);
/** @brief List the hidden Arena arguments in ABI order. */
const char *mcArenaOperands(MirModule *m, MirArenaOperands row);
/* Immutable context shared by control-flow threading and edge emission. */
typedef struct {
    MirModule *m;
    MirBody *fn;
    MirOrigins *origins;
    const MirStorage *storage;
    const MirReclamation *gc;
    const MirValidity *access;
    Vec *locals;
    const bool *queues;
    const char *path, *cache;
    bool slots, restore, stackLocals;
} McEdges;

/** @brief Test for an observable edge action, including root retirement. */
bool mcEdgeEffects(const McEdges *e, const MirBlock *b, MirScopeEdge edge);
/** @brief Resolve effect-free forward jumps without changing the analysis CFG. */
const size_t *mcForwardEdges(const McEdges *e, const MirControl *control);
/** @brief Perform verified scope transitions in their original order. */
void mcEmitEdge(Buf *out, const McEdges *e, MirBlock *b, MirScopeEdge edge,
                const OperandPlan *plan, const char *clear);

/** @brief Lower one instruction from the executable prefix. */
bool mcInstruction(Buf *out, MirModule *m, const char **types, Vec *locals, MirInst *i, MirOrigins *o, const char *path, const MirStorage *storage, OperandPlan *plan, const MirValidity *access, const bool *weakTypes, unsigned activity, const MirReclamation *gc, MirGcOp gcOp, const char *roots, size_t literal);
/** @brief Validate a view before reading a call operand. */
void mcGuardOperand(Buf *out, MirModule *m, const MirValidity *v, MirInst *arg, const char *path, int line);
/** @brief Emit the blocks and local state of one MIR function. */
const char *mcBody(Buf *out, MirModule *m, const char **types, MirBody *fn, MirOrigins *o, const MirStorage *storage, MirAnalyses *a, const bool *queues, bool slots, const bool *weakTypes, bool threads, const char *path, bool partitioned);
/** @brief Serialize a checked constant tree as a C initializer. */
void mcStaticData(Buf *out, MirModule *m, const char **types, MirTypeId id, const MirConstant *v);
/** @brief Write a trace path through fields and repeated array elements. */
void mcTraceSuffix(Buf *out, const MirTracePath *path, bool indirect);
/** @brief Test whether compilation explicitly requests the model collector. */
bool mcGcModel(void);
/** @brief Test whether a bounded lexical graph can use its home instead of shared tracing. */
static inline bool mcLexicalGraph(const MirReclamation *gc, MirGcOp op, size_t uid) {
    return gc->tier == MIR_GC_SWEEP && (op == MIR_GC_NEW || op == MIR_GC_BARRIER) &&
           gc->points && gc->points[uid].localBound && !mcGcModel();
}
/** @brief Embed the collector selected by the verified reclamation plan. */
void mcEmitCollector(Buf *out, MirModule *m, const MirReclamation *gc, const char **types);
/** @brief Generate traversal over the reference slots of an aggregate. */
void mcTraceLoop(Buf *out, const MirTracePath *path);
/** @brief Generate planned write barriers for a store. */
void mcEmitBarriers(Buf *out, MirModule *m, const MirReclamation *gc, const MirInst *i, const char *loc);
/** @brief Emit barriers for copied reference slots. */
void mcCopyBarriers(Buf *out, const MirTraceLayout *layout, size_t dst, size_t src, size_t n);
/** @brief Preserve the storage needed by incremental root scanning. */
bool mcRetainWideLocal(const MirReclamation *gc, const MirStorage *storage, MirBody *fn, size_t slot);
/** @brief Construct the function's root table from the reclamation plan. */
const char *mcRootTable(MirModule *m, const MirReclamation *gc, Vec *locals, MirBlock *b, size_t at, const OperandPlan *plan, size_t params, const MirStorage *storage);
/** @brief Clear expired roots, or test for work when out is NULL. */
bool mcClearExitedRoots(Buf *out, const MirReclamation *gc, Vec *locals, MirBody *fn, size_t scope, bool retired);
/** @brief Restore source locations around an embedded C fragment. */
void mcCSourceLine(Buf *out, const char *file, int line);
/** @brief Generate declarations and providers for imported C interfaces. */
const char *mcCImports(Buf *out, MirModule *m, const char **types, bool events, CSourceOptions source);
/** @brief Emit a call through the selected C interface. */
bool mcForeignCall(Buf *out, MirModule *m, MirInst *i, const char **terms);
/** @brief Generate public C entry points for exported MIR functions. */
const char *mcCExports(Buf *out, MirModule *m, const char **types, MirAnalyses *a, bool console, bool state);
/** @brief Emit ABI conversion wrappers for C callbacks. */
const char *mcCAdapters(Buf *out, MirModule *m, const char **types, MirAnalyses *a, bool console);
/** @brief Embed native thread support for task execution. */
void mcThreadRuntime(Buf *out, bool console, bool state, const MirRuntime *rt,
                     const ProviderCatalog *abi, bool polling);
/** @brief Emit channel operations and optional wake support. */
void mcChannelRuntime(Buf *out, bool threads, bool wake);
/** @brief Emit shared storage primitives used by tasks. */
void mcSharedRuntime(Buf *out);
/** @brief Expand a trusted library binding using verified operands. */
bool mcProviderOperation(Buf *out, MirModule *m, const char **types, MirInst *i, const MirStorage *storage, bool checked, const char *path, int line);
/** @brief Declare local storage for structured task groups. */
void mcGroupLocals(Buf *out, MirBody *fn, bool frame);
/** @brief Generate helpers for the program's task groups. */
const char *mcEmitGroups(Buf *out, MirModule *m, const char **types, MirAnalyses *a);
/** @brief Lower one task group operation. */
bool mcGroupOperation(Buf *out, MirModule *m, const char **types, MirBody *fn, MirInst *i,
                      const MirStorage *storage, const MirReclamation *gc, const char *path, int line);
/** @brief Emit helpers for parallel iteration. */
void mcParallelRuntime(Buf *out);
/** @brief Lower a parallel operation with its scheduling arguments. */
void mcParallelOperation(Buf *out, MirModule *m, MirInst *i, MirAnalyses *a, bool checked, const char *path, int line);
/** @brief Bind local names to their coroutine frame slots. */
void mcFrameAliases(Buf *out, const MirSuspension *frame, const MirStorage *storage, const bool *queues, bool begin);
/** @brief Generate dispatch to suspended control-flow points. */
void mcFrameResume(Buf *out, MirBody *fn, const MirSuspension *frame);
/** @brief Generate coroutine frame types and resume helpers. */
const char *mcEmitFrames(Buf *out, MirModule *m, const char **types, MirAnalyses *a, bool **queues);
/** @brief Only mutable storage and cleanup owners need an activation. */
static inline bool mcInstanceGlobal(const MirGlobal *g) { return g->writable || g->cleanup; }
/** @brief Emit per-invocation data and determine whether startup needs state. */
const char *mcProgramData(Buf *out, MirModule *m, const char **types, bool program, bool *state, Vec *tables);
/** @brief Append the optional standalone unit of immutable arrays. */
void mcProgramTables(Buf *out, MirModule *m, const char **types, Vec *tables);
/** @brief Generate the host entry adapter for the program. */
void mcProgramEntry(Buf *out, MirBody *entry, bool commands, bool console, bool state, const MirRuntime *rt, bool sharedGc);
#endif
