#ifndef EXTC_PRODUCT_H
#define EXTC_PRODUCT_H
#include "base.h"

/* Source names in the product are independent of module identity, build
 * inputs and source locations used by the compiler's own diagnostics. */
typedef struct CPathRule {
    const char *from, *to;
    size_t length;
    const struct CPathRule *next;
} CPathRule;

typedef struct {
    const CPathRule *rules;
    bool omitLines;
} CSourceOptions;

/** @brief Remap one complete source path prefix for generated C, most recent rule first. */
const char *productSourcePath(Arena *arena, const CPathRule *rules, const char *file);

/* Product metadata is separate from typed MIR. Symbols are indexed by
 * build slot (minus one); the driver owns paths and platform link flags. */
typedef struct {
    const char **symbols;
    size_t symbolCount;
    /* Optional separate C initializers for relocatable bundles. */
    Buf *constantData;
    size_t constantThreshold;
    bool threads, winsock;
    bool externalNative; /* Contains trusted package C with potentially untracked inputs. */
    Buf *hostReport;  /* Optional requirements of the final target, never the build runner. */
    bool partitioned;  /* Keep private constant names stable across unrelated body edits. */
    bool allowNoEntry;  /* Standalone translation unit for compilation to an object. */
    CSourceOptions source;
} CProduct;

#endif
