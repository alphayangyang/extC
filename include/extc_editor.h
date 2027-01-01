/** One checked workspace per worker. No compiler-owned pointer outlives emit(). */
#ifndef EXTC_EDITOR_H
#define EXTC_EDITOR_H
#include <stddef.h>
#include <stdint.h>

#define EXTC_EDITOR_ABI 1

typedef enum {
    EC_INPUT = 1, EC_IMPORT, EC_DIAG, EC_FUNCTION, EC_STRUCT, EC_TYPE, EC_GLOBAL,
    EC_FIELD, EC_METHOD, EC_PARAM, EC_LOCAL, EC_PATTERN, EC_USE, EC_RECEIVER,
    EC_CALL, EC_STORAGE, EC_TRANSFER, EC_OPEN_NAME, EC_ARGUMENT
} ExtcKind;

enum { EC_PRIVATE = 1, EC_MUT = 2, EC_DECL = 4, EC_ALIAS = 8, EC_GENERATED = 16 };

typedef struct {
    const char *path;
    uint32_t begin, end;           /* half-open bytes, zero length for metadata */
    uint32_t line, column, last;   /* zero-based line and UTF-16 name columns */
} ExtcLocation;

typedef struct {
    ExtcKind kind;
    ExtcLocation site, definition;
    /* EC_RECEIVER uses owner for the generic declaration and detail for
     * the optional, exact impl owner. Method names can live in other files.
     * EC_GENERATED methods have no navigable source range. */
    const char *name, *detail, *owner;
    /* Visibility or call extent in bytes. EC_ARGUMENT uses from as the
     * explicit parameter ordinal. An absent argument has a zero site span. */
    uint32_t from, until, flags;
} ExtcFact;

typedef struct { const char *path, *text; } ExtcBuffer;
typedef struct ExtcRequest {
    uint32_t abi;
    const char *entry;             /* absolute path of one of the buffers */
    const ExtcBuffer *files;       /* distinct paths and NUL-terminated UTF-8 */
    size_t count;
    const char *const *includes;
    size_t includeCount;
    void *user;
    void (*emit)(void *user, const ExtcFact *fact);
} ExtcRequest;

/** Full MIR check. 0 clean, 1 rejected, 2 bad input. Call once in a fresh
 * process. Diagnostics in EC_DIAG.detail use the existing JSON schema. */
int extcAnalyze(const ExtcRequest *request);
#endif
