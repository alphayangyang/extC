#ifndef EXTC_MIR_H
#define EXTC_MIR_H
#include "base.h"
#include "provider.h"
#include "primitive.h"
#include "key_set.h"

/* Type ids are module-local. Zero is reserved for missing or unsupported
 * types. Nominal types use their resolved name, never an AST address. */
typedef size_t MirTypeId;
/* Declared obligations of a concrete value type. Never follow a reference into its target. */
enum { MIR_VALUE_CLONE = 1, MIR_VALUE_EXCLUSIVE = 2, MIR_VALUE_DROP = 4,
       MIR_VALUE_COPY = 8, MIR_VALUE_RELEASE = 16, MIR_VALUE_EMPTY = 32,
       MIR_VALUE_TAKE = 64, MIR_VALUE_SWAP = 128, MIR_VALUE_DEFER = 256,
       MIR_VALUE_RESOURCE = MIR_VALUE_CLONE | MIR_VALUE_EXCLUSIVE | MIR_VALUE_DROP |
                            MIR_VALUE_COPY | MIR_VALUE_RELEASE };
typedef struct {
    unsigned short declared; /* from the nominal definition only */
    unsigned short effective; /* includes by-value fields and elements */
} MirValueObligations;
typedef size_t MirBodyId;
typedef size_t MirDeclId;
typedef size_t MirRegionId;
typedef size_t MirCallSiteId;

enum { MIR_CALLER_REGION = 0, MIR_ROOT_REGION = 1 };

/* A structured execution group is a property of one lexical Arena. */
typedef enum { MIR_GROUP_NONE, MIR_GROUP_DOMAIN, MIR_GROUP_NURSERY } MirGroupKind;
typedef struct {
    MirRegionId scope;
    MirGroupKind kind;
} MirGroup;

typedef enum { MIR_ABI_UNKNOWN, MIR_ABI_NATIVE, MIR_ABI_C } MirAbi;
/* Source requirement. Inferred preferences live in MirInlineAdvice. */
typedef enum { MIR_INLINE_DEFAULT, MIR_INLINE_ALWAYS, MIR_INLINE_NEVER } MirInlinePolicy;
typedef enum { MIR_DECL_FUNCTION, MIR_DECL_EXTERN, MIR_DECL_BUILTIN } MirDeclKind;
typedef enum {
    MIR_CALL_UNRESOLVED, MIR_CALL_DIRECT, MIR_CALL_INDIRECT, MIR_CALL_VIRTUAL, MIR_CALL_INTRINSIC
} MirCallKind;

/* Resolved synchronous, non-retaining calls. No target symbol lookup in consumers. */
typedef enum {
    MIR_IO_NONE, MIR_IO_PRINT, MIR_IO_BYTES, MIR_IO_FLUSH,
    MIR_IO_FLUSH_ALL, MIR_IO_TRAP_PREFIX, MIR_IO_DIAGNOSTIC
} MirOutput;

/** @brief An erased generic argument has a declared type and a constant. */
typedef struct {
    int64_t number;
    bool present;
    bool bytes; /* u8 sequence, number stores length. Identity is in the specialized symbol. */
} MirValueArgument;

/* Each specialized signature D indexes one instance. The first D for
 * a template identifies its family, independent of the display name. */
typedef struct {
    MirDeclId family;
    MirTypeId receiver;
    Vec arguments; /* MirTypeId, type arguments or the type of an erased value */
    MirValueArgument *values; /* optional parallel array, allocated only for value parameters */
} MirInstance;

/** @brief Explicit evidence signed at a C boundary. Missing masks do not
 * amount to a promise that an argument is never retained. */
typedef struct {
    const char *library, *body, *symbol;
    const char *const *parameters; /* inline C uses the checked source names */
    const char *sourceFile;
    int line;
    bool exported, specified, freshResult, ownedResult, ends, noTrap;
    bool machineLeaf; /* reviewed compiler-only body in std::machine */
    bool untrackedInput; /* host call may observe inputs outside the build manifest */
    unsigned thread;
    uint64_t addresses, contents;
} MirBoundary;

/* The zero tag is an uninitialized handle. Each other tag identifies one
 * concrete payload type. Dynamic calls go through ordinary checked bodies. */
typedef struct {
    MirTypeId receiver;
    size_t count;
    const MirDeclId *targets; /* indexed by tag, SIZE_MAX traps */
    bool writable; /* permitted receiver access */
} MirDispatch;

typedef struct {
    MirDeclId id;
    MirBodyId bodyId; /* SIZE_MAX if no implementation in this module */
    const char *name;
    const char *command, *description, *commandModule; /* optional program entry */
    MirDeclKind kind;
    MirInlinePolicy inlinePolicy;
    const MirBoundary *boundary;
    const MirDispatch *dispatch;
    MirOutput output; /* declared output operation for a library call */
    Primitive primitive; /* selected operation, independent of diagnostic spelling */
    MirAbi abi;
    bool resourceHook, readHook, releaseHook, conversionHook, pure, noalloc;
    bool threadUnsafe; /* declared thread effects */
    bool unchecked; /* @unchecked body: omit implicit guards and permit raw views */
    bool closure; /* first parameter borrows the environment record */
    bool addressed, emptyEnvironment; /* concrete C code pointer targets */
    bool completeRelease; /* generated cleanup includes active members */
    const char *invalidatedField; /* declared receiver field, independent of method name */
    bool validateAccess;
    unsigned requiredWrites; /* protocol mutating parameters */
    MirTypeId returnType;
    MirTypeId yieldType; /* nonzero on a constructor for a resumable frame */
    MirTypeId resumes; /* a step procedure receives this handle's activation */
    bool closeUnstarted; /* enter the step's input cleanup even before the first resume */
    bool checkedHandle; /* stale access traps rather than reading the final local result */
    Vec parameterTypes; /* MirTypeId, includes the receiver for methods */
    const char **incomingBindings; /* optional parallel list of incoming resource bindings */
} MirDecl;

typedef enum { MIR_SERIAL, MIR_SPLIT, MIR_ROWS } MirPartition;

typedef struct {
    MirOutput output;
    size_t uid;
    MirBodyId caller;
    MirDeclId declId; /* SIZE_MAX if no declaration */
    MirCallKind kind;
    MirAbi abi;
    const MirBoundary *slot; /* explicit effects on a selected function field */
    MirTypeId signature; /* function type for an indirect call, if known */
    bool boxedFrame; /* operation delivers a handle to the concrete frame */
    bool implicitCopy;
    bool nonRetainingLeaves; /* all known callback targets cannot publish references */
    MirRegionId group; /* invoke within this execution group, joined at quiescence */
    MirRegionId deferScope; /* nonzero for a snapshot released at lexical exit */
    MirPartition partition; /* scheduled native call with inputs threads, lo, hi, captures */
} MirCallSite;
typedef enum {
    MT_UNKNOWN, MT_VOID, MT_BUILTIN, MT_RECORD, MT_ENUM, MT_REF, MT_ARRAY,
    MT_FUNCTION, MT_DYNAMIC, MT_ANY, MT_PARAM, MT_BYTES, MT_VIEW, MT_COROUTINE, MT_NEVER
} MirTypeKind;
typedef struct {
    MirTypeKind kind;
    bool writable, nullable, fixedLayout, hiddenRepresentation;
    const char *name;
    unsigned char unaryOps; /* permitted scalar prefix operations after intersecting parents */
    KeySet allowed; /* constrained scalar domain; NULL for unconstrained types */
    MirTypeId scalarParent; /* immediate checked conversion boundary */
    const char *nominal; /* independent identity for a scalar with a native representation */
    MirTypeId element; /* referent, array element, or function result */
    int64_t length;
    size_t argCount;
    const MirTypeId *argIds; /* generic arguments, function parameters or enum array domain */
} MirType;

/* Nominal identity precedes field definition so ref Node can refer back
 * to Node. These are logical members, with no target offsets or padding. */
typedef struct { const char *name; MirTypeId type; } MirField;
typedef enum { MIR_OPAQUE, MIR_PLAIN, MIR_REFS } MirShape;
typedef struct {
    size_t count;
    const MirField *fields;
    MirShape shape; /* plain value tree, borrowed leaves, or opaque */
    const MirBoundary *slots; /* parallel, only where a field has signed effects */
    ProviderFamily role; /* protocol identity, independent of spelling */
    size_t activation; /* step declaration id + 1 for a coroutine environment */
    const bool *privateFields; /* omit from public structural reflection */
    const bool *checkedArrays; /* native fixed fields declaring checked invalidation */
    bool nominalWrapper; /* single field, initialized and consumed atomically */
    bool ownsStorage; /* storage fields are maintained by this owner */
    const bool *mutableCaptures; /* writable owned fields, indexed by capture */
    size_t leaseCount; /* by-value completion leaves of an inert product, in field order */
    bool leasePublishable; /* every completion result is independently copyable */
    bool closureEnv; /* structural operations follow actual capture fields */
    /* Reduce by-value children once at definition. A direct @empty still
     * takes precedence over canDefault when querying this record. */
    bool needsInit, canDefault, rawZero, arrayDefault;
} MirRecord;

/* Variant order is logical. The target chooses tag width and storage. */
typedef struct {
    const char *name;
    size_t count;
    const MirTypeId *payloadTypes;
    const char *const *refKeys; /* positional keys for borrowed referents and view backing storage */
} MirVariant;
typedef struct {
    size_t count;
    const MirVariant *variants;
    bool tagOnly;
    bool hasRefs, hasViews; /* non-null references and borrowed slices, respectively */
    bool needsInit, canDefault; /* only the first variant is initially active */
} MirEnum;

/* A value is defined and consumed in one block. Mutable
 * bindings cross edges by resolved name. Scope ids name lexical blocks,
 * independently of the arena selected for each allocation. */
/* Executable operations. The high three bits in the compact wire code
 * specialize a family. They are never separate operations in the planner.
 * Zero denotes an absent construction or a diagnostic in partial MIR. */
typedef enum {
    MIR_CONST = 1, MIR_COMPUTE, MIR_ALLOC, MIR_LOAD, MIR_CONSTRUCT,
    MIR_STORE, MIR_CALL, MIR_ADDR, MIR_CAST,
    MIR_VIEW,
    MIR_IS_VARIANT, MIR_PAYLOAD, MIR_ACTIVE, MIR_END,
    MIR_RESERVE
} MirOp;
/* Drain is an ordered boundary inside the scope. No storage or
 * cleanup obligation may be retired before outstanding uses stop. */
typedef enum { MS_LEAVE, MS_ENTER, MS_DRAIN } MirScopePhase;
typedef uint8_t MirCode;
enum {
    MIR_GAP = 0,
    MIR_SCOPE_EVENT = 31, /* lexical analysis record outside executable families */
    MIR_SCALAR = MIR_CONST | (1 << 5), /* code symbol */
    MIR_NULL   = MIR_CONST | (3 << 5),
    MIR_INT    = MIR_CONST | (4 << 5),
    MIR_FLOAT  = MIR_CONST | (5 << 5),
    MIR_BOOL   = MIR_CONST | (6 << 5),
    MIR_STRING = MIR_CONST | (7 << 5),
    MIR_UNARY  = MIR_COMPUTE | (1 << 5),
    MIR_BINARY = MIR_COMPUTE | (2 << 5),
    MIR_AGGREGATE = MIR_CONSTRUCT | (1 << 5),
    MIR_ENV       = MIR_CONSTRUCT | (2 << 5),
    MIR_VARIANT   = MIR_CONSTRUCT | (3 << 5)
};

static inline unsigned mirOperation(MirCode code) { return code & 31u; }

typedef enum {
    MM_NONE, MM_ADD, MM_SUB, MM_MUL, MM_DIV, MM_REM, MM_AND, MM_OR, MM_XOR,
    MM_LT, MM_GT, MM_LE, MM_GE, MM_EQ, MM_NE, MM_SHL, MM_SHR,
    MM_NEG, MM_NOT, MM_INVERT, MM_BITS, MM_FULL
} MirMath;
/** @brief Decode an operator spelling for a specific operand count. */
MirMath mirMath(const char *name, MirCode code);


typedef size_t MirGlobalId;
typedef size_t MirModuleId;

/** @brief A data-only initializer in declaration order. Omitted elements are zero.
 * The enclosing type determines the expected type of every child. */
typedef struct MirConstant {
    enum { MC_ZERO, MC_BITS, MC_REAL, MC_STRING, MC_FIELDS, MC_ARRAY, MC_VARIANT, MC_FUNCTION } kind;
    union { uint64_t bits; double real; const char *string; size_t tag, function; };
    size_t childCount;
    const struct MirConstant *children;
} MirConstant;

/** @brief Static storage is shared by activations. It has no caller home operand. */
typedef struct {
    MirModuleId moduleId;
    MirBodyId owner; /* SIZE_MAX for a module declaration, otherwise one specialization */
    const char *name;
    int line;
    MirTypeId typeId;
    bool writable, declaredConstant;
    MirGlobalId runnerSource; /* one-based result global that initializes this host binding */
    bool anonymousValue; /* equal build expressions have no independently named storage */
    size_t buildSlot; /* one-based, absent from ordinary globals */
    size_t byteCount;
    const unsigned char *packedBytes; /* packed immutable data, not a host object */
    MirConstant initial;
    size_t cleanup; /* one-based declaration id, zero if trivially released */
} MirGlobal;

typedef struct MirInst MirInst;
typedef enum {
    MP_NONE, MP_LOCAL, MP_FIELD, MP_DEREF, MP_INDEX, MP_GLOBAL
} MirPlaceKind;

/* A location, never an implicit load. Projection operands are already
 * evaluated block-local values. A local is keyed by its resolved binding. */
typedef struct {
    MirPlaceKind kind;
    union { const char *key; MirGlobalId globalId; }; /* local/field spelling or static slot */
    MirInst *base, *subscript;
} MirPlace;

/* Frozen operands are a typed slice, with no allocator or builder state. */
typedef struct {
    MirInst **data;
    size_t len;
} MirInputs;

/** @brief Append an operand during construction, before freezing the instruction. */
void mirAppendInput(Arena *arena, MirInputs *inputs, MirInst *value);
static inline MirInputs mirFreezeInputs(Vec v) { return (MirInputs){(MirInst **)v.data, v.len}; }

struct MirInst {
    MirCode opcode; /* use mirOperation for family dispatch */
    uint8_t math;
    bool isRef, declaration;
    uint32_t localId; /* verified position + 1, zero for an unresolved or nonlocal place */
    MirTypeId typeId; /* value type, or destination type for a store/bind */
    union {
        int64_t integer;
        size_t function; /* MIR_SCALAR code pointer or MIR_ENV entry, declaration id + 1 */
        size_t payloadIndex; /* MIR_PAYLOAD */
        ProviderId provider; /* MIR_CALL */
        size_t join; /* MIR_STORE defines, MIR_LOAD receives a continuation parameter */
        double real;
        bool boolean;
        const char *string;
        struct { MirRegionId arenaId; bool cancel; MirScopePhase phase; }; /* cancellation on a close edge */
        bool singleton; /* MIR_VIEW bounded by one object */
        struct { bool reuse, upgrade; MirTypeId payload; }; /* MIR_ALLOC, mutually exclusive modes */
        struct { size_t requiredCount; const unsigned char *required; }; /* MIR_RESERVE, lexical defaults per field or element type */
        struct { bool checkedCast, nominalBoundary; }; /* checked source-level conversion */
        bool uncheckedBinary; /* MIR_BINARY in an @unchecked body */
    } data;
    size_t uid; /* module-wide identity, independent of block position */
    size_t id;  /* block-local value number */
    const char *name;
    MirPlace place;
    MirInst *value; /* store source */
    MirInst *calleeValue; /* block-local operand of an indirect call */
    MirCallSiteId callId; /* MIR_CALL only */
    MirInputs inputs;
};

static inline bool mirScopeEnter(const MirInst *i) {
    return i->opcode == MIR_SCOPE_EVENT && i->data.phase == MS_ENTER;
}

static inline bool mirScopeExit(const MirInst *i) {
    return i->opcode == MIR_SCOPE_EVENT && i->data.phase == MS_LEAVE;
}

static inline bool mirScopeDrain(const MirInst *i) {
    return i->opcode == MIR_SCOPE_EVENT && i->data.phase == MS_DRAIN;
}

static inline bool mirScopeChange(const MirInst *i) {
    return mirScopeEnter(i) || mirScopeExit(i);
}

static inline bool mirProviderCall(const MirInst *i) {
    return i->opcode == MIR_CALL && i->data.provider != PROVIDER_NONE;
}

static inline bool mirCompletesAccess(const MirInst *i) {
    const ProviderMethod *method = mirProviderCall(i) ? providerMethod(i->data.provider) : NULL;
    return method && method->hook == PH_COMPLETE;
}

/** @brief A successful test only releases the access, never the result. */
static inline bool mirPollsAccess(const MirInst *i) {
    return mirProviderCall(i) && i->data.provider->hook == PH_POLL;
}

static inline bool mirIndependentCall(const MirInst *i) {
    return mirProviderCall(i) && !mirCompletesAccess(i);
}

/** @brief Exact float and unsigned bit copy with no numeric conversion. */
static inline bool mirFloatBits(const MirInst *i) {
    return i->opcode == MIR_UNARY && i->math == MM_BITS;
}

/** @brief Unsigned u64 x u64 -> (lo:u64, hi:u64) with no overflow. */
static inline bool mirFullProduct(const MirInst *i) {
    return i->opcode == MIR_BINARY && i->math == MM_FULL;
}

typedef enum { MIR_OPEN, MIR_JUMP, MIR_BRANCH, MIR_RETURN, MIR_TRAP, MIR_DIVERGE } MirTerm;
typedef struct MirBlock MirBlock;
struct MirBlock {
    size_t id;
    MirRegionId scope;
    Vec code; /* MirInst* */
    MirTerm term;
    int line;
    MirInst *value;
    MirBlock *yes, *no;
};

/* A return can publish a value to the caller and retain two explicit
 * successors, selected at the next entry. Neither exits the active scope.
 * The verifier rejects a missing edge and a continuation outside a step. */
/** @brief A final return unwinds the body and discharges its obligations. */
static inline bool mirFinalReturn(const MirBlock *b) {
    return b->term == MIR_RETURN && !b->yes && !b->no;
}

/** @brief A resumable return retains a resume and a close continuation. */
static inline bool mirResumableReturn(const MirBlock *b) {
    return b->term == MIR_RETURN && b->yes && b->no;
}

/** @brief Stable, nonzero continuation selector. Zero means initial entry. */
static inline size_t mirReturnState(const MirBlock *b) {
    return mirResumableReturn(b) ? b->id + 1 : 0;
}

/* The verifier requires an ordered suffix of scope transitions after all
 * executable instructions. Keep stable ids (including operand and GC facts)
 * through analysis, and split off the edge without cloning or renumbering. */
typedef struct {
    size_t codeLen, count;
    MirInst *const *events;
} MirScopeEdge;

static inline MirScopeEdge mirScopeEdge(const MirBlock *b) {
    MirInst *const *ops = (MirInst **)b->code.data;
    size_t n = b->code.len;
    while (n && mirScopeChange(ops[n - 1])) --n;
    return (MirScopeEdge){n, b->code.len - n, n < b->code.len ? ops + n : NULL};
}

typedef enum { MIR_PARAM_REF, MIR_PARAM_SCALAR, MIR_PARAM_OTHER, MIR_PARAM_FIELDS, MIR_PARAM_VIEW } MirParamKind;
typedef struct {
    const char *name, *binding;
    MirParamKind kind;
    int line;
    MirTypeId typeId;
} MirParam;

typedef struct {
    MirBodyId id;
    int declarationLine;
    bool closedScalar; /* validated SDK owner/effect summary at revision zero */
    uint32_t summaryOffset; /* draft SDK record to complete after analysis, zero otherwise */
    bool dependency; /* discovered from a direct call outside the root file */
    MirDecl *decl; /* arena-stable declaration, also indexed by decl->id */
    MirRegionId root;
    uint32_t localCount; /* assigned with localId by the verifier */
    Vec params; /* MirParam, exactly the declared signature */
    Vec blocks; /* MirBlock*, entry is block zero */
    Vec groups; /* MirGroup, only scopes that accept concurrent work */
    Vec parents; /* MirRegionId, S0 supplied by caller, S1 activation root */
} MirBody;

typedef struct { const char *path, *text; int line; } MirCText;

typedef struct {
    Arena *arena;
    ProviderCatalog *providers; /* bound before verification */
    Vec prologues; /* MirCText in module order */
    size_t runnerSlots; /* nonzero only in a separate build-time program */
    size_t instructionCount, revision;
    bool freestanding; /* Target has no implicit system services. */
    bool modelGcBoundaries; /* diagnostic GC placement only */
    Vec modules; /* const char * by logical module Arena id */
    Vec globals; /* MirGlobal by static slot id */
    Vec instances; /* MirInstance by specialized declaration id */
    Vec declarations; /* MirDecl* */
    Vec bodies; /* MirBody */
    Vec calls; /* MirCallSite */
    Vec types; /* MirType */
    Vec obligations; /* MirValueObligations by type id */
    Vec enums; /* MirEnum* indexed by type id */
    Vec records; /* MirRecord indexed by type id */
} MirModule;

/** @brief A single nominal read-only byte view, serialized by content. */
bool mirPackedBlob(MirModule *m, MirTypeId id);
/** @brief A host publication store detaches the backing bytes immediately. */
bool mirSnapshotStore(MirModule *m, const MirInst *i);
/** @brief Does any active path potentially include a byte sequence? */
bool mirPackedVariable(MirModule *m, MirTypeId id);
/** @brief Fixed prefix in the build-time format, zero for unsupported types. */
size_t mirPackedWidth(MirModule *m, MirTypeId id);
/** @brief Verify packed scalar representations, enum tags and exact length. */
bool mirPackedValid(MirModule *m, MirTypeId id, const unsigned char *data, size_t length);
/** @brief Read a scalar from an already validated little-endian value. */
MirConstant mirPackedScalar(MirModule *m, MirTypeId id, const unsigned char *bytes);
/** @brief Initialize an empty module and all of its identity tables in the supplied arena. */
void mirInitModule(MirModule *m, Arena *arena);
/** @brief Compute the close-only subgraph of a structurally checked body.
 * Return NULL if closing could itself produce another resumable return. */
const bool *mirClosePaths(MirModule *m, MirBody *fn);
/** @brief Reserve matching declaration and instance IDs. The declaration has no body until one
 * is attached. */
MirDecl *mirAddDecl(MirModule *m, const char *name, MirDeclKind kind, MirAbi abi);
/** @brief Link a new body to its declaration and establish its initial region ancestry. */
MirBody *mirAddBody(MirModule *m, MirDecl *decl);
/** @brief Look up the execution group owned by this exact scope, or MIR_GROUP_NONE. */
MirGroupKind mirGroup(MirBody *fn, MirRegionId scope);
/** @brief Walk the scope and its ancestors to find the nearest matching group. Zero means no
 * match. */
MirRegionId mirEnclosingGroup(MirBody *fn, MirRegionId scope, MirGroupKind kind);
/** @brief Borrow the specialization record for a declaration ID, or NULL outside the instance
 * table. */
const MirInstance *mirInstance(MirModule *m, MirDeclId id);
/** @brief Resolve a module-local declaration ID without requiring a body. */
const MirDecl *mirDecl(MirModule *m, MirDeclId id);
/** @brief Return a call record only when the opcode, index and instruction identity agree. */
const MirCallSite *mirCallSite(MirModule *m, const MirInst *i);
/** @brief Return the body ID for a direct non-output call, or SIZE_MAX when no body is known. */
MirBodyId mirCallee(MirModule *m, const MirInst *i);
/** @brief Return a field or local key, a shared projection for indexed or indirect access, or
 * NULL for a global. */
const char *mirPlaceKey(const MirPlace *place);
/** @brief Canonicalize a concrete type within a module. Zero is reserved for an unavailable
 * type. */
MirTypeId mirInternType(MirModule *unit, MirType desc);
/** @brief Return the resource facts supplied by checked lowering. */
MirValueObligations mirValueObligations(MirModule *m, MirTypeId id);
/** @brief Resolve an interned descriptor. ID zero and unknown IDs have no descriptor. */
const MirType *mirType(MirModule *unit, MirTypeId id);
/** @brief Find a type's variant layout, or NULL for a missing definition. */
const MirEnum *mirEnum(MirModule *m, MirTypeId id);
/** @brief Register one concrete dynamic payload. Returned tag zero denotes failure. */
size_t mirDynamicCase(MirModule *m, MirTypeId family, MirTypeId payload);
/** @brief Associate a concrete enum type with its ordered variants and payload layouts. */
bool mirDefineEnum(MirModule *m, MirTypeId id, const MirVariant *variants, size_t count);
/** @brief Logical member keys of the selected variant. */
const char *const *mirPayloadKeys(MirModule *m, const MirInst *i);
/** @brief Check payload assignment including a read-only reborrow. */
bool mirPayloadAccepts(MirModule *m, MirTypeId dst, MirTypeId src);
/** @brief Whether a by-value enum can retain references. */
bool mirEnumRefs(MirModule *m, MirTypeId id);
/** @brief Find a single-payload field by its projection key. */
size_t mirPayloadMember(const MirEnum *layout, const char *key);
/** @brief Resolve the position of an alternative by name. */
size_t mirVariantIndex(const MirEnum *layout, const char *name);
/** @brief Recover the single type argument of an execution handle with the requested role, or
 * zero. */
MirTypeId mirHandleElement(MirModule *m, MirTypeId id, ProviderFamily role);
/** @brief Get the type parameter of a receiver with a verified capability. */
MirTypeId mirCapabilityElement(MirModule *m, MirTypeId id, unsigned flag);
/** @brief Identity of a declared native hook for this concrete owner. */
ProviderId mirOwnerHook(MirModule *m, MirTypeId id, ProviderHook hook);
/** @brief Apply the provider's concrete transfer or independent-copy bound. */
bool mirProviderItem(MirModule *m, ProviderFamily role, MirTypeId item);
/** @brief Number of completion leaves reachable through validated, inert fields. */
size_t mirLeaseCount(MirModule *m, MirTypeId id);
/** @brief Does this product hold only independently copyable task results? */
bool mirLeasePublishable(MirModule *m, MirTypeId id);
/** @brief Descend one level, replacing the leaf ordinal by its field-relative ordinal. */
const MirField *mirLeaseField(MirModule *m, MirTypeId id, size_t *leaf);
/** @brief Resolve one leaf to a unique registration or a formal-relative ordinal. */
const MirInst *mirLeaseOrigin(MirModule *m, MirBody *fn, const MirInst *v, size_t *leaf);
/** @brief Formal slot (parameter + leaf * arity) or SIZE_MAX for a non-formal origin. */
size_t mirLeaseParameter(MirModule *m, MirBody *fn, const MirInst *v, size_t leaf);
/** @brief Unique initializer of an unaliased local read, or NULL. */
const MirInst *mirLocalSource(MirBody *fn, const MirInst *v);
/** @brief Peel only stable, type-identical local copies. Stop at projections and ambiguous reads. */
const MirInst *mirStableOrigin(MirModule *m, MirBody *fn, const MirInst *v);
/** @brief Source formal of an exact read or stable copy, or SIZE_MAX. */
size_t mirSourceParameter(MirModule *m, MirBody *fn, const MirInst *v);
/** @brief Find the concrete record layout associated with the type ID, if defined. */
const MirRecord *mirRecord(MirModule *m, MirTypeId id);
/** @brief Whether copying this record or enum carries borrowed storage. */
bool mirBorrowedAggregate(MirModule *m, MirTypeId id);
/** @brief Does raw zero storage leave required members uninitialized? */
bool mirNeedsInit(MirModule *m, MirTypeId id);
/** @brief Select a typed default independently of raw initialization or transfer permissions. */
MirCode mirDefaultOperation(MirModule *m, MirTypeId id);
/** @brief Test whether a modeled record permits all-zero initialization. */
bool mirZeroRecord(MirModule *m, MirTypeId id);
/** @brief Recognize arrays admitting a zero initializer, including empty dynamic slots. */
bool mirZeroArray(MirModule *m, MirTypeId id);
/** @brief Find the single nullable read-only self link of a scalar record. */
const MirField *mirChainField(MirModule *m, MirTypeId id);
/** @brief Attach the ordered field layout of a concrete record definition to its type ID. */
bool mirDefineRecord(MirModule *m, MirTypeId id, const MirField *fields, size_t count);
/** @brief Return the ordinal of a declared field. A missing name or record yields SIZE_MAX. */
size_t mirFieldIndex(const MirRecord *record, const char *key);
/** @brief Find the sole live resource payload, or zero for other layouts. */
MirTypeId mirSlotPayload(MirModule *m, MirTypeId id);
/** @brief Check for a supported initialized element representation. */
bool mirViewElement(MirModule *m, MirTypeId id);
/** @brief A typed external cell starts vacant and cannot be copied as bytes. */
bool mirManagedElement(MirModule *m, MirTypeId id);
/** @brief An allocated element can start with vacant required references. */
bool mirCheckedElement(MirModule *m, MirTypeId id);
/** @brief Validate a counted allocation and its integral size operand. */
bool mirArrayAllocation(MirModule *m, MirTypeId result, MirTypeId count);
/** @brief Classify the references carried by a value. Unknown layouts require conservative
 * treatment. */
MirShape mirShape(MirModule *m, MirTypeId id);
/** @brief Compare physical descriptor representations, ignoring permissions. */
bool mirSameViewLayout(MirModule *m, MirTypeId x, MirTypeId y);
/** @brief Drop write permission at one or more view levels. */
bool mirViewAccepts(MirModule *m, MirTypeId dst, MirTypeId src);
/** @brief True for signed and unsigned builtin integer operands. */
bool mirIntegerOperand(const MirType *type);
/** @brief Width in bits, or zero for a non-integer type. */
int mirIntegerWidth(const MirType *type);
/** @brief A message must carry its own storage across the boundary. */
bool mirSendable(MirModule *m, MirTypeId id);
/** @brief Snapshot elements are self-contained and have trivial copies. */
bool mirPublishable(MirModule *m, MirTypeId id);
/** @brief Recognize typed slices and byte views, tolerating an absent descriptor. */
bool mirIsView(const MirType *type);
/** @brief Recognize the instruction family handled by scalar validation, including tag tests
 * and payload extraction. */
bool mirIsScalarOp(MirCode op);
/** @brief Check a scalar assignment after source-level type resolution. */
/** @brief Identity, non-escalating borrows and lossless scalar adaptation. */
bool mirAssignable(MirModule *m, MirTypeId to, const MirInst *value);
/** @brief Permit the same nominal type, lossless widening or a checked literal conversion. */
bool mirScalarAccepts(MirModule *m, MirTypeId to, const MirInst *value);
/** @brief True for a checked nominal scalar boundary with identical machine representation. */
bool mirNominalCast(MirModule *m, const MirInst *i);
/** @brief Resolve the effective C boundary contract, conservatively accounting for unspecified
 * indirect calls. */
const MirBoundary *mirForeign(MirModule *m, const MirInst *call);
/** @brief Return the operation only for a checked storage primitive. */
Primitive mirMemoryOp(MirModule *m, const MirInst *call);
/** @brief Concrete argument transfers an obligation to the receiver. */
bool mirReceives(MirModule *m, const MirDecl *d, size_t k);
/** @brief Resolve only the contract of the field being read at this call site. */
const MirBoundary *mirSlotContract(MirModule *m, const MirInst *callee);
/** @brief Check the C parameter conversion, including the permitted erasure of a pointee type. */
bool mirCArgument(MirModule *m, MirTypeId to, const MirInst *v);
/** @brief Validate the arity and operand types of a resolved output primitive. */
bool mirOutputAccepts(MirModule *m, MirOutput output, MirInputs *inputs);
/** @brief Check consistency of module tables, declarations, bodies, control flow and typed
 * instructions. */
bool mirVerify(MirModule *unit);
/** @brief Advance the module revision after mutation so the analysis manager can discard stale
 * facts. */
void mirChanged(MirModule *unit);
/** @brief Byte equality reads the storage behind both descriptors. */
bool mirReadsBytes(MirModule *m, const MirInst *i);

#endif
