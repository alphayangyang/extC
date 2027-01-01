/**
 * @file base.h
 * @brief Compiler infrastructure: arena, growable buffer, vector, and the diagnostic
 * context every pass receives.
 *
 * This is the bottom layer of the pipeline; the lexer, parser, checker, and code
 * generator all include this header.
 *
 * The C code here follows the rules extC itself enforces:
 *   1. arena ownership -- release scratch arenas as units, never individual objects;
 *   2. no mutable globals -- all state hangs off an explicitly passed Ctx;
 *   3. naming: functions are camelCase, types are PascalCase.
 */
#ifndef EXTC_BASE_H
#define EXTC_BASE_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief Tell whether an `EXTC_DBG_*` switch is set in the environment.
 *
 * @param name  Switch name (the environment variable, e.g. `EXTC_DBG_ARENA`).
 * @return      `true` when the variable is set.
 */
bool dbgOn(const char *name);

/* ---------------------------------------------------------------- Arena
 * A bump allocator with optional whole-arena release. For a compiler that runs
 * once and exits this is the cheapest possible policy.
 */

typedef struct ArenaBlock ArenaBlock;

typedef struct {
    ArenaBlock *head;
    size_t      blockSize;
} Arena;

/**
 * @brief Initialize an arena; it owns no block yet.
 * @param a          Arena to initialize.
 * @param blockSize  Size of each block requested from the system, in bytes.
 */
void  arenaInit(Arena *a, size_t blockSize);
/** @brief Bytes occupied in live blocks, including alignment but excluding spare capacity. */
size_t arenaUsed(const Arena *a);
/** @brief Invalidate all allocations in a private workspace, preserving its block size. */
void arenaReset(Arena *a);

/**
 * @brief Allocate `n` bytes from the arena, **without** zeroing.
 * @param a  Arena.
 * @param n  Byte count.
 * @return   Pointer to `n` usable bytes.
 */
void *arenaAlloc(Arena *a, size_t n);

/**
 * @brief Allocate `n` bytes from the arena and zero them.
 * @param a  Arena.
 * @param n  Byte count.
 * @return   Pointer to `n` zeroed bytes.
 */
void *arenaAllocZero(Arena *a, size_t n);

/**
 * @brief Copy the first `n` bytes of `s` into the arena and append a NUL.
 * @param a  Arena.
 * @param s  Source bytes (need not be NUL-terminated).
 * @param n  Number of bytes to copy.
 * @return   NUL-terminated copy.
 */
char *arenaStrndup(Arena *a, const char *s, size_t n);

/**
 * @brief Read a whole file into the arena and NUL-terminate it.
 *
 * @param a       Arena that provides the memory.
 * @param path    File to read.
 * @param outLen  Receives the byte count, excluding the final NUL; may be `NULL`.
 * @return        The buffer, or `NULL` when the file cannot be opened, sought, or sized.
 */
char *readWholeFile(Arena *a, const char *path, size_t *outLen);

/**
 * @brief Format a string into the arena (`printf`-family formats).
 * @param a    Arena.
 * @param fmt  Format string.
 * @return     The formatted text, NUL-terminated.
 */
char *arenaPrintf(Arena *a, const char *fmt, ...);

/* ---------------------------------------------------------------- Buf
 * A growable byte buffer that accumulates output text (the generated C).
 * Growth never returns the old block: the arena owns it.
 */

typedef struct {
    Arena *arena;
    char  *data;
    size_t len, cap;
} Buf;

/**
 * @brief Initialize a buffer backed by an arena.
 * @param b  Buffer to initialize.
 * @param a  Arena that provides the memory.
 */
void  bufInit(Buf *b, Arena *a);

/**
 * @brief Append one byte.
 * @param b  Buffer.
 * @param c  Byte to append.
 */
void  bufPutc(Buf *b, char c);

/**
 * @brief Append a NUL-terminated string (the terminator itself is not stored).
 * @param b  Buffer.
 * @param s  Source string.
 */
void  bufPuts(Buf *b, const char *s);

/**
 * @brief Append the first `n` bytes of `s`.
 * @param b  Buffer.
 * @param s  Source bytes.
 * @param n  Byte count.
 */
void  bufPutn(Buf *b, const char *s, size_t n);

/**
 * @brief Append formatted text to the buffer.
 * @param b    Buffer.
 * @param fmt  Format string.
 */
void  bufPrintf(Buf *b, const char *fmt, ...);

/**
 * @brief Treat the buffer as a C string: NUL-terminate it and return the first byte.
 * @param b  Buffer.
 * @return   Pointer to the NUL-terminated contents.
 */
char *bufCstr(Buf *b);
/** @brief Append a JSON string body, escaping quotes, control bytes and invalid UTF-8. */
void bufJsonEscape(Buf *out, const char *s);

/* ---------------------------------------------------------------- Vec
 * A dynamic array of fixed-size elements (arrays of structs).
 */

typedef struct {
    Arena *arena;
    char  *data;
    size_t len, cap, elemSize;
} Vec;

/**
 * @brief Initialize a vector.
 * @param v         Vector to initialize.
 * @param a         Arena that provides the memory.
 * @param elemSize  Size of one element in bytes.
 */
void  vecInit(Vec *v, Arena *a, size_t elemSize);

/**
 * @brief Append one **uninitialized** element and return its address.
 * @param v  Vector.
 * @return   Address of the new element; the caller must write all `elemSize` bytes.
 */
void *vecPush(Vec *v);

/**
 * @brief Return the address of element `i`.
 * @param v  Vector.
 * @param i  Index (zero-based, must be below the current length).
 * @return   Element address.
 */
void *vecAt(Vec *v, size_t i);

/**
 * @brief Current element count.
 * @param v  Vector.
 * @return   Number of elements.
 */
size_t vecLen(const Vec *v);

/* ---------------------------------------------------------------- Ctx
 * All mutable state lives here and is passed explicitly: the compiler has no globals.
 * Diagnostics are **recorded** rather than printed on the spot, so the pass that
 * finds a problem does not decide where the text finally goes.
 */


/**
 * @brief How many errors one compilation reports before it stops counting.
 *
 * One fix often reveals the next error, so a single message is not enough. The cap
 * keeps a file that is broken everywhere from printing hundreds of lines: a run that
 * reaches it says so and stops.
 */
#define EXTC_MAX_DIAGS 20

/* Shared source identity for diagnostics, editor metadata and the parse cache. */
#define PRELUDE_PATH "<extc prelude>"

/* The containing context identifies the file. Zero length means no AST origin. */
typedef struct { uint32_t begin, end; } SourceSpan;

/* Codes are stable across wording changes. A zero column denotes a line-only origin. */
typedef struct Diag {
    int line, col;
    SourceSpan span;
    const char *code, *category;
    bool warning;
    const char *msg, *note;
    const char *help;
    const char *replacement; /* optional reviewed edit of the primary span */
    struct DiagLabel *related; /* optional source label, never another error */
} Diag;

typedef struct {
    Arena      *arena;
    const char *path;
    const char *src;
    size_t      srcLen;
    const char *sdkId; /* stable graph identity, independent of installation path */
    const char *sdkFacts;
    size_t sdkSize;
    const char *sdkMir;
    size_t sdkMirSize;
    Buf *sdkLowered;
    Buf *sdkCapture; /* publication only */
    const struct ExtcRequest *editor; /* opt-in editor observer */
    size_t *lineStarts, lineCount;

    bool hasError;
    /* Warning channel: diagnostics that do not change the exit code. */
    int  warnCount;
    bool noWarn;      /* `-w`: do not print any warning */
    bool warnOwnedView; /* `-Wowned-view`: warn when `new T[n]` is held as a bare view */
    bool noNarrowArith; /* `-Wno-narrow-arith`: silence the widened-narrow-arithmetic warning */
    /* `-fallow-c`: allow `inline_c` outside the standard library. The rule that a C body lives
     * only in the library exists so user code cannot hide C in an extC program; the compiler
     * fixtures need the diagnostics exercised, and this is their door. */
    bool allowC;
    Diag diags[EXTC_MAX_DIAGS];   /* recorded in the order they were found */
    int  diagCount;               /* how many slots of `diags` are live */
    bool diagOverflow;            /* a diagnostic was dropped because the cap was reached */
} Ctx;

/* Only diagnostics with a second location need a second source context.
 * NULL uses the primary context, including its unsaved input buffer. */
typedef struct DiagLabel {
    Diag location;
    Ctx *source;
} DiagLabel;

/**
 * @brief Switch every diagnostic to machine-readable JSON (one object per line, to stdout).
 *
 * The editor integration (`tools/extc-lsp.py`) reads these instead of parsing the human
 * rendering: a caret line and a quoted source line are for people, and a tool should not have
 * to reverse-engineer them. Positions stay one-based and byte-based, exactly as the human
 * renderer prints them; the LSP server converts to its own zero-based UTF-16 coordinates.
 *
 * @param on  `true` emits JSON, `false` (the default) keeps the text form.
 */
void ctxSetDiagJson(bool on);

typedef enum { DIAG_CHECK, DIAG_COMPTIME, DIAG_EMIT, DIAG_DONE } DiagPhase;
/** @brief Record diagnostics for an optional, single JSON response. */
void ctxBeginReport(Arena *arena, bool quiet);
/** @brief Advance after the preceding stage completed successfully. */
void ctxDiagPhase(DiagPhase phase);
/** @brief Detach the request and return its JSON or NULL when disabled. */
const char *ctxFinishReport(bool ok);
typedef struct {
    const char *name;
    bool ambiguous;
} DiagChoice;

/** @brief Test for a single edit, including a transposition, against an ordinary source
 * identifier. */
bool diagOneEdit(const char *bad, const char *name);
/** @brief Record a spelling candidate. Any two distinct candidates make the choice ambiguous. */
void diagChoose(DiagChoice *pick, const char *name);
/** @brief Attach a reviewable rename only when exactly one new error spans the misspelled name. */
void diagSuggest(Ctx *ctx, int before, const char *bad, DiagChoice pick);
/** @brief Resolve both source locations, emit enabled warnings immediately and queue distinct
 * errors up to the context limit. */
void ctxReport(Ctx *c, Diag d);
/** @brief Convert one-based line and byte column coordinates to a byte offset, or SIZE_MAX if
 * out of range. */
size_t ctxOffset(Ctx *c, int line, int col);
/** @brief Emit all buffered errors without consuming them. Text goes to stderr and JSON to
 * stdout. */
void ctxFlushErrors(Ctx *c);
/** @brief Copy a variable argument list and keep the formatted diagnostic in the context arena. */
const char *diagFormat(Arena *a, const char *fmt, va_list ap);

/**
 * @brief Is this identifier a C keyword, or a keyword-like name the generated C rejects?
 *
 * extC names must work as C names, so they have to avoid the C vocabulary. Rule: a
 * name in extC source is never rewritten; only names in the generated C get a suffix.
 *
 * @param name  Identifier to test.
 * @return      `true` when the generated C needs a renamed form.
 */
bool cIdentIsKeyword(const char *name);

/**
 * @brief Initialize the diagnostic context.
 * @param c       Context to initialize.
 * @param a       Arena.
 * @param path    Source path (appears in diagnostics).
 * @param src     Source text.
 * @param srcLen  Source length in bytes.
 */
void ctxInit(Ctx *c, Arena *a, const char *path, const char *src, size_t srcLen);

/**
 * @brief Record an error (sets `hasError`; the compilation ultimately fails).
 * @param c     Context.
 * @param line  Source line.
 * @param span  Source byte range, with an exclusive end.
 * @param note  Extra note, or `NULL`.
 * @param fmt   Message format.
 */
void ctxErrorAt(Ctx *c, int line, SourceSpan span, const char *note, const char *fmt, ...);
/** @brief Record an error at a line and byte column. A missing column leaves only the line
 * highlighted. */
void ctxError(Ctx *c, int line, int col, const char *note, const char *fmt, ...);

/**
 * @brief Record a warning: **does not** set `hasError`, compilation continues.
 *
 * Same shape as an error, but printed to stderr immediately.
 *
 * @param c     Context.
 * @param line  Source line.
 * @param col   Source column.
 * @param note  Extra note, or `NULL`.
 * @param fmt   Message format.
 */
void ctxWarn(Ctx *c, int line, int col, const char *note, const char *fmt, ...);

/**
 * @brief Render the recorded diagnostic to text.
 * @param c    Context.
 * @param out  Buffer that receives the text.
 */
void ctxRenderDiag(Ctx *c, Buf *out);

#endif /* EXTC_BASE_H */
