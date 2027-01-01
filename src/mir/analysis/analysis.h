#ifndef EXTC_ANALYSIS_H
#define EXTC_ANALYSIS_H
#include "mir.h"
#include "origins.h"

#include "site_set.h"

/** @brief Each build request is a single-entry region in the runner.
 * Scheduling uses stable source keys and resolved MIR dependencies. */
typedef struct {
    size_t first, past; /* range of blocks assigned to this computation */
    const char *scopeOrder;
    MirBlock *exit;
} MirBuildRequest;

/** @brief Return SIZE_MAX and a permutation, or a member of a dependency cycle. */
size_t mirBuildOrder(MirModule *m, const MirBuildRequest *requests,
                     const size_t *writers, size_t *order);

/* Confidence applies to one predicate over the current MIR revision.
 * A may witness can coexist with gaps elsewhere in the function. */
typedef enum {
    MIR_PROVEN_PRESENT, MIR_PROVEN_ABSENT, MIR_POSSIBLE, MIR_INDETERMINATE
} MirConfidence;

typedef enum {
    MIR_GAP_LIMIT       = 1u << 0,
    MIR_GAP_CALLEE      = 1u << 1,
    MIR_GAP_ARITY       = 1u << 2,
    MIR_GAP_PARAMETER   = 1u << 3,
    MIR_GAP_BINDING     = 1u << 4,
    MIR_GAP_HEAP        = 1u << 5,
    MIR_GAP_OPERATION   = 1u << 6,
    MIR_GAP_PLACEMENT   = 1u << 7,
    MIR_GAP_SOURCE      = 1u << 8,
    MIR_GAP_ALIAS       = 1u << 9,
    MIR_GAP_NO_PROOF    = 1u << 10,
    MIR_GAP_QUERY       = 1u << 11
} MirGap;

typedef struct {
    MirConfidence confidence;
    unsigned reasons;
} MirEvidence;

enum { MIR_EXT_STDOUT = 1, MIR_EXT_STDERR = 2, MIR_EXT_FLUSH = 4, MIR_EXT_FLUSH_ALL = 8,
       MIR_EXT_FOREIGN = 16, MIR_EXT_SHARED = 32 };

typedef struct {
    MirSet reads, writes, result, retained;
    MirSet *stores; /* indexed by formal */
    bool allocates, unknown;
    bool activates; /* may register a suspended procedure on its owner */
    bool escapesAllocation; /* reachable allocation at a result or formal root */
    unsigned reasons;
    unsigned external; /* ordered effects, independent of Arena capabilities */
    unsigned operations; /* reachable op kinds, including direct callees */
} MirEffects;

typedef struct {
    const char *name;
    size_t uid, originScope; /* SIZE_MAX for parameters */
    bool unique, proxy;
    MirCode producer; /* MIR_LOAD for a parameter */
    size_t ownerSlot; /* one-based callee parameter for an independent call proxy */
} MirSite;

typedef struct {
    size_t site, field;
    MirSet targets;
} MirExitEdge;

typedef struct {
    size_t blockId;
    MirSet result, live;
    const MirExitEdge *edges; /* live nonempty rows in (site, field) order */
    size_t edgeCount;
} MirExit;

typedef struct {
    size_t envSite;
    const char *fieldName, *binding;
    MirSet sources;
    enum { MIR_CAPTURE_COPY, MIR_CAPTURE_REF, MIR_CAPTURE_MUT,
           MIR_CAPTURE_TAKE, MIR_CAPTURE_CLONE } mode;
    bool mutableSnapshot;
} MirCapture;

typedef struct {
    size_t parameter, parent; /* root formal and immediate input site */
    const char *field;
    MirTypeId object; /* type reached through this leaf */
} MirProjection;

/* Exit contents and lifetime obligations are different relations.
 * Sets here use formal sites (including field paths) and a fresh symbol for
 * objects exported by this invocation. No concrete local ids escape. */
typedef struct {
    MirSet owners;               /* rows with a nonempty exit or a definite kill */
    MirSet replaced;             /* every normal return overwrites these owners */
    MirSet *values;              /* exit sources indexed by owner */
} MirFieldEffect;

typedef struct {
    const char *limit; /* non-NULL means no usable summary */
    MirSetPool *pool;
    MirEffects effects;
    /* Field sites are local to the body, just like allocation sites.
     * Only (formal, member) pairs may be instantiated by callers. */
    const MirProjection *projections; /* indexed by site when projectionSites contains it */
    MirSet projectionSites, resultProjections;
    MirSet writeProjections; /* includes writable aliases exported from a closure */
    MirSet repeatedReads; /* field projections read at one or more hops */
    const MirFieldEffect *updates; /* indexed by fieldNames */
    const MirSet *writes; /* local owner -> all values ever stored */
    MirSet historyOwners;
    const MirSet *history; /* all writes, including ones overwritten before exit */
    MirSet params;
    MirSet program; /* addresses or borrowed contents of static objects, including call proxies */
    MirSet reusable; /* explicit allocation uids in this body */
    const MirSite *sites;
    const char *const *fieldNames;
    size_t siteCount, width, exitCount;
    const MirExit *exits;
    size_t captureCount;
    const MirCapture *captureEntries; /* construction-time, including nonescaping values */
} MirFacts;

/* Value sources are local site bits, never the summary's fresh bit.
 * Missing entries mean unreachable instructions or an analysis limit. */
typedef struct {
    MirBodyId bodyId;
    MirSet sources;
    bool reached, opaque, exact;
    unsigned gaps; /* at this instruction, including imported call effects */
    const MirSet *fieldArguments; /* call only, indexed by used callee field site */
    size_t bindingScope; /* destination of a local store, otherwise SIZE_MAX */
} MirProvenance;

typedef struct {
    size_t useScope;  /* common ancestor of observed uses, SIZE_MAX if none */
    bool viaResult;
    MirSet viaParams; /* parameter roots that can retain this site */
} MirRegion;

typedef struct {
    MirSet viaResult;
    const MirSet *viaParams; /* indexed by site */
} MirRegionExit;

typedef struct {
    const MirFacts *facts;
    const MirRegion *sites;
    const MirRegionExit *exits; /* same order as facts->exits */
} MirRegions;

/* Constraints use caller-local site ids. Formal roots
 * are a set because unrelated arguments need not share a lexical ancestor. */
typedef enum {
    MIR_DOMAIN_UNKNOWN, MIR_DOMAIN_LOCAL, MIR_DOMAIN_CALLER,
    MIR_DOMAIN_PARAM, MIR_DOMAIN_MULTIPLE
} MirDomainKind;

typedef struct {
    MirDomainKind kind;
    size_t index; /* scope or formal index */
} MirDomain;

typedef struct {
    MirDomain candidate;
    size_t lexical, binding; /* required ancestor and direct local-store bound */
    MirSet holders, roots; /* direct retaining sites and transitive formal roots */
    bool result, fresh, inferred, storedFresh, reuse, payload, aggregateResult;
    MirCallSiteId callId; /* when storedFresh */
    const char *homeReason; /* evidence or rejection for a wider call */
    unsigned gaps; /* missing evidence for this site's lifetime only */
    size_t selected; /* actual allocation target, SIZE_MAX if missing */
} MirRequirement;

typedef struct {
    const MirRegions *regions;
    const MirRequirement *sites;
    unsigned gaps; /* whole body, including effects unrelated to placement */
    unsigned globalGaps; /* cannot isolate the affected sites */
} MirConstraints;

/* Inferred demands only. No grant or optimization follows from these bits. */
typedef enum {
    MIR_CAP_READ = 1, MIR_CAP_WRITE = 2, MIR_CAP_ALLOC = 4, MIR_CAP_RETAIN = 8
} MirCapability;

typedef struct {
    size_t scopeCount, paramCount;
    const unsigned *scopes; /* S0 is the supplied home */
    const unsigned *params; /* symbolic regions, indexed by formal position */
    unsigned unresolved;
    const bool *abiScopes; /* Arena operands retained for the Native ABI */
    MirSet ownerHomes; /* formal positions with independent allocation demand */
    bool missingHome; /* required ABI operand has no placement */
    bool partial;
    unsigned reasons, provenAbsent;
} MirCapabilities;

typedef struct {
    size_t scopeCount, paramCount;
    const unsigned *scopes, *params;
} MirGrants;

typedef enum {
    MIR_DEMANDS_COVERED, MIR_MISSING_SCOPE, MIR_MISSING_PARAM, MIR_INCOMPLETE
} MirCoverage;

typedef struct {
    MirCoverage status;
    size_t index;
    unsigned missing;
} MirCapabilityCheck;

typedef enum {
    PATH_EDGE, PATH_TRUNCATED, PATH_UNKNOWN, PATH_EXIT, PATH_RETURN, PATH_LIMIT
} MirEventKind;

typedef struct {
    MirEventKind kind;
    size_t blockId;
    int line;
    const char *detail;
} MirEvent;

typedef struct {
    size_t count;
    const MirEvent *events;
} MirPaths;

/** @brief Possible answers to each block's cleanup test. */
enum { MIR_INACTIVE = 1, MIR_LIVE = 2, MIR_MAYBE_LIVE = 3 };
/** @brief Resolved local owners requiring a runtime activity bit. */
typedef struct {
    const char *blocked;
    size_t count;
    const char *const *names;
    const uint8_t *tests; /* indexed by block, null without owners */
    const MirInst *failure;
    const MirInst *moved; /* possible source of an inactive read */
    const MirInst *borrow; /* address use not proven to end before a move */
    const MirInst *reservation; /* declaration or allocation requiring initialization */
    size_t reserved; /* local slots and fresh single objects with required writes */
} MirActivity;

typedef enum { MIR_STORAGE_OMIT, MIR_STORAGE_CALLER, MIR_STORAGE_LOCAL } MirStorageKind;

/* A concrete scope or a forwarded owner-specific Native Arena slot.
 * ownerSlot is one-based. Zero selects scope, including a general S0. */
typedef struct { size_t scope, ownerSlot; } MirArenaArg;
typedef struct { size_t count; const MirArenaArg *args; } MirArenaOperands;

/* A concrete lifetime failure is distinct from an incomplete storage proof.
 * Site ids and the source line belong to the checked activation. */
typedef struct {
    const char *reason;
    int line;
    size_t uid;
    enum { BORROW_RETURN, BORROW_BINDING, BORROW_STATIC, BORROW_RETAIN } kind;
    size_t source, holder; /* SIZE_MAX when there is no retaining object */
    const char *callee;
    size_t argument; /* one-based, zero for a non-call witness */
} MirBorrow;

/* Only usable when blocked == NULL. A target names the physical arena
 * supplied to an allocation or a call. SIZE_MAX means no arena operand. */
typedef struct {
    const char *blocked;
    size_t scopeCount;
    const MirStorageKind *scopes;
    const size_t *targets; /* first logical target, indexed by instruction uid */
    const MirArenaOperands *operands; /* ordered physical operands by uid */
} MirStorage;

/** @brief Check for forwarded storage whose GC cursor can outlive this activation. */
static inline bool mirGcBorrowed(const MirStorage *storage, const MirInst *site) {
    MirArenaOperands row = storage->operands[site->uid];
    for (size_t i = 0; i < row.count; ++i) {
        MirArenaArg arg = row.args[i];
        if (arg.ownerSlot || !arg.scope || storage->scopes[arg.scope] != MIR_STORAGE_LOCAL)
            return true;
    }
    return false;
}

enum { MIR_GC_EAGER_WIDTH = 64 };

/* A zero extent selects a field. Array steps carry a fixed extent.
 * A view path ends at the allocation base, never the interior data pointer. */
typedef struct { size_t length, *fields, *extents, repeat; bool view, option; } MirTracePath;
typedef struct {
    bool visited, valid;
    size_t count, width; /* distinct paths and total reference occurrences */
    MirTracePath *paths;
} MirTraceLayout;

/* A type may be inline, a pool slot, a repeated element, or both heap forms.
 * The encoding only affects heap traversal, never root or barrier paths. */
typedef enum { MIR_MAP_EMPTY, MIR_MAP_OFFSETS, MIR_MAP_SEGMENTED, MIR_MAP_RUN, MIR_MAP_INDEXED } MirMapEncoding;
typedef struct {
    size_t pool; /* one-based reference pool, zero for inline or view-only elements */
    bool single, repeated; /* new T versus new T[n] or alloc<T>(n) */
    bool multiple; /* more than one new T site feeds this pool */
    MirMapEncoding encoding;
} MirHeapMap;

/* PENDING is internal to selection. It must be discharged by verified
 * per-site routes or diagnosed before emission. EVENT and SWEEP share slabs. */
typedef enum { MIR_GC_NONE, MIR_GC_IDLE, MIR_GC_PENDING, MIR_GC_SWEEP, MIR_GC_EVENT,
               MIR_GC_JOINT, MIR_GC_OWNED } MirGcTier;
typedef enum {
    MIR_ROUTE_NONE, MIR_ROUTE_SCOPE, MIR_ROUTE_REUSE, MIR_ROUTE_WEAK,
    MIR_ROUTE_CLEANUP, MIR_ROUTE_SYNC, MIR_ROUTE_TRACE, MIR_ROUTE_ANCHORED, MIR_ROUTE_COUNT
} MirGcRoute;
typedef enum { MIR_GC_SKIP, MIR_GC_NEW, MIR_GC_SAVE, MIR_GC_BARRIER, MIR_GC_ARRAY, MIR_GC_COPY } MirGcOp;
/* Positions in root sets follow parameter then declaration order within a
 * body. A missing point means retain the original, conservative protocol.
 * Edge facts are must facts over all contexts of this particular store. */
enum {
    MIR_EDGE_EMPTY = 1, MIR_EDGE_NULL = 2, MIR_EDGE_BLACK = 4,
    MIR_EDGE_LOCAL = 8, MIR_EDGE_SELF = 16, MIR_EDGE_FIRST = 32
};
typedef struct {
    MirSet pinned, live, dead, empty, covered;
    size_t contexts;
    uint16_t edge; /* MIR_EDGE_* flags */
    uint16_t localBound; /* isolated lexical issues per home, zero if unproven */
    bool roots, preservesFields, preservesRound;
} MirGcPoint;

/* Remaining work for a shared T2 store. Cross-region maintenance is
 * bundled with both shades in the generic runtime operation. */
typedef enum { MIR_SHADE_FULL, MIR_SHADE_OLD, MIR_SHADE_NEW, MIR_SHADE_NONE } MirShade;
/** @brief Keep both shades unless local edge evidence rules out specific barrier work. */
static inline MirShade mirSharedBarrier(const MirGcPoint *p) {
    if (!p || !(p->edge & MIR_EDGE_LOCAL)) return MIR_SHADE_FULL;
    bool old = !(p->edge & MIR_EDGE_EMPTY);
    bool next = !(p->edge & (MIR_EDGE_NULL | MIR_EDGE_BLACK));
    if (old) return next ? MIR_SHADE_FULL : MIR_SHADE_OLD;
    return next ? MIR_SHADE_NEW : MIR_SHADE_NONE;
}

typedef struct {
    const char *initial, *gap;
    size_t writes;
} MirGcGlobal;

/* A nursery has one policy, including calls on mutually exclusive paths.
 * A shared group records the first reason and its source for --dump-mir-host. */
typedef struct {
    const char *reason;
    size_t uid, argument;
} MirJointGroup;

typedef struct {
    MirGcTier tier;
    const struct GcPlan *plan; /* verified against production boundaries, scoped to this revision */
    const char *planError, *closedGap;
    const bool *jointTypes; /* concrete layouts with possible references */
    const MirSet *jointPins; /* bindings needing roots beyond ordinary liveness */
    const MirJointGroup *const *jointGroups; /* [body][scope], for concrete nurseries */
    bool jointShared, jointPrivate, jointResults; /* instantiate only the protocols in use */
    const bool *jointPoll; /* call can reach a tracing allocation */
    const bool *jointSlots; /* ordinary reference-bearing elements in external typed views */
    const MirGcRoute *routes; /* by instruction uid for the general protocol */
    size_t routeCounts[MIR_ROUTE_COUNT];
    const char *reason;
    MirTypeId node;
    size_t sites, calls, barriers, pools, repeats, copies;
    bool arrays;
    bool wide, fixed, indexed; /* shared runtime descriptor extensions */
    bool views; /* interior data pointers carry a separate allocation base */
    uint16_t localCells; /* unit-wide total charged to isolated lexical graphs */
    bool *retainRoots; /* indexed by body, only when a wide local may outlive a poll */
    size_t lazyRoots; /* maximum direct wide declarations in any eligible body */
    bool multi; /* distinct native Arena instances may coexist */
    bool countedExit; /* sole alloc<T>(n) stays lexical with its original T2 size guards */
    bool entryArrays; /* one straight-line group of live numeric arrays in main.S1 */
    size_t *lastUse; /* final consuming instruction index in the defining block */
    MirHeapMap *heapMaps;
    MirTraceLayout *layouts; /* by type id, scoped to this unit */
    MirGcGlobal *globals; /* static root exclusions, indexed by global id */
    const bool *scalarSums; /* enum payloads with no managed edges or resource obligations */
    unsigned char *staticKinds; /* memoized inline shapes used by static slots */
    const MirInst **owners; /* containing slot for a store or borrowed slice */
    MirGcOp *ops; /* by uid when a collector is selected */
    const MirCallSite *spareCall; /* sole synchronous helper borrowing the entry's Arena cache */
    unsigned char *privateSlots; /* by uid: 1 activation, 2 suspended frame */
    MirTypeId externalOption; /* tag 1 carries the sole managed reference */
    MirGcPoint *points;
    const char *eventGap;
    size_t eventBound; /* conservative bound on holders in the event tier */
} MirReclamation;

/** @brief Roots of the general collector at a verified program point. */
MirSet mirJointRoots(const MirReclamation *gc, MirBodyId body, size_t uid);


/* Access can end while the allocation remains live. Sets are local sites. */
/* External storage is always stamped. A raw projection, however, carries
 * no witness and must not survive the end of its reservation. */
typedef struct { MirSet strict, checked, retired, embedded; } MirInvalidation;
typedef struct {
    MirInvalidation effects;
    const char *blocked;
    const MirInst *failure;
    const MirInst *operand, *invalidator; /* failure witnesses, never analysis inputs */
    size_t receiverField; /* receiver member or SIZE_MAX */
    size_t guards;
    const bool *inlineStorage; /* types containing a checked inline field, or NULL */
    const bool *required; /* array element types with checked non-null fields */
    bool external; /* owned storage with independently expiring access */
    const bool *epoch; /* dynamic backings needing a token, indexed by allocation uid */
    const bool *guard; /* potential stale operands, indexed by consuming uid */
    const bool *tracked; /* descriptor ABI by element type */
    size_t formalCount;
    const MirSet *aliases; /* actual argument witnesses, indexed by formal path */
} MirValidity;

/* Source sets live in caller site space, including symbolic parameters.
 * home substitutes the callee's S0. SIZE_MAX means no recorded placement. */
typedef struct {
    MirBodyId caller, targetBody;
    size_t home, argumentCount;
    size_t firstSite, siteCount; /* contiguous call proxies in the caller */
    size_t sourceCount; /* arguments followed by used field mappings in callee site order */
    const MirSet *arguments;
    MirSet result;
} MirCallRegions;

/* Logical ABI slots before target-specific register/stack classification.
 * SIZE_MAX denotes an absent hidden argument. */
typedef struct {
    MirAbi abi;
    size_t home, firstParam, paramCount;
    MirSet reuse; /* escaping reusable cells supplied by the call site */
    MirSet ownerHomes; /* sorted owner arguments after the optional general home */
    const bool *indirectRead; /* indexed by declared parameter, NULL for direct slots */
    const char *blocked;
} MirAbiLayout;

/** @brief Test the shared ABI decision for an indirect read-only parameter slot. */
static inline bool mirAbiIndirect(const MirAbiLayout *layout, size_t index) {
    return layout && index < layout->paramCount && layout->indirectRead && layout->indirectRead[index];
}

/* Potential fatal effects are independent of existence of a normal result. */
enum {
    MIR_TRAP_EXPLICIT = 1, MIR_TRAP_BOUNDS = 2, MIR_TRAP_ARITHMETIC = 4,
    MIR_TRAP_ACCESS = 8, MIR_TRAP_ALLOCATION = 16, MIR_TRAP_CONTRACT = 32,
    MIR_TRAP_UNKNOWN = 64
};
/* A trap class describes a function effect. Each proof below discharges
 * just one guard at a particular instruction. Division and remainder
 * require independent proofs about zero and the signed overflow pair. */
typedef unsigned char MirCheckProof;
enum {
    MIR_PROVEN_BOUNDS = 1u << 0,
    MIR_PROVEN_PAYLOAD = 1u << 1,
    MIR_PROVEN_BASE_VALID = 1u << 2,
    MIR_PROVEN_CAST = 1u << 3,
    MIR_PROVEN_SHIFT = 1u << 4,
    MIR_PROVEN_NONZERO = 1u << 5,
    MIR_PROVEN_DIV_FITS = 1u << 6,
    MIR_PROVEN_DIVISION = MIR_PROVEN_NONZERO | MIR_PROVEN_DIV_FITS
};
typedef struct {
    bool reached;
    const MirInst *stop; /* first call with no continuation, if any */
} MirBlockControl;
typedef struct {
    unsigned mayTrap; /* union of reachable reasons, including direct callees */
    bool neverReturns;
    bool scalarOutput, floatOutput;
    unsigned outputMask; /* reachable MirOutput bits in this body, excluding callees */
    const MirBlockControl *blocks;
    const MirCheckProof *proven; /* per uid: only the indicated checks, never the whole instruction */
    int normalLine; /* one witness when a normal exit exists */
} MirControl;

enum { MIR_GLOBAL_READ = 1, MIR_GLOBAL_WRITE = 2 };
typedef struct {
    const unsigned char *access; /* indexed by MirGlobalId, includes transitive callees */
    bool threadUnsafe; /* declared thread effects or unsigned foreign operation */
    bool mutableAccess; /* reads or writes program state */
    bool unknown; /* unmodelled calls/operations may touch additional slots */
} MirGlobalEffects;

/* Borrowed results expire on mirChanged. Origins must follow the same ids. */
typedef struct MirAnalyses MirAnalyses;

/** @brief Enable procedure-local results for one verified, production Forge revision. */
void mirReuseBegin(MirAnalyses *a, const char *prior, size_t len);
/** @brief Freeze the results requested by this product and report actual reuse counts. */
Buf *mirReuseFinish(MirAnalyses *a, Buf *stats);

/* Availability at the type level never proves the legality of a particular use. */
typedef enum {
    MIR_PROTOCOL_UNRESOLVED, MIR_PROTOCOL_UNAVAILABLE, MIR_PROTOCOL_TRIVIAL,
    MIR_PROTOCOL_DERIVED, MIR_PROTOCOL_DECLARED
} MirProtocolSource;

typedef struct {
    MirValueObligations obligations;
    MirProtocolSource empty, take, swap, clone, copy, release;
    MirCode emptyOp; /* MIR_GAP unless a typed empty value can be emitted */
    bool localSwapOnly; /* both operands must be direct, same-scope local bindings */
} MirValueCapabilities;

/** @brief Classify a complete type during lowering, before module caches are stable. */
MirValueCapabilities mirClassifyValue(MirModule *m, MirTypeId id);
/** @brief Query one concrete type without scanning imported method sets. */
const MirValueCapabilities *mirValueCapabilities(MirAnalyses *a, MirTypeId id);

/* A use is identified within its body by (block, instruction, operand).
 * SIZE_MAX denotes a return terminator. Modes describe delivery, not ABI layout. */
typedef enum {
    MIR_DELIVER_RESULT, MIR_DELIVER_COPY, MIR_DELIVER_BORROW, MIR_DELIVER_LOCAL,
    MIR_DELIVER_READ, MIR_DELIVER_CONSTRUCT, MIR_DELIVER_EXTERNAL, MIR_DELIVER_UNKNOWN,
    MIR_DELIVER_TAKE, MIR_DELIVER_SWAP, MIR_DELIVER_CLONE, MIR_DELIVER_INPUT
} MirDelivery;
typedef enum { MIR_OLD_NONE, MIR_OLD_TRIVIAL, MIR_OLD_DROP, MIR_OLD_EXCHANGE } MirOldValue;
typedef struct {
    size_t block, instruction, operand, source;
    int line;
    MirTypeId from, to;
    MirUseKind kind;
    MirSourceForm form;
    MirDelivery mode;
    MirOldValue old;
    const char *gap;
} MirTransfer;
typedef struct {
    size_t count;
    const MirTransfer *items;
    const MirTransfer *blocked;
} MirTransfers;

typedef enum {
    MIR_PASS_VALUE, MIR_PASS_READ, MIR_PASS_REF, MIR_PASS_MUT, MIR_PASS_UNSUPPORTED, MIR_PASS_TAKE
} MirParamMode;

enum {
    MIR_ACCESS_READ = 1, MIR_ACCESS_WRITE = 2, MIR_ACCESS_RETAIN = 4, MIR_ACCESS_CONSUME = 8
};

typedef struct {
    MirParamMode mode;
    unsigned observed, reasons;
    bool readProven;
} MirParamContract;

/** @brief A bound on one actual. Unknown dimensions remain explicit. */
typedef struct {
    MirTypeId formal, actual;
    MirParamContract passing;
    bool returned, invalidated, checked;
    MirSet retainedBy; /* visible through these formals at a normal exit */
    MirSet storedIn, contentsIn; /* historical writes of the operand or a projected leaf */
} MirCallArgument;

typedef enum {
    MIR_TARGET_MISSING, MIR_TARGET_NATIVE, MIR_TARGET_FOREIGN, MIR_TARGET_PRIMITIVE,
    MIR_TARGET_OUTPUT, MIR_TARGET_POINTER, MIR_TARGET_VIRTUAL
} MirTarget;

/** @brief A read-only view of one call after specialization. The storage
 * argument layout is independent of observable allocation and retention. */
typedef struct {
    const MirCallSite *site;
    const MirDecl *declaration;
    const MirInstance *instance;
    const MirFacts *body;
    const MirGlobalEffects *globals;
    const MirCapabilities *capabilities;
    const MirControl *control;
    const MirCallArgument *args;
    size_t count;
    MirTarget target;
    MirTypeId result;
    unsigned operations, external, gaps;
    bool escapesAllocation;
} MirCallContract;

/** @brief Retrieve the contract for this exact call in the current module revision. */
const MirCallContract *mirCallContract(MirAnalyses *a, const MirInst *i);

/** @brief Query a declared parameter of a specialized body, excluding captures. */
const MirParamContract *mirParamContract(MirAnalyses *a, MirBodyId id, size_t index);

/** @brief Query transfers for one specialized body at the current MIR revision. */
const MirTransfers *mirTransfers(MirAnalyses *a, MirBodyId id);
/** @brief Stable diagnostic name for a transfer destination. */
const char *mirUseName(MirUseKind kind);
typedef struct {
    size_t cost, sites, loopSites;
    bool recursive, hasLoop, preferInline, keepSeparate, multipleLoopTargets;
} MirInlineAdvice;
/** @brief Closed-unit reclaim decision and root obligations for this revision. */
const MirReclamation *mirReclamation(MirAnalyses *a);
/** @brief Inlining estimates for the current revision, indexed by concrete body. */
const MirInlineAdvice *mirInlineAdvice(MirAnalyses *a, MirBodyId id);

/** @brief Create a module-owned cache for the current MIR revision and its source origins. */
MirAnalyses *mirAnalyses(MirModule *unit, MirOrigins *origins);
/** @brief Query actual argument sites and the selected call home, or NULL for an unmapped call. */
const MirCallRegions *mirCallRegions(MirAnalyses *a, MirCallSiteId id);
/** @brief Query a declaration's physical ABI slots, including any reason that blocks emission. */
const MirAbiLayout *mirAbiLayout(MirAnalyses *a, MirDeclId id);

/** @brief Verify that C callers can supply all operands of an exported body. */
const char *mirExportError(MirAnalyses *a, const MirBody *fn);
/** @brief Query static effects independently of formal and allocation sites. */
const MirGlobalEffects *mirGlobalEffects(MirAnalyses *a, MirBodyId id);
/** @brief One reachable return with an outstanding continuation. The caller
 * chooses the successor on re-entry. There is no dependency on an executor
 * or task. Only reachable points are materialized. */
typedef struct {
    const MirBlock *from, *resume, *close;
    MirSet onResume, onClose, live;
} MirContinuation;

/** @brief Frame membership uses binding ordinals, with parameters first.
 * Both normal resumption and closing can keep a binding live. */
typedef struct {
    size_t count;
    const MirField *bindings;
    MirSet saved, addressed;
    size_t pointCount;
    const MirContinuation *points;
} MirSuspension;
typedef struct {
    size_t uid;
    MirRegionId group;
    MirSet borrowed, exclusive; /* backing sites by access permission */
    MirSet joins; /* instruction uids proven to await this ticket */
    MirSet shared, transferred; /* argument positions */
} MirLaunch;

/* Synchronous calls already have MirCallSite edges. This overlay records
 * the activation and ordering boundaries that do not follow a normal call. */
typedef enum {
    MIR_PROCESS_CREATE, MIR_PROCESS_RESUME, MIR_PROCESS_SUSPEND, MIR_PROCESS_REGISTER,
    MIR_PROCESS_SPAWN, MIR_PROCESS_PARTITION, MIR_PROCESS_WAIT, MIR_PROCESS_JOIN,
    MIR_PROCESS_CANCEL, MIR_PROCESS_PUBLISH, MIR_PROCESS_READ, MIR_PROCESS_HOLD
} MirProcessKind;

typedef struct {
    MirProcessKind kind;
    const MirBlock *block;
    const MirInst *instruction; /* NULL at a suspension terminator */
    const MirInst *origin; /* unique registration for a wait, if proven */
    MirRegionId group;
} MirProcessEdge;

typedef struct {
    MirSet on[2]; /* formal leaf slots completed on this bool or two-variant outcome */
} MirCompletionOutcomes;

typedef struct {
    const char *blocked;
    const char *conflict; /* source explanation without MIR coordinates */
    const MirInst *failure, *loanOrigin; /* source instructions, only for rejected bodies */
    const MirCompletionOutcomes *outcomes;
    MirSet completed; /* formal leaf slots (parameter + leaf * arity) completed on every normal return */
    const MirProcessEdge *edges;
    size_t edgeCount;
    const MirLaunch *launches;
    size_t count;
} MirExecution;

/** @brief Check execution-domain transfers and writes that may race the worker. */
const MirExecution *mirExecution(MirAnalyses *a, MirBodyId id);

/** @brief Ordinary procedures have no suspension table. */
const MirSuspension *mirSuspension(MirAnalyses *a, MirBodyId id);
/** @brief Can every close continuation run without any expired argument owner? */
bool mirLocalClose(MirModule *m, MirBody *fn, const MirStorage *storage);

/* A sparse view of the verified MIR. Keep the graph, instruction ids and
 * places unchanged for the ownership, check, GC and replay queries. */
typedef struct {
    enum {
        MIR_SSA_KEEP, MIR_SSA_ERASE_STORE, MIR_SSA_FORWARD, MIR_SSA_COPY,
        MIR_SSA_ARGUMENT, MIR_SSA_PARAMETER
    } action;
    MirInst *value; /* dominating value (FORWARD/COPY) or receiving LOAD (ARGUMENT) */
} MirScalarStep;

/** @brief Plan a synchronous body. Rows use block-local instruction numbers.
 * A NULL table or row means keep all operations. */
MirScalarStep **mirScalarSSA(Arena *arena, MirModule *m, MirBody *fn);

/** @brief Only consumers with explicit support may bypass a forwarding load. */
bool mirScalarConsumer(const MirInst *i);

/** @brief Query normal exits, reachable trap reasons and per-instruction check proofs. */
const MirControl *mirControl(MirAnalyses *a, MirBodyId id);
/** @brief Check explicit end, whole-place reinitialization and scope exits. */
const MirActivity *mirActivity(MirAnalyses *a, MirBodyId id);
/** @brief Format the first concrete borrow violation in body order, or return NULL. */
const char *mirBorrowError(MirAnalyses *a);

/* Body identifies the source file. Use SIZE_MAX when no instruction owns the error. */
typedef struct {
    MirBodyId body;
    size_t uid;
    Diag diag;
    const MirBoundary *boundary; /* resolve the C declaration only when reporting a failure */
} MirDiagnostic;
/** @brief Return the first blocking MIR diagnostic, with a null message on success. */
MirDiagnostic mirValidateProgram(MirAnalyses *a);
/** @brief Validate an already verified check-only module, without constructing emission facts. */
MirDiagnostic mirValidateCheck(MirAnalyses *a);
/** @brief Validate special function protocols and distinguish concrete failures from missing proofs. */
const char *mirCheckProtocols(MirAnalyses *a, Vec *warnings, const char **incomplete,
                              MirBodyId *failedBody);
/** @brief Query lifetime violations for a solved body. Missing constraints yield NULL. */
const MirBorrow *mirBorrow(MirAnalyses *a, MirBodyId id);
/** @brief Query allocation placement and any blocking decision for one body. */
const MirStorage *mirStorage(MirAnalyses *a, MirBodyId bodyId);
/** @brief Query access obligations separately from storage lifetime. */
const MirValidity *mirValidity(MirAnalyses *a, MirBodyId id);
/** @brief Query heap and effect summaries. Check the limit flag before consuming site details. */
const MirFacts *mirFacts(MirAnalyses *a, MirBodyId bodyId);
/** @brief Query bounded retention traces for explaining a body to the user. */
const MirPaths *mirPaths(MirAnalyses *a, MirBodyId bodyId);
/** @brief Query a reached instruction by module-wide uid, or return NULL. */
const MirProvenance *mirProvenance(MirAnalyses *a, size_t uid);
/** @brief Query lifetime requirements and Arena choices for a body with known regions. */
const MirConstraints *mirConstraints(MirAnalyses *a, MirBodyId bodyId);
/** @brief Query per-exit reachability, or NULL when flow exceeded its budget. */
const MirRegions *mirRegions(MirAnalyses *a, MirBodyId bodyId);
/** @brief Query propagated permission demands, including any unresolved requirements. */
const MirCapabilities *mirCapabilities(MirAnalyses *a, MirBodyId bodyId);
/** @brief Classify evidence for one operation in a body's effect summary. */
MirEvidence mirEffectEvidence(const MirFacts *facts, MirCapability op);
/** @brief Classify membership of a body-local site in a reached value's possible sources. */
MirEvidence mirSourceEvidence(MirAnalyses *a, size_t uid, size_t site);
/** @brief Query evidence for a single capability at a lexical scope. */
MirEvidence mirScopeEvidence(const MirCapabilities *caps, size_t scope, MirCapability op);
/** @brief Query evidence for a single capability on a formal parameter. */
MirEvidence mirParamEvidence(const MirCapabilities *caps, size_t param, MirCapability op);
/** @brief Check known scope and parameter demands against explicitly granted permissions. */
MirCapabilityCheck mirCheckCapabilities(const MirCapabilities *needs, MirGrants grants);
/** @brief Test whether outer is a valid ancestor of inner, including the same scope. */
bool mirOutlives(MirBody *fn, size_t outer, size_t inner);
#endif
