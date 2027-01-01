#ifndef EXTC_PRIMITIVE_H
#define EXTC_PRIMITIVE_H
#include <string.h>

/** @brief Shared permission bit for a closed scalar prefix operator. */
static inline unsigned primitiveUnaryBit(const char *op) {
    if (!op || !*op || op[1]) return 0;
    switch (*op) {
    case '+': return 1u;
    case '-': return 2u;
    case '~': return 4u;
    case '!': return 8u;
    default: return 0;
    }
}

/* Unqualified generic spellings have one prelude lookup, after lexical resolution.
 * The remaining operations need an explicitly marked library declaration. */
typedef enum {
    PRIM_NONE,
    PRIM_ALLOC, PRIM_COPY, PRIM_SIZE, PRIM_VIEW,
    PRIM_DROP, PRIM_TAKE, PRIM_PUT,
    PRIM_WEAK_ADDR, PRIM_WEAK_TAG, PRIM_WEAK_GEN, PRIM_WEAK_UPGRADE,
    PRIM_BYTE_VIEW, PRIM_SINGLE, PRIM_PARALLEL,
    PRIM_MUL_FULL64, PRIM_FLOAT_BITS,
    PRIM_COUNT
} Primitive;

/** @brief The only valid bit copies are unsigned and floating-point
 * words of the same width. Callers check both identities are built-in. */
static inline bool primitiveFloatPair(const char *input, const char *output) {
    return input && output &&
           ((!strcmp(input, "f32") && !strcmp(output, "u32")) ||
            (!strcmp(input, "f64") && !strcmp(output, "u64")) ||
            (!strcmp(input, "u32") && !strcmp(output, "f32")) ||
            (!strcmp(input, "u64") && !strcmp(output, "f64")));
}

/** @brief Stable report spelling. Only the frontend performs the reverse lookup. */
static inline const char *primitiveName(Primitive op) {
    static const char *const names[] = {
        "none", "alloc", "copyInto", "extc_sizeOf", "extc_viewOfT",
        "elemDrop", "elemTake", "elemPut",
        "weakAddr", "weakTag", "weakGen", "weakUpgrade",
        "byte-view", "single-domain", "parallel-run", "mul.full.u64", "float.bits"
    };
    _Static_assert(sizeof names / sizeof *names == PRIM_COUNT, "missing operation name");
    return (unsigned)op < PRIM_COUNT ? names[op] : "invalid";
}

#endif
