/* Construction of AST nodes, plus the one structural predicate that needs nothing
 * but the tree itself.
 *
 * Every constructor takes a zeroed node from the arena and sets only the kind and
 * the line number, so a field the parser never fills in is zero rather than
 * indeterminate.
 */

#include "ast.h"

#include <string.h>

/**
 * @brief Build an unresolved type name (TY_UNRESOLVED).
 *
 * @param a     Arena that owns the node.
 * @param name  The type name as written in the source; the pointer is kept as is, the text
 *              is not copied.
 * @return      A TY_UNRESOLVED type. Resolving it, together with the type arguments the
 *              parser attaches afterwards, into an interned type is the checker's job.
 */
Type *typeNamed(Arena *a, const char *name) {
    Type *t = (Type *)arenaAllocZero(a, sizeof(Type));
    t->kind = TY_UNRESOLVED;
    t->name = name;
    return t;
}

/**
 * @brief Build `ref inner`, the ordinary reference type.
 *
 * @param a      Arena that owns the node.
 * @param inner  The referenced type.
 * @return       A TY_REF that is neither writable nor nullable; the parser sets `mut` /
 *               `nullable` when the source writes `mut ref` / `?ref`.
 */
Type *typeRef(Arena *a, Type *inner) {
    Type *t = (Type *)arenaAllocZero(a, sizeof(Type));
    t->kind = TY_REF;
    t->inner = inner;
    return t;
}

/**
 * @brief Build a fixed-length array type `[n]elem` (TY_ARRAY).
 *
 * The length is a compile-time constant and part of the type, so `[3]i32` and `[4]i32` are
 * two different types.
 *
 * @param a     Arena that owns the node.
 * @param n     Number of elements.
 * @param elem  Element type.
 * @return      A TY_ARRAY type.
 */
Type *typeArray(Arena *a, int64_t n, Type *elem) {
    Type *t = (Type *)arenaAllocZero(a, sizeof(Type));
    t->kind = TY_ARRAY;
    t->asize = n;
    t->inner = elem;
    return t;
}

/**
 * @brief Build a fixed-array type whose length is a `const` parameter (`[N]T`).
 *
 * The parser cannot know the length: it is a value supplied by the caller. The node records the
 * parameter's name and `asize = -1`, which is the marker `ttResolve`, `ttEquals`, `ttSubstitute`,
 * and `unifyTParams` all test for; every one of them either carries the name through or replaces
 * it with a concrete length once the type arguments are known.
 *
 * @param a         Arena that owns the node.
 * @param lenParam  Name of the `const` parameter that supplies the length.
 * @param elem      Element type.
 * @return          A TY_ARRAY type with a symbolic length.
 */
Type *typeArraySym(Arena *a, const char *lenParam, Type *elem) {
    Type *t = (Type *)arenaAllocZero(a, sizeof(Type));
    t->kind = TY_ARRAY;
    t->asize = -1;
    t->param = lenParam;
    t->inner = elem;
    return t;
}

/**
 * @brief Build a function type `fn(params...) -> ret` (TY_FN) from the pieces the parser
 * hands over.
 *
 * The parameter and return types may still be TY_UNRESOLVED names, so this only builds the
 * shape: interning happens in `ttResolve` / `ttFn` (the split that keeps `ast.c`'s
 * constructors out of the type table).
 *
 * @param a       Arena that owns the node and the parameter vector.
 * @param params  Parameter types, in order (`Type *` elements); the vector is copied.
 * @param ret     Return type; must not be NULL, and `void` is passed as a real type too.
 * @return        A TY_FN type whose parts may still be unresolved names.
 */
Type *typeFn(Arena *a, Vec *params, Type *ret) {
    Type *t = (Type *)arenaAllocZero(a, sizeof(Type));
    t->kind = TY_FN;
    vecInit(&t->params, a, sizeof(void *));
    for (size_t i = 0; i < params->len; i++)
        *(Type **)vecPush(&t->params) = *(Type **)vecAt(params, i);
    t->ret = ret;
    return t;
}

/**
 * @brief Build a type parameter (TY_PARAM).
 *
 * Both `param` and `name` record this name; type equality and type printing identify it by
 * `param`.
 *
 * @param a     Arena that owns the node.
 * @param name  Parameter name, such as `"T"`.
 * @param idx   Its position in the parameter list that declares it.
 * @return      A TY_PARAM type.
 */
Type *typeParam(Arena *a, const char *name, int idx) {
    Type *t = (Type *)arenaAllocZero(a, sizeof(Type));
    t->kind = TY_PARAM;
    t->param = name;
    t->name = name;
    t->tpIndex = idx;
    return t;
}

/**
 * @brief Build an expression node.
 *
 * The node comes from the arena already zeroed; only `kind` and the line number are set, so
 * a field the parser does not fill is zero rather than indeterminate. The results of
 * resolution (`type`, `func`, `field`, and the escape-analysis depth) are filled in later by
 * the checker.
 *
 * @param a     Arena that owns the node.
 * @param kind  Expression kind; only the corresponding union member is usable.
 * @param line  Source line number (1-based), kept for diagnostics.
 * @return      The zeroed Expr.
 */
Expr *exprNew(Arena *a, ExprKind kind, int line) {
    Expr *e = (Expr *)arenaAllocZero(a, sizeof(Expr));
    e->kind = kind;
    e->line = line;
    return e;
}

/**
 * @brief Build a statement node.
 *
 * The node comes from the arena already zeroed; only `kind` and the line number are set.
 *
 * @param a     Arena that owns the node.
 * @param kind  Statement kind; only the corresponding union member is usable.
 * @param line  Source line number (1-based), kept for diagnostics.
 * @return      The zeroed Stmt.
 */
Stmt *stmtNew(Arena *a, StmtKind kind, int line) {
    Stmt *s = (Stmt *)arenaAllocZero(a, sizeof(Stmt));
    s->kind = kind;
    s->line = line;
    return s;
}

/**
 * @brief Prepare an empty module.
 *
 * Declarations are appended as the parser and loader discover them, so a Module can end up
 * holding, in order, the prelude, the user's file, and then every module that file imports.
 *
 * @param m  Module to initialize; the caller owns the storage.
 * @param a  Arena the vectors allocate from.
 */
void moduleInit(Module *m, Arena *a) {
    m->hasMacros = false;
    m->pendingBodies = NULL;
    vecInit(&m->macroFacts, a, sizeof(MacroFact));
    vecInit(&m->structs, a, sizeof(void *));
    vecInit(&m->types, a, sizeof(void *));
    vecInit(&m->funcs, a, sizeof(void *));
    vecInit(&m->globals, a, sizeof(void *));
    vecInit(&m->traits, a, sizeof(void *));
    vecInit(&m->impls, a, sizeof(void *));
    vecInit(&m->uses, a, sizeof(void *));
    vecInit(&m->opens, a, sizeof(Open));
    vecInit(&m->cprologues, a, sizeof(void *));
}

/**
 * @brief Build an `EX_IDENT`: the identifier records the name exactly as it was written.
 *
 * `name` and `srcName` are set together and are the same pointer at this point; renaming
 * happens after the parser.
 *
 * @param a     Arena that owns the node.
 * @param name  The name as written.
 * @param line  Source line number (1-based).
 * @return      The zeroed identifier node with both names filled in.
 */
Expr *exprIdent(Arena *a, const char *name, int line) {
    Expr *e = exprNew(a, EX_IDENT, line);
    e->u.ident.name = name;
    e->u.ident.srcName = name;
    return e;
}

/** @brief Build the read-only borrow supplied by a call signature. */
Expr *exprArgumentRef(Arena *a, Expr *value) {
    Expr *ref = exprNew(a, EX_REF, value->line);
    ref->u.ref.operand = value;
    ref->u.ref.implicit = true;
    return ref;
}

/** @brief Preserve the operator location on each implicit positional argument. */
Expr *exprPipelineSlot(Arena *a, const Expr *marker, size_t ordinal) {
    Expr *slot = exprIdent(a, marker->u.ident.name, marker->line);
    slot->span = slot->focus = marker->span;
    slot->pipeUse = true;
    slot->pipeSlot = ordinal;
    return slot;
}

/** @brief Specialize a lexical placeholder into a normal member access
 * on the instance-local tree. Keep the use span, label and ordinal. */
void exprProjectTuple(Arena *a, Expr *slot) {
    Expr *base = exprIdent(a, slot->u.ident.name, slot->line);
    base->span = base->focus = slot->span;
    slot->kind = EX_FIELD;
    slot->tupleProjection = true;
    slot->u.field.obj = base;
    slot->u.field.name = arenaPrintf(a, "_%zu", slot->pipeSlot);
}

/** @brief Build an independent typed scalar for a host evaluation request. */
Expr *exprHostScalar(Arena *a, const Expr *source, bool boolean, int64_t number) {
    Expr *value = boolean ? exprBoolNew(a, number != 0, source->line) :
                            exprIntNew(a, number, source->line);
    value->span = source->span;
    value->type = source->type;
    return value;
}

/**
 * @brief Build a binary operation node with `op` and both operands filled in at once.
 *
 * Both the parser's `mkBin` and the checker's lowering go through here, so "build a Bin node"
 * does not end up hand-written in seven or eight places. `type` is left for the checker to
 * fill (lowering that already knows the type fills it at the call site).
 *
 * @param a      Arena that owns the node.
 * @param op     Operator text (`"+"`, `"<"`, `"-"`, ...), with the arena's lifetime.
 * @param left   Left operand.
 * @param right  Right operand.
 * @param line   Source line number (1-based).
 * @return       The new `EX_BIN` node.
 */
Expr *exprBinNew(Arena *a, const char *op, Expr *left, Expr *right, int line) {
    Expr *e = exprNew(a, EX_BIN, line);
    e->u.bin.op = op;
    e->u.bin.left = left;
    e->u.bin.right = right;
    return e;
}

/**
 * @brief Build a floating-point literal node.
 *
 * @param a      Arena that owns the node.
 * @param value  Literal value (also stored into `u.fval`, `f64`).
 * @param line   Source line number (1-based).
 * @return       The new `EX_FLOAT` node; `type` is left for the caller to fill.
 */
Expr *exprFloatNew(Arena *a, double value, int line) {
    Expr *e = exprNew(a, EX_FLOAT, line);
    e->u.fval = value;
    return e;
}

/**
 * @brief Build an integer literal node.
 *
 * @param a      Arena that owns the node.
 * @param value  Literal value (also stored into `u.ival`).
 * @param line   Source line number (1-based).
 * @return       The new `EX_INT` node; `type` is left for the caller to fill.
 */
Expr *exprIntNew(Arena *a, long long value, int line) {
    Expr *e = exprNew(a, EX_INT, line);
    e->u.ival = value;
    return e;
}

/**
 * @brief Build a boolean literal node (`true` / `false`).
 *
 * @param a      Arena that owns the node.
 * @param value  The literal's value.
 * @param line   Source line number (1-based).
 * @return       The new `EX_BOOL` node.
 */
Expr *exprBoolNew(Arena *a, bool value, int line) {
    Expr *e = exprNew(a, EX_BOOL, line);
    e->u.bval = value;
    return e;
}

/**
 * @brief Build an `EX_CALL` node with the callee filled in and the argument list initialized
 * empty.
 *
 * @param a       Arena that owns the node.
 * @param callee  Callee expression.
 * @param line    Source line number (1-based).
 * @return        The new `EX_CALL` node; `u.call.args` can be appended to with `vecPush`.
 */
Expr *exprCallNew(Arena *a, Expr *callee, int line) {
    Expr *e = exprNew(a, EX_CALL, line);
    e->u.call.callee = callee;
    vecInit(&e->u.call.args, a, sizeof(Expr *));
    return e;
}

/**
 * @brief Replace the index of an index expression in place (used by lowering: `out[i]` ->
 * `out[i - lo]`).
 *
 * Only the index slot is written; `obj`, `type`, and the other fields are untouched. The
 * caller is responsible for the new index having been checked.
 *
 * @param e      Must be an `EX_INDEX` node.
 * @param index  The new index expression.
 */
void exprIndexRetarget(Expr *e, Expr *index) {
    e->u.index.index = index;
}

/**
 * @brief Record the name of the module a `FuncDef` belongs to.
 *
 * Functions the checker synthesizes (the `par` worker) have no module context from parsing,
 * and this fills in the name that later diagnostics and emission need.
 *
 * @param f        Function definition to write.
 * @param modName  Module name, with the arena's lifetime; may be NULL.
 */
void funcDefSetModName(FuncDef *f, const char *modName) {
    f->modName = modName;
}

/** @brief Construct a standalone host entry without changing the target module. */
FuncDef *astRunnerMain(Arena *a, const char *path) {
    FuncDef *f = (FuncDef *)arenaAllocZero(a, sizeof(FuncDef));
    f->name = "main";
    f->ret = NULL;
    f->body = NULL;
    f->isPrivate = true;
    vecInit(&f->params, a, sizeof(void *));
    vecInit(&f->typeParams, a, sizeof(void *));
    vecInit(&f->constParams, a, sizeof(void *));
    vecInit(&f->targs, a, sizeof(void *));
    vecInit(&f->coroFrame, a, sizeof(void *));
    vecInit(&f->callees, a, sizeof(void *));
    f->srcPath = path;
    f->line = 1;
    return f;
}

/**
 * @brief Mark or clear a statement's "parallel loop block" flag.
 *
 * Only the parser sets the flag; the checker clears it after lowering. The price of not
 * adding a `StmtKind` is this one boolean, which either side can write.
 *
 * @param s        Statement node to write.
 * @param parLoop  The new value.
 */
void stmtSetParLoop(Stmt *s, bool parLoop) {
    s->parLoop = parLoop;
}

/**
 * @brief Build a method call node `recv.name(args...)`.
 *
 * Only syntax facts are filled in (receiver, name, argument list): method resolution,
 * borrow checks, and arena bookkeeping all happen on the checker's `EX_METHOD` path, so the
 * checker can re-examine this node as if the user had written it.
 *
 * @param a     Arena to allocate from.
 * @param recv  Receiver expression.
 * @param name  Method name (statically stored).
 * @param line  Source line number.
 * @return      The new node, with `args` initialized empty.
 */
Expr *exprMethodNew(Arena *a, Expr *recv, const char *name, int line) {
    Expr *e = exprNew(a, EX_METHOD, line);
    e->u.method.recv = recv;
    e->u.method.name = name;
    vecInit(&e->u.method.args, a, sizeof(void *));
    return e;
}

/** @brief Keep conversion selection separate from the operand's natural type. */
void exprSelectFrom(Expr *e, FuncDef *f, Type *target) {
    e->fromMethod = f;
    e->fromTarget = target;
}

/** @brief Preserve the explicit delivery mode when resolving a method hook. */
void exprResolveClone(Arena *a, Expr *e, const char *method) {
    *e = *exprMethodNew(a, e->u.un.operand, method, e->line);
    e->prefix = PREFIX_CLONE;
}

/**
 * @brief Build a slice node `obj[lo..hi]`.
 *
 * `lo` / `hi` may be `NULL`, meaning that end was not written; for a fixed array the checker
 * fills an omitted end with a literal (`a[..]` -> `a[0..N]`), so the node has the same shape
 * as one the parser produced.
 *
 * @param a     Arena to allocate from.
 * @param obj   Expression being sliced.
 * @param lo    Lower bound, or `NULL`.
 * @param hi    Upper bound, or `NULL`.
 * @param line  Source line number.
 * @return      The new node.
 */
Expr *exprSliceNew(Arena *a, Expr *obj, Expr *lo, Expr *hi, int line) {
    Expr *e = exprNew(a, EX_SLICE, line);
    e->u.slice.obj = obj;
    e->u.slice.lo  = lo;
    e->u.slice.hi  = hi;
    return e;
}

/**
 * @brief Rewrite an expression **in place** into a module function call
 * `modPrefix::name(args...)` (`EX_ASSOC`).
 *
 * The value f-string's specifier slot is desugared by the parser into a call to a reserved
 * name, and the checker redirects it to `stl::stringio`'s `padI64` / `padF64` / `padText`
 * according to the value's static type: that layer knows both the value's type and the
 * specifier as written, and it is the only one that can pick the padding primitive. Once
 * redirected to an `EX_ASSOC`, module import checking, mangling, and plan-side bookkeeping
 * all take the existing free-function-call path.
 *
 * @param a          Arena to allocate from (for the empty targs table).
 * @param e          Expression node to rewrite (in place).
 * @param typeName   The type-name segment (such as `"stl"`).
 * @param modPrefix  Module prefix (such as `"std::text::stringio"`).
 * @param name       Function name (statically stored).
 * @param args       The new argument list (a vector of pointers).
 */
void exprRetargetAssoc(Arena *a, Expr *e, const char *typeName, const char *modPrefix,
                       const char *name, Vec *args) {
    Vec actual = *args;
    memset(&e->u, 0, sizeof e->u);
    e->kind = EX_ASSOC;
    e->u.assoc.typeName = typeName;
    e->u.assoc.modPrefix = modPrefix;
    e->u.assoc.name = name;
    e->u.assoc.args = actual;
    vecInit(&e->u.assoc.targs, a, sizeof(Type *));
    e->u.assoc.isCall = true;
    e->type = NULL;
}

/**
 * @brief Deep-copy an expression subtree (used by fusion lowering).
 *
 * See the declaration of the same name in `ast.h`: only subtrees of a pure expression shape
 * are fully copied, and other shapes degrade to a shallow copy.
 *
 * @param a    Arena to allocate from.
 * @param src  Source expression; NULL returns NULL.
 * @return     The new subtree.
 */
Expr *exprClone(Arena *a, Expr *src) {
    if (!src) return NULL;
    Expr *n = arenaAllocZero(a, sizeof(Expr));
    *n = *src;
    switch (src->kind) {
    case EX_BIN:
        n->u.bin.left  = exprClone(a, src->u.bin.left);
        n->u.bin.right = exprClone(a, src->u.bin.right);
        break;
    case EX_UN:
        n->u.un.operand = exprClone(a, src->u.un.operand);
        break;
    case EX_CONV:
        n->u.conv.operand = exprClone(a, src->u.conv.operand);
        break;
    case EX_FIELD:
        n->u.field.obj = exprClone(a, src->u.field.obj);
        break;
    case EX_INDEX:
        n->u.index.obj   = exprClone(a, src->u.index.obj);
        n->u.index.index = exprClone(a, src->u.index.index);
        break;
    case EX_SLICE:
        n->u.slice.obj = exprClone(a, src->u.slice.obj);
        n->u.slice.lo  = exprClone(a, src->u.slice.lo);
        n->u.slice.hi  = exprClone(a, src->u.slice.hi);
        break;
    case EX_SIGN:
        n->u.sign.operand = exprClone(a, src->u.sign.operand);
        break;
    case EX_COALESCE:
        n->u.coalesce.main     = exprClone(a, src->u.coalesce.main);
        n->u.coalesce.fallback = exprClone(a, src->u.coalesce.fallback);
        break;
    case EX_REF:
        n->u.ref.operand = exprClone(a, src->u.ref.operand);
        break;
    case EX_DEREF:
        n->u.deref.operand = exprClone(a, src->u.deref.operand);
        break;
    default:
        break;   /* leaves and "must not fuse" shapes: a shallow copy is enough */
    }
    return n;
}

/**
 * @brief Tell whether a function is a method.
 *
 * The rule is the name: a first parameter named `self` makes it a method; nothing else in a
 * declaration distinguishes a method from a free function.
 *
 * @param f  Function to inspect.
 * @return   `true` when the first parameter is named `self`; `false` when `f` is NULL or has
 *           no parameters.
 */
bool funcIsMethod(const FuncDef *f) {
    if (!f || f->params.len == 0) return false;
    /* vecAt takes a non-const Vec; here the elements are only read, never written. */
    Param *p0 = *(Param **)vecAt((Vec *)&f->params, 0);
    return strcmp(p0->name, "self") == 0;
}

/** @brief Bind the signature and its specialization policy together, before checking the body. */
void funcStageBody(FuncDef *f, const Vec *params) {
    if (params) f->typeParams = *params;
    f->stagedBody = true;
}

/**
 * @brief Replace the statement list of a block statement (used by fusion lowering).
 *
 * @param s      Must be an `ST_BLOCK` node.
 * @param stmts  The new statement list (a `Vec` of `Stmt*`, copied in by value).
 */
void stmtBlockSetStmts(Stmt *s, Vec *stmts) {
    s->u.block.stmts = *stmts;
}

/**
 * @brief Build an `obj[index]` index node (used by lowering of whole-array expressions).
 *
 * @param a      Arena to allocate from.
 * @param obj    Expression being indexed.
 * @param index  Index expression.
 * @param line   Source line attached to the node.
 * @return       The new `EX_INDEX` node.
 */
Expr *exprIndexNew(Arena *a, Expr *obj, Expr *index, int line) {
    Expr *e = exprNew(a, EX_INDEX, line);
    e->u.index.obj   = obj;
    e->u.index.index = index;
    return e;
}

/**
 * @brief Build an `obj.name` field access node (used by lowering to read `v.len`).
 *
 * @param a     Arena to allocate from.
 * @param obj   Expression being accessed.
 * @param name  Field name (not copied).
 * @param line  Source line attached to the node.
 * @return      The new `EX_FIELD` node.
 */
Expr *exprFieldNew(Arena *a, Expr *obj, const char *name, int line) {
    Expr *e = exprNew(a, EX_FIELD, line);
    e->u.field.obj  = obj;
    e->u.field.name = name;
    return e;
}

/**
 * @brief Build a string literal node, copying the text into the arena.
 *
 * @param a     Arena to allocate from.
 * @param text  String contents.
 * @param line  Source line attached to the node.
 * @return      The new `EX_STR` node.
 */
Expr *exprStrNew(Arena *a, const char *text, int line) {
    Expr *e = exprNew(a, EX_STR, line);
    size_t n = strlen(text);
    char *copy = arenaAlloc(a, n + 1);
    memcpy(copy, text, n + 1);
    e->u.str.text = copy;
    return e;
}

/**
 * @brief Build a unary expression node.
 *
 * @param a        Arena to allocate from.
 * @param op       Operator text (statically stored).
 * @param operand  Operand.
 * @param line     Source line attached to the node.
 * @return         The new `EX_UN` node.
 */
Expr *exprUnNew(Arena *a, const char *op, Expr *operand, int line) {
    Expr *e = exprNew(a, EX_UN, line);
    e->u.un.op      = op;
    e->u.un.operand = operand;
    return e;
}

/** @brief Construct a transfer prefix shared by source expressions and capture initializers. */
Expr *exprTransferNew(Arena *a, TransferPrefix prefix, Expr *operand, int line) {
    const char *name = prefix == PREFIX_MOVE ? "move" : prefix == PREFIX_TAKE ? "take" : prefix == PREFIX_CLONE ? "clone" : "swap";
    Expr *e = exprUnNew(a, name, operand, line);
    e->prefix = prefix;
    return e;
}

/**
 * @brief Build an `e!` node (the checker assigns the payload's type).
 *
 * @param a        Arena.
 * @param operand  Expression being signed.
 * @param line     Line number.
 * @return         The new signature expression.
 */
Expr *exprSignNew(Arena *a, Expr *operand, int line) {
    Expr *e = exprNew(a, EX_SIGN, line);
    e->u.sign.operand = operand;
    return e;
}

/**
 * @brief Build a value `match` node with an empty arm vector.
 *
 * @param a          Arena to allocate from.
 * @param scrutinee  The value being matched.
 * @param line       Source line attached to the node.
 * @return           The new `EX_MATCH` node.
 */
Expr *exprMatchNew(Arena *a, Expr *scrutinee, int line) {
    Expr *e = exprNew(a, EX_MATCH, line);
    e->u.match_.scrutinee = scrutinee;
    vecInit(&e->u.match_.arms, a, sizeof(MatchArm *));
    return e;
}

/**
 * @brief The value expression of a `match` arm written in **value position**.
 *
 * A value arm's body is a block with exactly one expression statement; anything else is a statement
 * arm and has no value.
 *
 * @param arm  The arm to read.
 * @return     The arm's value expression; NULL when the arm is a statement-style body.
 */
Expr *matchArmValue(const MatchArm *arm) {
    if (!arm || !arm->body) return NULL;
    if (arm->body->kind != ST_BLOCK) return NULL;
    if (arm->body->u.block.stmts.len != 1) return NULL;
    Stmt *st = *(Stmt **)vecAt((Vec *)&arm->body->u.block.stmts, 0);
    if (!st || st->kind != ST_EXPR) return NULL;
    return st->u.expr.expr;
}


/**
 * @brief Build a local variable declaration (`let`/`var x: ann = init`).
 *
 * The type annotation may be `NULL` (inferred from the initializer), giving the same shape as
 * a declaration the parser produced. Temporaries the compiler creates itself (the early
 * unwrapping of a value-position `?`, and so on) go through here, so `u.var` is not written
 * outside the builder.
 *
 * @param a     Arena to allocate from.
 * @param name  Variable name; must live at least as long as this module.
 * @param ann   Type annotation; may be `NULL`.
 * @param init  Initializer; may be `NULL` (`var x: T`).
 * @param mut   `true` = `var`, `false` = `let`.
 * @param line  Line number.
 * @return      The new declaration statement.
 */
Stmt *stmtVarNew(Arena *a, const char *name, Type *ann, Expr *init, bool mut, int line) {
    Stmt *s = stmtNew(a, ST_VAR, line);
    s->u.var.name = name;
    s->u.var.ann  = ann;
    s->u.var.init = init;
    s->u.var.mut  = mut;
    return s;
}
/**
 * @brief Build an assignment statement (`target = value`; an empty `op` is a plain
 * assignment).
 *
 * @param a       Arena to allocate from.
 * @param target  Assignment target.
 * @param value   Right-hand side.
 * @param op      The compound assignment's operator text (such as `"+="`); `NULL` for a plain
 *                assignment.
 * @param line    Source line attached to the node.
 * @return        The new `ST_ASSIGN` node; `opExpr` is left for the checker.
 */
Stmt *stmtAssignNew(Arena *a, Expr *target, Expr *value, const char *op, int line) {
    Stmt *s = stmtNew(a, ST_ASSIGN, line);
    s->u.assign.target = target;
    s->u.assign.value  = value;
    s->u.assign.op     = op;
    s->u.assign.opExpr = NULL;
    return s;
}
/**
 * @brief Replace an assignment statement's right-hand side and operator (used by lowering
 * rewrites).
 *
 * @param s      The assignment statement (`ST_ASSIGN`).
 * @param value  The new right-hand side.
 * @param op     The new compound operator; NULL for a plain `=`.
 */
void stmtAssignSetValue(Stmt *s, Expr *value, const char *op) {
    if (!s || s->kind != ST_ASSIGN) return;
    s->u.assign.value = value;
    s->u.assign.op = op;
}


/**
 * @brief Build a `trap(msg)` statement.
 *
 * @param a     Arena to allocate from.
 * @param msg   Message expression.
 * @param line  Source line attached to the node.
 * @return      The new `ST_TRAP` node.
 */
Stmt *stmtTrapNew(Arena *a, Expr *msg, int line) {
    Stmt *s = stmtNew(a, ST_TRAP, line);
    s->u.trap_.explanation = msg;
    return s;
}

/**
 * @brief Build an `if cond { thenBody } else { elseBody }` statement.
 *
 * @param a         Arena to allocate from.
 * @param cond      Condition expression.
 * @param thenBody  Statements run when the condition holds.
 * @param elseBody  Statements run when it does not; NULL means there is no `else`.
 * @param line      Source line attached to the node.
 * @return          The new `ST_IF` node.
 */
Stmt *stmtIfNew(Arena *a, Expr *cond, Stmt *thenBody, Stmt *elseBody, int line) {
    Stmt *s = stmtNew(a, ST_IF, line);
    s->u.ifs.cond     = cond;
    s->u.ifs.thenBody = thenBody;
    s->u.ifs.elseBody = elseBody;
    return s;
}

/**
 * @brief Build the desugared block of a `for var in 0..hi { body }` (used by lowering of
 * whole-array expressions).
 *
 * The shape matches the parser's range `for`: `[loop variable declaration, upper bound
 * declaration, while]`, where the `while` body is `[body, step]` with `forStep` attached.
 * The checker's range-variable widening and the `par` lowering both recognise this shape.
 *
 * @param a     Arena to allocate from.
 * @param var   Loop variable name.
 * @param hi    Upper bound expression (half-open range).
 * @param body  Loop body (a block).
 * @param line  Source line attached to the node.
 * @return      The outer block statement.
 */
Stmt *stmtRangeForNew(Arena *a, const char *var, Expr *hi, Stmt *body, int line) {
    Stmt *decl = stmtNew(a, ST_VAR, line);
    decl->u.var.name      = var;
    decl->u.var.ann       = NULL;
    decl->u.var.init      = exprIntNew(a, 0, line);
    decl->u.var.mut       = true;      /* the loop itself writes it */
    decl->u.var.overwrite = false;

    Stmt *hiDecl = stmtNew(a, ST_VAR, line);
    hiDecl->u.var.name      = "__extc_hi";
    hiDecl->u.var.ann       = NULL;
    hiDecl->u.var.init      = hi;
    hiDecl->u.var.mut       = false;
    hiDecl->u.var.overwrite = false;

    Expr *cond = exprBinNew(a, "<", exprIdent(a, var, line), exprIdent(a, "__extc_hi", line), line);
    Stmt *step = stmtAssignNew(a, exprIdent(a, var, line), exprIntNew(a, 1, line), "+=", line);

    Stmt *loopBody = stmtNew(a, ST_BLOCK, line);
    vecInit(&loopBody->u.block.stmts, a, sizeof(Stmt *));
    *(Stmt **)vecPush(&loopBody->u.block.stmts) = body;
    *(Stmt **)vecPush(&loopBody->u.block.stmts) = step;
    loopBody->forStep = step;          /* label target for `continue` */

    Stmt *w = stmtNew(a, ST_WHILE, line);
    w->u.whiles.cond = cond;
    w->u.whiles.body = loopBody;

    Stmt *outer = stmtNew(a, ST_BLOCK, line);
    vecInit(&outer->u.block.stmts, a, sizeof(Stmt *));
    *(Stmt **)vecPush(&outer->u.block.stmts) = decl;
    *(Stmt **)vecPush(&outer->u.block.stmts) = hiDecl;
    *(Stmt **)vecPush(&outer->u.block.stmts) = w;
    return outer;
}

/* ---------------------------------------------------------------- walking */

/**
 * @brief Call the expression callback on one subexpression; no callback or a NULL
 * subexpression counts as passing.
 *
 * @param v  The callback and its context.
 * @param e  Subexpression to visit; NULL, or no expression callback set, returns `true`
 *           directly.
 * @return   The callback's result; `false` stops the whole walk.
 */
static bool visitExpr(const AstVisit *v, Expr *e) {
    if (!e || !v->expr) return true;
    return v->expr(v->ctx, e);
}
/**
 * @brief Call the statement callback on one substatement; with no statement callback set it
 * keeps going down into that node's children.
 *
 * @param v  The callback and its context.
 * @param s  Substation to visit; NULL returns `true` directly.
 * @return   The callback's result; `false` stops the whole walk.
 */
static bool visitStmt(const AstVisit *v, Stmt *s) {
    if (!s) return true;
    if (v->stmt) return v->stmt(v->ctx, s);
    return astWalkStmtChildren(s, v);
}
/** @brief Static arm selectors and their lexical bodies are both syntax. */
static bool visitArm(const AstVisit *v, MatchArm *arm) {
    CtControl *g = arm->generator;
    return (!g || (visitExpr(v, g->sequence) && visitExpr(v, g->end))) && visitStmt(v, arm->body);
}

/**
 * @brief Call the expression callback on every element of an expression vector, in order.
 *
 * @param v   The callback and its context.
 * @param xs  Expression vector (`Expr *` elements).
 * @return    `true` when everything was visited; `false` as soon as some callback returns
 *            `false`.
 */
static bool visitExprList(const AstVisit *v, Vec *xs) {
    for (size_t i = 0; i < xs->len; i++)
        if (!visitExpr(v, *(Expr **)vecAt(xs, i))) return false;
    return true;
}

/**
 * @brief Visit the direct children of expression `e`.
 *
 * The callback visits a **child** and never the node it was called for; returning false from
 * the callback stops the whole walk. With no expression callback set it returns `true`
 * immediately (skipped).
 *
 * @param e  Expression to walk; NULL returns `true` directly.
 * @param v  The callbacks and their context.
 * @return   `true` when the walk completed; `false` when a callback returned false.
 */
/*@@all-kinds*/   bool astWalkExprChildren(Expr *e, const AstVisit *v) {
    if (!e) return true;
    switch (e->kind) {
    /* two children */
    case EX_BIN:      return visitExpr(v, e->u.bin.left) && visitExpr(v, e->u.bin.right);
    case EX_INDEX:    return visitExpr(v, e->u.index.obj) && visitExpr(v, e->u.index.index);
    case EX_COALESCE: return visitExpr(v, e->u.coalesce.main) &&
                             visitExpr(v, e->u.coalesce.fallback);
    /* The scrutinee, then every arm's body: the bodies are the arms the statement form
     * walks too, so what counts as a read is the same in both forms. */
    case EX_BLOCK: return visitStmt(v, e->u.block_.body) && visitExpr(v, e->u.block_.tail);
    case EX_IF: return visitExpr(v, e->u.if_.cond) && visitExpr(v, e->u.if_.thenValue) && visitExpr(v, e->u.if_.elseValue);
    case EX_MATCH:
        if (!visitExpr(v, e->u.match_.scrutinee)) return false;
        for (size_t i = 0; i < e->u.match_.arms.len; i++)
            if (!visitArm(v, *(MatchArm **)vecAt(&e->u.match_.arms, i))) return false;
        return true;
    /* one child */
    case EX_UN:    return visitExpr(v, e->u.un.operand);
    case EX_SPLICE:
        return visitExpr(v, e->u.splice.control->sequence) &&
               visitExpr(v, e->u.splice.control->end) && visitExpr(v, e->u.splice.value);
    case EX_REF:   return visitExpr(v, e->u.ref.operand);
    case EX_DEREF: return visitExpr(v, e->u.deref.operand);
    case EX_SIGN:  return visitExpr(v, e->u.sign.operand);
    case EX_CONV:  return visitExpr(v, e->u.conv.operand);
    case EX_TRY:   return visitExpr(v, e->u.try_.operand);
    case EX_FIELD: return visitExpr(v, e->u.field.obj);
    case EX_NEW:   return visitExpr(v, e->u.new_.count);
    case EX_DYN:   return visitExpr(v, e->u.dynv.payload);
    case EX_EXT:   return visitExpr(v, e->u.ext_.call);
    case EX_LAMBDA:   /* the body, plus the env field values: those reads happen where the lambda is written */
        for (size_t i = 0; i < e->u.lambda.inits.len; i++)
            if (!visitExpr(v, (*(FieldInit **)vecAt(&e->u.lambda.inits, i))->value)) return false;
        return visitStmt(v, e->u.lambda.body);
    /* a receiver, or a list */
    case EX_METHOD:  return visitExpr(v, e->u.method.recv) && visitExprList(v, &e->u.method.args);
    /* A call reads its callee first. For callbacks such as `table.invoke(x)`,
     * that expression may contain the only use of the table. Walkers that
     * distinguish direct function names handle those calls themselves. */
    case EX_CALL:
        return visitExpr(v, e->u.call.callee) && visitExprList(v, &e->u.call.args);
    case EX_ASSOC:   return visitExprList(v, &e->u.assoc.args);
    case EX_GENCALL: return visitExprList(v, &e->u.gencall.args);
    case EX_ENUMVAL: return visitExprList(v, &e->u.enumval.args);
    case EX_ARRAYLIT:return visitExprList(v, &e->u.arraylit.elems);
    case EX_SLICE:   return visitExpr(v, e->u.slice.obj) && visitExpr(v, e->u.slice.lo) &&
                            visitExpr(v, e->u.slice.hi);
    case EX_STRUCTLIT:
        for (size_t i = 0; i < e->u.lit.inits.len; i++)
            if (!visitExpr(v, (*(FieldInit **)vecAt(&e->u.lit.inits, i))->value)) return false;
        return true;
    /* no children */
    case EX_WIDE_INT: case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STR: case EX_IDENT: case EX_NULL:
        return true;
    }
    return true;
}

/**
 * @brief Visit the direct children of statement `s`.
 *
 * Same convention as `astWalkExprChildren`: the callback visits a child, and returning false
 * stops the whole walk. With no statement callback set it keeps going down into the node's
 * children.
 *
 * @param s  Statement to walk; NULL returns `true` directly.
 * @param v  The callbacks and their context.
 * @return   `true` when the walk completed; `false` when a callback returned false.
 */
/*@@all-kinds*/   bool astWalkStmtChildren(Stmt *s, const AstVisit *v) {
    if (!s) return true;
    if (s->control && (!visitExpr(v, s->control->sequence) || !visitExpr(v, s->control->end) ||
                       !visitExprList(v, &s->control->message))) return false;
    switch (s->kind) {
    case ST_VAR:    return visitExpr(v, s->u.var.init);
    case ST_ASSIGN: return visitExpr(v, s->u.assign.target) && visitExpr(v, s->u.assign.value);
    case ST_RETURN: return visitExpr(v, s->u.ret.value);
    case ST_YIELD:  return visitExpr(v, s->u.yield_.value);
    case ST_TRAP:   return visitExpr(v, s->u.trap_.explanation);
    case ST_DROP:   return visitExpr(v, s->u.drop_.target);
    /* `d.run { … }`: the block is the domain's body, so both children are walked. */
    case ST_DOMAIN: return visitExpr(v, s->u.domain_.callee) && visitStmt(v, s->u.domain_.body);
    case ST_NURSERY: return visitStmt(v, s->u.nursery_.body);
    case ST_EXPR:   return visitExpr(v, s->u.expr.expr);
    case ST_IF:     return visitExpr(v, s->u.ifs.cond) &&
                           visitStmt(v, s->u.ifs.thenBody) && visitStmt(v, s->u.ifs.elseBody);
    case ST_WHILE:  return visitExpr(v, s->u.whiles.cond) && visitStmt(v, s->u.whiles.body);
    case ST_BLOCK:
        for (size_t i = 0; i < s->u.block.stmts.len; i++)
            if (!visitStmt(v, *(Stmt **)vecAt(&s->u.block.stmts, i))) return false;
        return true;
    case ST_MATCH:
        if (!visitExpr(v, s->u.match.scrutinee)) return false;
        for (size_t i = 0; i < s->u.match.arms.len; i++)
            if (!visitArm(v, *(MatchArm **)vecAt(&s->u.match.arms, i))) return false;
        return true;
    case ST_BREAK: case ST_CONTINUE: return true;   /* no children */
    }
    return true;
}

/**
 * @brief Build a second struct definition that shares `src`'s fields and methods under another name.
 *
 * @param a     Arena to allocate from.
 * @param src   The struct to copy.
 * @param name  The C name, also used as the source name, of the copy.
 * @return      The copy.
 */
StructDef *structDefNamedCopy(Arena *a, const StructDef *src, const char *name) {
    StructDef *out = arenaAllocZero(a, sizeof *out);
    *out = *src;
    out->name = name;
    out->srcName = name;
    return out;
}

/**
 * @brief Build a parameter that carries `src`'s identity but another type.
 *
 * @param a     Arena to allocate from.
 * @param src   The parameter to copy.
 * @param type  The type of the copy.
 * @return      The copy.
 */
Param *paramWithType(Arena *a, const Param *src, Type *type) {
    Param *out = arenaAllocZero(a, sizeof *out);
    *out = *src;
    out->type = type;
    return out;
}

/**
 * @brief Build a fresh parameter node.
 *
 * @param a     Arena to allocate from.
 * @param name  Source name; also used as the emitted name.
 * @param type  Parameter type.
 * @param line  Line the parameter is attributed to.
 * @return      The new parameter.
 */
Param *paramNew(Arena *a, const char *name, Type *type, int line) {
    Param *out = arenaAllocZero(a, sizeof *out);
    out->name = name;
    out->cname = name;
    out->type = type;
    out->line = line;
    return out;
}

/** @brief A template owns its list storage. The clone may be rewritten by name
 * resolution and type checking without changing its siblings. */
static Vec expandedList(AstExpansion *x, Vec *items, bool types) {
    Vec result;
    vecInit(&result, x->arena, sizeof(void *));
    for (size_t i = 0; i < items->len; i++) {
        void *item = *(void **)vecAt(items, i);
        if (!types && x->generateItems && item && ((Expr *)item)->kind == EX_SPLICE) {
            x->generateItems(x->ctx, item, false, &result);
            continue;
        }
        *(void **)vecPush(&result) = types ? (void *)astExpandType(x, item) : (void *)astExpandExpr(x, item);
    }
    return result;
}

/** @brief Expand call arguments, including zero or more generated values. */
Vec astExpandArguments(AstExpansion *x, Vec *args) {
    return expandedList(x, args, false);
}

/** @brief Substitute type syntax and leave interned nominal identities intact. */
Type *astExpandType(AstExpansion *x, Type *source) {
    if (!source) return NULL;
    Type *replacement = x->mapType ? x->mapType(x->ctx, source) : NULL;
    if (replacement) return replacement;
    if (source->kind != TY_UNRESOLVED && source->kind != TY_ARRAY &&
        source->kind != TY_REF && source->kind != TY_FN) return source;
    Type *t = arenaAlloc(x->arena, sizeof *t);
    *t = *source;
    if (t->kind == TY_ARRAY && t->bound) {
        ArrayBound *bound = arenaAlloc(x->arena, sizeof *bound);
        *bound = *t->bound;
        bound->expr = astExpandExpr(x, bound->expr);
        t->bound = bound;
    }
    t->inner = astExpandType(x, t->inner);
    t->ret = astExpandType(x, t->ret);
    t->targs = expandedList(x, &t->targs, true);
    t->params = expandedList(x, &t->params, true);
    return t;
}

/** @brief Duplicate each field initializer as well as its value expression. */
static Vec expandedFields(AstExpansion *x, Vec *items) {
    Vec fields;
    vecInit(&fields, x->arena, sizeof(FieldInit *));
    for (size_t j = 0; j < items->len; j++) {
        FieldInit *source = *(FieldInit **)vecAt(items, j);
        if (x->generateItems && source->value && source->value->kind == EX_SPLICE) {
            x->generateItems(x->ctx, source->value, true, &fields);
            continue;
        }
        FieldInit *f = arenaAlloc(x->arena, sizeof *f);
        *f = *source;
        f->value = astExpandExpr(x, f->value);
        *(FieldInit **)vecPush(&fields) = f;
    }
    return fields;
}

/** @brief Each variant gets a separate name per payload position. Its
 * enclosing pattern remains the sole source of typed access to that value. */
MatchArm *astGeneratedArm(Arena *arena, MatchArm *source, Type *owner, Variant *v,
                          size_t id, int64_t key, Expr *exact) {
    MatchArm *arm = arenaAllocZero(arena, sizeof *arm);
    arm->line = source->constant ? source->constant->line : source->line;
    arm->nameSpan = source->constant ? source->constant->span : source->nameSpan;
    vecInit(&arm->binds, arena, sizeof(const char *));
    if (v) {
        arm->generatedOwner = owner;
        arm->variant = v->name;
        for (size_t j = 0; j < v->types.len; j++)
            *(const char **)vecPush(&arm->binds) = arenaPrintf(arena, "_$payload%zu_%zu", id, j);
    } else if (exact) {
        arm->nameSpan = exact->span;
        arm->variant = exact->kind == EX_STR ? exact->u.str.text : (exact->u.bval ? "true" : "false");
        vecInit(&arm->patterns, arena, sizeof(PatternAtom));
        *(PatternAtom *)vecPush(&arm->patterns) = (PatternAtom){
            .lo = {.value = exact, .span = exact->span}};
    } else {
        arm->variant = arenaPrintf(arena, "%lld", (long long)key);
        vecInit(&arm->patterns, arena, sizeof(PatternAtom));
        uint64_t magnitude = key < 0 ? 0 - (uint64_t)key : (uint64_t)key;
        Expr *value = exprIntNew(arena, (int64_t)magnitude, arm->line);
        value->span = arm->nameSpan;
        *(PatternAtom *)vecPush(&arm->patterns) = (PatternAtom){
            .lo = {.negative = key < 0, .value = value, .span = arm->nameSpan}};
    }
    return arm;
}

/** @brief Bindings receive checked names, so their vector belongs to the instance too. */
static Vec expandedArms(AstExpansion *x, Vec *items) {
    Vec arms;
    vecInit(&arms, x->arena, sizeof(MatchArm *));
    for (size_t j = 0; j < items->len; j++) {
        MatchArm *source = *(MatchArm **)vecAt(items, j);
        if (source->generator && x->generateArms) {
            x->generateArms(x->ctx, source, &arms);
            continue;
        }
        MatchArm *arm = arenaAlloc(x->arena, sizeof *arm);
        *arm = *source;
        vecInit(&arm->binds, x->arena, sizeof(const char *));
        for (size_t k = 0; k < source->binds.len; k++)
            *(const char **)vecPush(&arm->binds) = *(const char **)vecAt(&source->binds, k);
        if (arm->constant) arm->constant = astExpandExpr(x, arm->constant);
        if (arm->patterns.len) {
            Vec source = arm->patterns;
            vecInit(&arm->patterns, x->arena, sizeof(PatternAtom));
            for (size_t k = 0; k < source.len; k++) {
                PatternAtom atom = *(PatternAtom *)vecAt(&source, k);
                atom.lo.value = astExpandExpr(x, atom.lo.value);
                atom.hi.value = astExpandExpr(x, atom.hi.value);
                *(PatternAtom *)vecPush(&arm->patterns) = atom;
            }
        }
        size_t saved = x->bindings ? x->bindings->len : 0;
        if (x->bindings) for (size_t k = 0; k < arm->binds.len; k++)
            *(const char **)vecPush(x->bindings) = *(const char **)vecAt(&arm->binds, k);
        arm->body = astExpandStmt(x, arm->body);
        if (x->bindings) x->bindings->len = saved;
        *(MatchArm **)vecPush(&arms) = arm;
    }
    return arms;
}

/** @brief A fragment may depend on its own static index, or never be invoked.
 * Substitute the surrounding instance now, but let the fragment select
 * its control flow only when its own arguments have been bound. */
static Stmt *copyFragmentControl(AstExpansion *x, Stmt *source) {
    CtControl *control = arenaAlloc(x->arena, sizeof *control);
    *control = *source->control;
    control->sequence = astExpandExpr(x, control->sequence);
    control->end = astExpandExpr(x, control->end);
    control->message = astExpandArguments(x, &control->message);
    size_t mark = x->bindings->len;
    if (control->binding) *(const char **)vecPush(x->bindings) = control->binding;
    Stmt plain = *source;
    plain.control = NULL;
    Stmt *copy = astExpandStmt(x, &plain);
    x->bindings->len = mark;
    copy->control = control;
    return copy;
}

/** @brief Expand one expression into a fresh checking context. */
Expr *astExpandExpr(AstExpansion *x, Expr *source) {
    if (!source) return NULL;
    Expr *e = x->expr ? x->expr(x->ctx, source) : NULL;
    if (e) return e;
    e = arenaAlloc(x->arena, sizeof *e);
    *e = *source;
    if (e->kind == EX_IDENT && e->typeArg) e->typeArg = astExpandType(x, e->typeArg);
    MacroCheck **dst = &e->macroChecks;
    for (MacroCheck *m = source->macroChecks; m; m = m->next) {
        *dst = arenaAllocZero(x->arena, sizeof **dst);
        (*dst)->sameAs = m->sameAs;
        (*dst)->actualName = m->actualName;
        (*dst)->expected = astExpandType(x, m->expected);
        dst = &(*dst)->next;
    }
    e->spawnBlock = astExpandStmt(x, source->spawnBlock);
    if (x->copied) x->copied(x->ctx, source, e);
    /*@@all-kinds*/
    switch (e->kind) {
    case EX_SPLICE: {
        CtControl *control = arenaAlloc(x->arena, sizeof *control);
        *control = *source->u.splice.control;
        control->sequence = astExpandExpr(x, control->sequence);
        control->end = astExpandExpr(x, control->end);
        e->u.splice.control = control;
        e->u.splice.value = astExpandExpr(x, e->u.splice.value);
        break;
    }
    case EX_WIDE_INT: case EX_INT: case EX_BOOL: case EX_FLOAT: case EX_STR: case EX_NULL: case EX_IDENT: break;
    case EX_BIN:
        e->u.bin.left = astExpandExpr(x, e->u.bin.left);
        e->u.bin.right = astExpandExpr(x, e->u.bin.right);
        break;
    case EX_UN: e->u.un.operand = astExpandExpr(x, e->u.un.operand); break;
    case EX_REF: e->u.ref.operand = astExpandExpr(x, e->u.ref.operand); break;
    case EX_DEREF: e->u.deref.operand = astExpandExpr(x, e->u.deref.operand); break;
    case EX_SIGN: e->u.sign.operand = astExpandExpr(x, e->u.sign.operand); break;
    case EX_TRY: e->u.try_.operand = astExpandExpr(x, e->u.try_.operand); break;
    case EX_EXT: e->u.ext_.call = astExpandExpr(x, e->u.ext_.call); break;
    case EX_DYN: e->u.dynv.payload = astExpandExpr(x, e->u.dynv.payload); break;
    case EX_FIELD: e->u.field.obj = astExpandExpr(x, e->u.field.obj); break;
    case EX_INDEX:
        e->u.index.obj = astExpandExpr(x, e->u.index.obj);
        e->u.index.index = astExpandExpr(x, e->u.index.index);
        break;
    case EX_SLICE:
        e->u.slice.obj = astExpandExpr(x, e->u.slice.obj);
        e->u.slice.lo = astExpandExpr(x, e->u.slice.lo);
        e->u.slice.hi = astExpandExpr(x, e->u.slice.hi);
        break;
    case EX_COALESCE:
        e->u.coalesce.main = astExpandExpr(x, e->u.coalesce.main);
        e->u.coalesce.fallback = astExpandExpr(x, e->u.coalesce.fallback);
        break;
    case EX_NEW:
        e->u.new_.type = astExpandType(x, e->u.new_.type);
        e->u.new_.count = astExpandExpr(x, e->u.new_.count);
        break;
    case EX_CONV:
        e->u.conv.type = astExpandType(x, e->u.conv.type);
        e->u.conv.operand = astExpandExpr(x, e->u.conv.operand);
        break;
    case EX_STRUCTLIT: {
        size_t before = e->u.lit.inits.len;
        e->u.lit.inits = expandedFields(x, &e->u.lit.inits);
        if (e->tupleLiteral && e->u.lit.inits.len != before) {
            size_t n = e->u.lit.inits.len;
            e->tupleLiteral = n != 0;
            e->u.lit.name = n ? arenaPrintf(x->arena, "__extc_tuple%zu", n) : "unit";
            for (size_t j = 0; j < n; ++j) {
                FieldInit *field = *(FieldInit **)vecAt(&e->u.lit.inits, j);
                field->name = arenaPrintf(x->arena, "_%zu", j + 1);
            }
        }
        break;
    }
    case EX_ARRAYLIT: e->u.arraylit.elems = expandedList(x, &e->u.arraylit.elems, false); break;
    case EX_CALL:
        e->u.call.callee = astExpandExpr(x, e->u.call.callee);
        e->u.call.args = expandedList(x, &e->u.call.args, false);
        break;
    case EX_METHOD:
        e->u.method.recv = astExpandExpr(x, e->u.method.recv);
        e->u.method.args = expandedList(x, &e->u.method.args, false);
        break;
    case EX_ASSOC:
        e->u.assoc.targs = expandedList(x, &e->u.assoc.targs, true);
        e->u.assoc.args = expandedList(x, &e->u.assoc.args, false);
        break;
    case EX_GENCALL:
        e->u.gencall.targs = expandedList(x, &e->u.gencall.targs, true);
        e->u.gencall.args = expandedList(x, &e->u.gencall.args, false);
        break;
    case EX_ENUMVAL: e->u.enumval.args = expandedList(x, &e->u.enumval.args, false); break;
    case EX_MATCH:
        e->u.match_.scrutinee = astExpandExpr(x, e->u.match_.scrutinee);
        e->u.match_.arms = expandedArms(x, &e->u.match_.arms);
        break;
    case EX_BLOCK:
        e->u.block_.body = astExpandStmt(x, e->u.block_.body);
        if (x->bindings && e->u.block_.body && e->u.block_.body->kind == ST_BLOCK) {
            Vec *items = &e->u.block_.body->u.block.stmts;
            size_t saved = x->bindings->len;
            for (size_t k = 0; k < items->len; k++) {
                Stmt *item = *(Stmt **)vecAt(items, k);
                if (item->kind == ST_VAR) *(const char **)vecPush(x->bindings) = item->u.var.name;
            }
            e->u.block_.tail = astExpandExpr(x, e->u.block_.tail);
            x->bindings->len = saved;
        } else e->u.block_.tail = astExpandExpr(x, e->u.block_.tail);
        break;
    case EX_IF:
        e->u.if_.cond = astExpandExpr(x, e->u.if_.cond);
        e->u.if_.thenValue = astExpandExpr(x, e->u.if_.thenValue);
        e->u.if_.elseValue = astExpandExpr(x, e->u.if_.elseValue);
        break;
    case EX_LAMBDA: {
        size_t saved = x->bindings ? x->bindings->len : 0;
        Vec params;
        vecInit(&params, x->arena, sizeof(Param *));
        for (size_t k = 0; k < e->u.lambda.params.len; k++) {
            Param *p = arenaAlloc(x->arena, sizeof *p);
            *p = **(Param **)vecAt(&e->u.lambda.params, k);
            p->type = astExpandType(x, p->type);
            *(Param **)vecPush(&params) = p;
            if (x->bindings) *(const char **)vecPush(x->bindings) = p->name;
        }
        e->u.lambda.params = params;
        e->u.lambda.ret = astExpandType(x, e->u.lambda.ret);
        bool outer = x->fragment;
        if (e->macroLiteral && x->deferFragments) x->fragment = true;
        e->u.lambda.body = astExpandStmt(x, e->u.lambda.body);
        x->fragment = outer;
        if (x->bindings) x->bindings->len = saved;
        e->u.lambda.inits = expandedFields(x, &e->u.lambda.inits);
        break;
    }
    }
    return e;
}

/** @brief Expand a template statement into independently checked syntax. */
Stmt *astExpandStmt(AstExpansion *x, Stmt *source) {
    if (!source) return NULL;
    if (x->fragment && source->control) return copyFragmentControl(x, source);
    Stmt *s = x->stmt ? x->stmt(x->ctx, source) : NULL;
    if (s) return s;
    s = arenaAlloc(x->arena, sizeof *s);
    *s = *source;
    s->control = NULL;
    s->forStep = NULL;
    /*@@all-kinds*/
    switch (s->kind) {
    case ST_BREAK: case ST_CONTINUE: break;
    case ST_EXPR: s->u.expr.expr = astExpandExpr(x, s->u.expr.expr); break;
    case ST_RETURN: s->u.ret.value = astExpandExpr(x, s->u.ret.value); break;
    case ST_TRAP: s->u.trap_.explanation = astExpandExpr(x, s->u.trap_.explanation); break;
    case ST_DROP: s->u.drop_.target = astExpandExpr(x, s->u.drop_.target); break;
    case ST_YIELD:
        s->u.yield_.value = astExpandExpr(x, s->u.yield_.value);
        s->u.yield_.bindAnn = astExpandType(x, s->u.yield_.bindAnn);
        break;
    case ST_VAR:
        s->u.var.ann = astExpandType(x, s->u.var.ann);
        s->u.var.init = astExpandExpr(x, s->u.var.init);
        break;
    case ST_ASSIGN:
        s->u.assign.target = astExpandExpr(x, s->u.assign.target);
        s->u.assign.value = astExpandExpr(x, s->u.assign.value);
        s->u.assign.opExpr = astExpandExpr(x, s->u.assign.opExpr);
        break;
    case ST_IF:
        s->u.ifs.cond = astExpandExpr(x, s->u.ifs.cond);
        s->u.ifs.thenBody = astExpandStmt(x, s->u.ifs.thenBody);
        s->u.ifs.elseBody = astExpandStmt(x, s->u.ifs.elseBody);
        break;
    case ST_WHILE:
        s->u.whiles.cond = astExpandExpr(x, s->u.whiles.cond);
        s->u.whiles.body = astExpandStmt(x, s->u.whiles.body);
        break;
    case ST_BLOCK: {
        size_t saved = x->bindings ? x->bindings->len : 0;
        vecInit(&s->u.block.stmts, x->arena, sizeof(Stmt *));
        for (size_t k = 0; k < source->u.block.stmts.len; k++) {
            Stmt *item = *(Stmt **)vecAt(&source->u.block.stmts, k);
            Stmt *copy = astExpandStmt(x, item);
            *(Stmt **)vecPush(&s->u.block.stmts) = copy;
            if (item == source->forStep) s->forStep = copy;
            if (x->bindings && item->kind == ST_VAR)
                *(const char **)vecPush(x->bindings) = item->u.var.name;
            if (x->bindings && item->kind == ST_YIELD && item->u.yield_.declares)
                *(const char **)vecPush(x->bindings) = item->u.yield_.bind;
        }
        if (source->forStep && !s->forStep) s->forStep = astExpandStmt(x, source->forStep);
        if (x->bindings) x->bindings->len = saved;
        break;
    }
    case ST_MATCH:
        s->u.match.scrutinee = astExpandExpr(x, s->u.match.scrutinee);
        s->u.match.arms = expandedArms(x, &s->u.match.arms);
        break;
    case ST_DOMAIN:
        s->u.domain_.callee = astExpandExpr(x, s->u.domain_.callee);
        s->u.domain_.body = astExpandStmt(x, s->u.domain_.body);
        break;
    case ST_NURSERY: s->u.nursery_.body = astExpandStmt(x, s->u.nursery_.body); break;
    }
    return s;
}

/** @brief A type argument cannot stand in for an ordinary value. */
Expr *exprTypeArg(Arena *a, const char *name, Type *t, int line) {
    Expr *e = exprIdent(a, name, line);
    e->typeArg = t;
    return e;
}

/** @brief A negative number is a unary expression. A literal whose high bit
 * is set would be an unsigned value. Keep the declared width even for zero. */
Expr *exprStaticInt(Arena *a, int64_t number, int line) {
    Expr *e = exprNew(a, EX_CONV, line);
    e->u.conv.typeName = "i64";
    if (number == INT64_MIN) {
        e->u.conv.operand = exprBinNew(a, "-", exprStaticInt(a, -INT64_MAX, line), exprIntNew(a, 1, line), line);
    } else {
        Expr *lit = exprIntNew(a, number < 0 ? -number : number, line);
        e->u.conv.operand = number < 0 ? exprUnNew(a, "-", lit, line) : lit;
    }
    return e;
}

/** @brief Retain the user's transfer prefix and a proof obligation on the receiver type. */
Expr *exprProjectedMember(Arena *a, Expr *source, Expr *base, Type *owner, const char *name) {
    Expr *e = exprFieldNew(a, base, name, source->line);
    e->prefix = source->prefix;
    e->projectedMember = true;
    e->typeArg = owner;
    return e;
}

/** @brief Keep the cursor spelling for diagnostics. The unforgeable local
 * binding is the sole identity used by name resolution and MIR. */
Expr *exprProjectedPayload(Arena *a, Expr *source, const char *binding) {
    Expr *e = exprIdent(a, binding, source->line);
    e->u.ident.srcName = arenaPrintf(a, "%s.value", source->u.field.obj->u.ident.name);
    e->projectedMember = true;
    return e;
}

/** @brief Form the sole root of a selector with all its arguments already bound. */
Expr *astSelectorCall(Arena *a, FuncDef *fn) {
    Expr *call = exprCallNew(a, exprIdent(a, fn->name, fn->line), fn->line);
    call->type = fn->ret;
    return call;
}

/** @brief Build an ordinary closed computation with a numeric return type. */
FuncDef *astTypeSelector(Arena *arena, FuncDef *f, Vec *args, Type *ret) {
    FuncDef *code = arenaAlloc(arena, sizeof *code);
    *code = *f;
    code->isComptime = false;
    code->stagedBody = false;
    code->typeParams.len = 0;
    code->buildParams.len = 0;
    code->constParams.len = 0;
    code->targs = *args;
    code->ret = ret;
    /* Do not share analysis results across selected bodies. */
    vecInit(&code->callees, arena, sizeof(FuncDef *));
    return code;
}

/** @brief The count is part of the immutable transfer format. */
static Expr *fieldCount(Arena *a, int line) {
    return exprIndexNew(a, exprIdent(a, "$fields", line), exprIntNew(a, 0, line), line);
}

/** @brief Append a one-based ordinal. Array bounds cover accidental repeated yields. */
Stmt *astFieldYield(Arena *a, size_t index, int line) {
    Stmt *block = stmtNew(a, ST_BLOCK, line);
    Vec *body = &block->u.block.stmts;
    vecInit(body, a, sizeof(Stmt *));
    Expr *next = exprBinNew(a, "+", fieldCount(a, line), exprIntNew(a, 1, line), line);
    *(Stmt **)vecPush(body) = stmtAssignNew(a, fieldCount(a, line), next, NULL, line);
    Expr *at = exprIndexNew(a, exprIdent(a, "$fields", line), fieldCount(a, line), line);
    *(Stmt **)vecPush(body) = stmtAssignNew(a, at, exprStaticInt(a, (int64_t)index + 1, line), NULL, line);
    return block;
}

/** @brief Keep selector storage local, zero-initialized and inaccessible to source code. */
Stmt *astFieldResult(Arena *a, Stmt *body, Type *array) {
    int line = body->line;
    Stmt *block = stmtNew(a, ST_BLOCK, line);
    Vec *seq = &block->u.block.stmts;
    vecInit(seq, a, sizeof(Stmt *));
    *(Stmt **)vecPush(seq) = stmtVarNew(a, "$fields", array, NULL, true, line);
    *(Stmt **)vecPush(seq) = body;
    Stmt *ret = stmtNew(a, ST_RETURN, line);
    ret->u.ret.value = exprIdent(a, "$fields", line);
    *(Stmt **)vecPush(seq) = ret;
    return block;
}

/** @brief Record a resolved scalar parent without rewriting the parsed name. */
TypeDef *astScalarChild(Arena *a, const TypeDef *src, const TypeDef *parent, Type *base) {
    TypeDef *td = arenaAlloc(a, sizeof *td);
    *td = *src;
    td->scalarName = parent ? parent->scalarName : base->name;
    td->derivationDepth = parent ? parent->derivationDepth + 1 : 1;
    if (!parent || base != src->representation) td->aliasParent = src->representation;
    td->representation = parent ? base : NULL;
    td->type = NULL;
    return td;
}

/** @brief Create a field whose type may be resolved later for a closure capture. */
FieldDef *astField(Arena *a, const char *name, int line, Type *type) {
    FieldDef *field = arenaAllocZero(a, sizeof *field);
    field->name = name;
    field->type = type;
    field->line = line;
    return field;
}

/** @brief Keep the payload types in declaration order for a generated variant. */
Variant *astVariant(Arena *a, const char *name, int line, Vec items) {
    Variant *v = arenaAllocZero(a, sizeof *v);
    v->name = name;
    v->line = line;
    v->types = items;
    return v;
}

TypeDef *astGeneratedSum(Arena *a, const char *name, const char *label, int line,
                         const char *module, Ctx *ctx) {
    TypeDef *td = arenaAllocZero(a, sizeof *td);
    td->generated = true;
    td->name = name;
    td->srcName = label;
    td->line = line;
    td->modName = module;
    td->ctx = ctx;
    vecInit(&td->variants, a, sizeof(Variant *));
    vecInit(&td->typeParams, a, sizeof(const char *));
    return td;
}

StructDef *astGeneratedRecord(Arena *a, const char *name, const char *label, int line,
                              const char *module, Ctx *ctx) {
    StructDef *sd = arenaAllocZero(a, sizeof *sd);
    sd->name = name;
    sd->srcName = label;
    sd->line = line;
    sd->modName = module;
    sd->ctx = ctx;
    vecInit(&sd->fields, a, sizeof(FieldDef *));
    vecInit(&sd->methods, a, sizeof(FuncDef *));
    vecInit(&sd->typeParams, a, sizeof(const char *));
    return sd;
}

/** @brief Non-scalar nominal types share the field and resource machinery
 * of a product with one inaccessible member. */
StructDef *astRepresentation(Arena *a, TypeDef *td) {
    StructDef *sd = astGeneratedRecord(a, td->name, td->srcName, td->line, td->modName, td->ctx);
    sd->derived = td;
    sd->isPrivate = td->isPrivate;
    sd->typeParams = td->typeParams;
    sd->bounds = td->bounds;
    FieldDef *field = astField(a, "$repr", td->line, td->representation);
    field->isPrivate = td->sealed;
    *(FieldDef **)vecPush(&sd->fields) = field;
    return sd;
}

/** @brief Write the resolved trait name into either dynamic surface form. */
void exprDynamicName(Expr *e, const char *name) {
    if (e->kind == EX_DYN) e->u.dynv.traitName = name;
    else e->dynTrait = name;
}

/** @brief Set the trait of a parsed implementation before conformance checking. */
void astImplTraitName(ImplDef *im, const char *name) {
    im->traitName = name;
}

/** @brief Preserve the declaration's extension flag when qualifying an inherent target. */
void astImplTarget(ImplDef *im, const char *name, bool qualifiedExtension) {
    im->typeName = name;
    im->isExt |= qualifiedExtension;
}

/** @brief Mark the module in which this expression was written. */
void exprLexicalScope(Expr *e, const char *module) {
    e->originModule = module ? module : "";
}

/** @brief Return a numeric token below an optional minus. Synthesized
 * constants, characters and arithmetic expressions have no token. */
const Expr *exprNumberToken(const Expr *e) {
    if (e && e->kind == EX_UN && !strcmp(e->u.un.op, "-")) e = e->u.un.operand;
    if (!e || (e->kind != EX_INT && e->kind != EX_WIDE_INT && e->kind != EX_FLOAT))
        return NULL;
    return e->u.digits ? e : NULL;
}

/** @brief Carry the span, ownership prefix and lexical authority of a use site into its replacement. */
Expr *exprAtUse(Expr *e, const Expr *use) {
    if (e) {
        e->span = use->span;
        e->prefix = use->prefix;
        e->argLabel = use->argLabel;
        e->originModule = use->originModule;
    }
    return e;
}

void exprBindOwner(Expr *e, Type *t) { e->typeArg = t; }

/** @brief Preserve annotations and fill only missing inputs on this lambda instance. */
void exprBindLambdaInput(Expr *e, size_t index, Type *t) {
    Param *param = *(Param **)vecAt(&e->u.lambda.params, index);
    if (!param->type && t) param->type = t;
}

/** @brief Replace a written list with its parameter bindings while retaining
 * the order in which explicit runtime operands appeared in the source. */
void exprBindArguments(Expr *call, Vec *args, Vec bound, const size_t *order) {
    *args = bound;
    call->argOrder = order;
}

void exprDirectCallee(Expr *e, Expr *id) { e->u.call.callee = id; }

/** @brief Install a resolved identifier while retaining source spelling and scope.
 * Clear the union first because a call can carry vectors at the same offsets. */
void exprResolvedName(Expr *site, const char *name, const char *spelling) {
    site->kind = EX_IDENT;
    memset(&site->u, 0, sizeof site->u);
    site->u.ident.name = name;
    site->u.ident.srcName = spelling;
}

/** @brief Turn a fully specialized function request into a reference to its declaration. */
void exprFunctionValue(Expr *site) {
    const Expr *id = site->u.call.callee;
    site->kind = EX_IDENT;
    memset(&site->u, 0, sizeof site->u);
    site->u.ident = id->u.ident;
}

/** @brief Construct a conversion to the exact target identity without resolving its name again. */
void exprScalarCast(Expr *site, Type *target, Expr *value) {
    site->kind = EX_CONV;
    memset(&site->u, 0, sizeof site->u);
    site->u.conv.typeName = target->name;
    site->u.conv.type = target;
    site->u.conv.operand = value;
}

/** @brief Keep a fallible parse and its success assertion inside one build-time job. */
void exprLiteralCall(Arena *a, Expr *site, Expr *token, Type *target, FuncDef *f, bool fallible) {
    if (site == token) token = exprClone(a, token);
    Expr *call = site;
    if (fallible) {
        call = exprNew(a, EX_ASSOC, site->line);
        call->originModule = site->originModule;
        call->span = site->span;
        memset(&site->u, 0, sizeof site->u);
        site->kind = EX_SIGN;
        site->type = NULL;
        site->u.sign.operand = call;
        site->u.sign.literal = true;
    }
    Vec args;
    vecInit(&args, a, sizeof(Expr *));
    *(Expr **)vecPush(&args) = token;
    exprRetargetAssoc(a, call, target->name, NULL, f->name, &args);
}

/** @brief Construct or project the inaccessible field of a nominal wrapper. */
void exprRepresentation(Arena *a, Expr *site, Expr *value, Type *target, bool extract) {
    memset(&site->u, 0, sizeof site->u);
    if (extract) {
        site->type = NULL;
        site->kind = EX_FIELD;
        site->u.field.obj = value;
        site->u.field.name = "$repr";
        site->u.field.representationOf = target;
    } else {
        site->kind = EX_STRUCTLIT;
        site->type = target;
        site->u.lit.derived = true;
        vecInit(&site->u.lit.inits, a, sizeof(FieldInit *));
        FieldInit *fi = arenaAlloc(a, sizeof *fi);
        *fi = (FieldInit){.name = "$repr", .value = value};
        *(FieldInit **)vecPush(&site->u.lit.inits) = fi;
    }
}

/** @brief Build an operator using ordinary typed conversions. Each cast
 * crosses exactly one representation boundary, even for derived parents. */
static Expr *scalarConversion(Arena *a, Type *type, Expr *value, FuncDef *m) {
    Expr *e = exprNew(a, EX_CONV, m->line);
    exprScalarCast(e, type, value);
    e->span = m->nameSpan;
    e->originModule = m->modName;
    return e;
}

/** @brief Build an operator body with explicit parent conversions and a typed result. */
void astForwardOperator(Arena *a, FuncDef *m, Type *type, Type *boolean, bool compare) {
    int line = m->line;
    Type *base = type->scalarParent;
    *(Param **)vecPush(&m->params) = paramNew(a, "self", typeRef(a, type), line);
    *(Param **)vecPush(&m->params) = paramNew(a, "other", type, line);
    m->ret = compare ? boolean : type;
    Expr *self = exprNew(a, EX_DEREF, line);
    self->u.deref.operand = exprIdent(a, "self", line);
    Expr *left, *right;
    Expr *other = exprIdent(a, "other", line);
    if (base) {
        left = scalarConversion(a, base, self, m);
        right = scalarConversion(a, base, other, m);
    } else {
        left = exprNew(a, EX_FIELD, line);
        right = exprNew(a, EX_FIELD, line);
        exprRepresentation(a, left, self, type, true);
        exprRepresentation(a, right, other, type, true);
        left->originModule = right->originModule = m->modName;
        left->span = right->span = m->nameSpan;
    }
    Expr *op = exprBinNew(a, m->name, left, right, line);
    op->originModule = m->modName;
    op->focus = op->span = m->nameSpan;
    Stmt *ret = stmtNew(a, ST_RETURN, line);
    ret->u.ret.value = compare ? op : scalarConversion(a, type, op, m);
    m->body = stmtNew(a, ST_BLOCK, line);
    vecInit(&m->body->u.block.stmts, a, sizeof(Stmt *));
    *(Stmt **)vecPush(&m->body->u.block.stmts) = ret;
}

void exprLiteralAs(Expr *literal, Type *type) { literal->type = type; }

/** @brief Fill only facts reproduced by the scalar procedure cache. Both
 * type and lexical binding belong to the current parse and specialization.
 * Calls and their implicit conversions still require the full checker. */
void astReplayScalar(Expr *e, Type *type, void *binding) {
    e->type = type;
    if (e->kind == EX_CONV) e->u.conv.type = type;
    if (e->kind == EX_IDENT) e->u.ident.sym = binding;
}

/** @brief Replay the checked type without inventing an annotation for an
 * inferred local. The procedure probe admits ordinary scalar locals only. */
void astReplayLocal(Stmt *s, Type *type) {
    s->type = type;
    if (s->u.var.ann) s->u.var.ann = type;
}

/** @brief Assign a stable position and transfer mode to one closure environment field. */
FieldDef *astCaptureField(Arena *a, size_t index, int line, LamMode mode) {
    FieldDef *field = astField(a, arenaPrintf(a, "c%zu", index), line, NULL);
    field->captureMode = mode;
    return field;
}

/** @brief Render the same scalar as an automatic display. Keep lexical
 * access and the original span on each explicit representation step. */
Expr *exprRenderScalar(Arena *a, Expr *recv, Type *type) {
    while (type->scalarParent) {
        type = type->scalarParent;
        Expr *e = exprNew(a, EX_CONV, recv->line);
        exprScalarCast(e, type, recv);
        e->originModule = recv->originModule;
        e->span = recv->span;
        e->type = type;
        recv = e;
    }
    return recv;
}

/** @brief A display method invoked by an interpolation. The second
 * argument of a bounded writer is fresh compiler-owned storage. */
Expr *exprRenderNew(Arena *a, Expr *recv, const char *method) {
    Expr *e = exprMethodNew(a, recv, method, recv->line);
    e->formatPart = FSTR_RENDER;
    e->span = recv->span;
    e->originModule = recv->originModule;
    return e;
}
