/** @file derived.h
 * @brief Nominal identity and the lexical rules for publishing values. */
#ifndef EXTC_DERIVED_H
#define EXTC_DERIVED_H

#include "types.h"
#include "key_set.h"

typedef struct ValueTest {
    const char *op; /* side-effect-free binary predicate, or a constant leaf */
    uint64_t mask, bits;
    KeySet values;
    const struct ValueTest *lhs, *rhs;
} ValueTest;
typedef struct ValueDomain {
    uint64_t first, last, bias;
    KeySet full, allowed;
    const ValueTest *test;
} ValueDomain;

typedef enum {
    DERIVE_PACK, DERIVE_UNPACK, /* the direct representation boundary */
    DERIVE_MATCH,               /* inspect the representation as a pattern key */
    DERIVE_LITERAL,             /* literal establishes all parent boundaries */
    DERIVE_ZERO,                /* implicit default, including the empty protocol */
    DERIVE_STORAGE,             /* raw zeroed storage, without invoking a protocol */
    DERIVE_DISPLAY,             /* automatic structural traversal */
    DERIVE_FOREIGN              /* includes output pointers and callbacks */
} DerivedUse;

/** @brief Classify after lexical name resolution, before interning any instances. */
bool ttPrepareDerived(TypeTable *tt, Ctx *ctx, Module *m);

/** @brief An explicit renderer observes only its exact nominal receiver. */
FuncDef *ttDisplayMethod(Type *t);

/** @brief Return the first inaccessible nominal type, or NULL if allowed. */
Type *ttRestricted(TypeTable *tt, Type *t, const char *scope, DerivedUse use);
/** @brief Test direct representation access using the lexical module of the operation. */
bool ttOwnsRepresentation(const TypeDef *td, const char *scope);
/** @brief Get the lexical origin retained by a cloned expression, or the supplied enclosing module. */
const char *ttExpressionModule(const Expr *e, const char *fallback);
/** @brief Ordered space of a builtin integer. The caller supplies the allowed set. */
ValueDomain ttIntegerSpace(Type *base);
#endif
