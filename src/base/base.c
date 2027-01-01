/* Implementation of the arena, growable buffer, vector, and diagnostic context
 * declared in base.h. Long-lived facts belong to the compilation arena.
 * Private workspaces can release all their blocks at a phase boundary.
 */

#include "base.h"
#include "editor.h"

#include <stdio.h>
#include <stdlib.h>
#include "host_path.h"
#include <string.h>

/**
 * @brief Tell whether an `EXTC_DBG_*` switch is set; each name looks at the
 * environment at most once.
 *
 * These switches sit in loops that run repeatedly over locals, candidates, and
 * levels, where `getenv` is a real cost. The environment does not change during a
 * compilation, so the answer is cached. Every call site passes a string literal,
 * which lets the table key on the pointer first (one compare) and fall back to
 * `strcmp` only for a non-literal call. The table is direct-mapped, so a
 * collision only costs a repeated `getenv`, never a wrong answer. When no
 * `EXTC_*` variable exists at all the whole thing is one branch.
 *
 * @param name  Switch name (the environment variable, e.g. `EXTC_DBG_ARENA`).
 * @return      `true` when the variable is set (its value does not matter).
 */
bool dbgOn(const char *name) {
    if (!name) return false;
    /* Fast path for the ordinary compile: when no `EXTC_*` variable exists at all, every
     * switch is off and no name has to be hashed. The scan runs once per process, and the
     * switches are asked about inside loops (promoteInto2 asks per value), so this single
     * branch is what keeps a disabled switch free. */
    static int anyExtc = -1;
    if (anyExtc < 0) {
#ifdef _WIN32
        /* MinGW exposes the CRT environment via an imported accessor. */
        char **entries = _environ;
#else
        extern char **environ;
        char **entries = environ;
#endif
        anyExtc = 0;
        for (char **e = entries; e && *e; e++)
            if (strncmp(*e, "EXTC_", 5) == 0) { anyExtc = 1; break; }
    }
    if (!anyExtc) return false;
    /* Single-probe direct-mapped cache: one hash, one compare on a literal hit. A
     * collision only costs a fresh `getenv`, never a wrong answer. */
    static struct { const char *name; int on; } cache[1024];
    size_t j = (size_t)((((uintptr_t)name >> 4) * 0x9E3779B97F4A7C15ull) >> 54);
    if (cache[j].name && (cache[j].name == name || strcmp(cache[j].name, name) == 0))
        return cache[j].on != 0;
    bool on = getenv(name) != NULL;
    cache[j].name = name;
    cache[j].on = on ? 1 : 0;
    return on;
}

/* ================================================================ Arena
 *
 * A block is a small header followed by inline storage; blocks form a singly
 * linked list, newest first, and allocation only ever advances `used` inside the
 * newest block.
 */

struct ArenaBlock {
    ArenaBlock *next;
    size_t      used;
    size_t      cap;
    char        data[];
};

#define ARENA_ALIGN 16

/**
 * @brief Round a byte count up to the arena alignment.
 *
 * Rounding 0 gives 0: turning 0 into a real size is the caller's job.
 *
 * @param n  Requested byte count.
 * @return   The smallest multiple of ARENA_ALIGN that is at least `n`.
 */
static size_t alignUp(size_t n) {
    return (n + (ARENA_ALIGN - 1)) & ~(size_t)(ARENA_ALIGN - 1);
}

/**
 * @brief Initialize an arena; it owns no block yet.
 *
 * The first block is created lazily by the first allocation, so an unused arena
 * costs nothing.
 *
 * @param a          Arena to initialize.
 * @param blockSize  Size of each block requested from the system, in bytes; 0
 *                   selects 64 KiB.
 */
void arenaInit(Arena *a, size_t blockSize) {
    a->head = NULL;
    a->blockSize = blockSize ? blockSize : 65536;
}

/** @brief Release all arena blocks. Pointers into the arena become invalid immediately. */
void arenaReset(Arena *a) {
    while (a->head) {
        ArenaBlock *b = a->head;
        a->head = b->next;
        free(b);
    }
}

/** @brief Sum the occupied bytes in each block, excluding unused capacity. */
size_t arenaUsed(const Arena *a) {
    size_t used = 0;
    for (const ArenaBlock *b = a->head; b; b = b->next) used += b->used;
    return used;
}

/**
 * @brief Request a new block from the system and push it onto the arena.
 *
 * Running out of memory is fatal: there is no channel to report it to the user and
 * no state worth continuing from, so print one line and `exit(1)`.
 *
 * @param a     Arena to extend.
 * @param need  Bytes the caller is about to bump-allocate; the block is never
 *              smaller than this, or the request would not fit.
 * @return      The new block, now the arena head and the source of the next
 *              allocation.
 */
static ArenaBlock *arenaNewBlock(Arena *a, size_t need) {
    size_t cap = a->blockSize;
    if (cap < need) cap = need;

    ArenaBlock *b = (ArenaBlock *)malloc(sizeof(ArenaBlock) + cap);
    if (!b) {
        fprintf(stderr, "extc: out of memory (arena block of %zu bytes)\n", cap);
        exit(1);
    }
    b->next = a->head;
    b->used = 0;
    b->cap = cap;
    a->head = b;
    return b;
}

/**
 * @brief Value of `EXTC_ARENA_FILL`, read from the environment once; 0 disables
 * filling (the default).
 *
 * @return Fill byte in 0..255.
 */
static int arenaFillByte(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("EXTC_ARENA_FILL");
        cached = 0;
        if (e && *e) {
            long v = strtol(e, NULL, 0);
            if (v > 0 && v <= 255) cached = (int)v;
        }
    }
    return cached;
}

/**
 * @brief Allocate `n` bytes from the arena, **without** zeroing.
 *
 * A single block is never freed on its own, so the arena suits data that lives to
 * the end of the process. Alignment comes from the block, which `malloc` aligns.
 *
 * @param a  Arena.
 * @param n  Byte count; 0 is treated as 1.
 * @return   Pointer to `n` bytes aligned to ARENA_ALIGN; use arenaAllocZero for
 *           zeroed memory.
 */
void *arenaAlloc(Arena *a, size_t n) {
    n = alignUp(n ? n : 1);

    ArenaBlock *b = a->head;
    if (!b || b->used + n > b->cap) b = arenaNewBlock(a, n);

    void *p = b->data + b->used;
    b->used += n;
    /* Debug switch `EXTC_ARENA_FILL=<0-255>`: fill every **unzeroed** arena
     * allocation with a fixed pattern, which turns "read arena memory that was never
     * written" from intermittent into deterministic -- our own `MALLOC_PERTURB_`.
     * Unset by default, so not a single byte changes and output is byte-identical;
     * arenaAllocZero clears after this call and is unaffected either way. */
    int fill = arenaFillByte();
    if (fill) memset(p, fill, n);
    return p;
}

/**
 * @brief Allocate `n` bytes from the arena and zero them.
 *
 * @param a  Arena.
 * @param n  Byte count; alignment may reserve more, but only `n` bytes are cleared.
 * @return   Pointer to `n` zeroed bytes.
 */
void *arenaAllocZero(Arena *a, size_t n) {
    void *p = arenaAlloc(a, n);
    memset(p, 0, n);
    return p;
}

/**
 * @brief Copy the first `n` bytes of `s` into the arena and append a NUL.
 *
 * @param a  Arena.
 * @param s  Source bytes (need not be NUL-terminated).
 * @param n  Number of bytes to copy.
 * @return   NUL-terminated copy.
 */
char *arenaStrndup(Arena *a, const char *s, size_t n) {
    char *p = (char *)arenaAlloc(a, n + 1);
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

/**
 * @brief Format a string into the arena (`printf`-family formats).
 *
 * The length is computed first, then the buffer is sized exactly. A `va_list` can
 * be walked once only: measure with `ap` and write with the `va_copy`-ed `ap2`;
 * reusing `ap` is undefined behavior.
 *
 * @param a    Arena.
 * @param fmt  Format string.
 * @return     The formatted text, NUL-terminated.
 */
char *arenaPrintf(Arena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);

    char *p = (char *)arenaAlloc(a, (size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return p;
}

/* ================================================================ Buf
 *
 * `len` is the number of bytes in use and `cap` the usable capacity, excluding the
 * one extra byte kept for the terminating NUL that bufCstr writes. In between the
 * buffer holds raw bytes: nothing but bufCstr maintains a terminator.
 */

/**
 * @brief Initialize an empty buffer backed by an arena.
 *
 * No storage is allocated here: `data` stays NULL until the first append. Blocks
 * dropped by growth belong to the arena.
 *
 * @param b  Buffer to initialize.
 * @param a  Arena that provides the memory.
 */
void bufInit(Buf *b, Arena *a) {
    b->arena = a;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

/**
 * @brief Make room for `extra` bytes beyond the current length.
 *
 * Capacity starts at 256 bytes and doubles until it fits, so the number of
 * allocations is logarithmic in the output size. One byte beyond the capacity is
 * always requested, so bufCstr can write its terminator without growing again.
 *
 * @param b      Buffer to grow.
 * @param extra  Bytes about to be appended.
 */
static void bufReserve(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;

    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < b->len + extra) ncap *= 2;

    char *nd = (char *)arenaAlloc(b->arena, ncap + 1);
    if (b->len) memcpy(nd, b->data, b->len);
    b->data = nd;
    b->cap = ncap;
    /* The old block is not given back: the arena owns it. */
}

/**
 * @brief Append one byte.
 *
 * @param b  Buffer.
 * @param c  Byte to append; a NUL is stored as ordinary content.
 */
void bufPutc(Buf *b, char c) {
    bufReserve(b, 1);
    b->data[b->len++] = c;
}

/**
 * @brief Append the first `n` bytes of `s`.
 *
 * @param b  Buffer.
 * @param s  Source bytes; may contain NUL and need not be NUL-terminated.
 * @param n  Byte count; 0 leaves the buffer untouched.
 */
void bufPutn(Buf *b, const char *s, size_t n) {
    if (!n) return;
    bufReserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
}

/**
 * @brief Append a NUL-terminated string (the terminator itself is not stored).
 *
 * @param b  Buffer.
 * @param s  Source string.
 */
void bufPuts(Buf *b, const char *s) {
    bufPutn(b, s, strlen(s));
}

/**
 * @brief Append formatted text to the buffer.
 *
 * The length is computed first and the text written with the `va_copy`-ed copy,
 * because a `va_list` cannot be walked twice. `vsnprintf` receives `n + 1` bytes:
 * its terminator lands in the spare byte bufReserve reserved, is not counted in
 * `len`, and is overwritten by the next append.
 *
 * @param b    Buffer.
 * @param fmt  Format string.
 */
void bufPrintf(Buf *b, const char *fmt, ...) {
    /* One `vsnprintf` per append, not two.
     *
     * The old shape asked `vsnprintf` for the length and then formatted again into the
     * buffer, which is fine for the rare diagnostic and ruinous for code generation: a
     * 20k-line output spends most of its time parsing format strings twice. Almost every
     * emission here is short, so format into a stack scratch first and only fall back to
     * the reserve-and-format path when it does not fit. */
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { bufPutn(b, tmp, (size_t)n); return; }

    bufReserve(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

/**
 * @brief Treat the buffer as a C string: NUL-terminate it and return the first byte.
 *
 * The returned pointer is the buffer's own storage, not a copy. Any later append
 * invalidates it (it overwrites the terminator and may move the data to a new
 * block), so call this once the text is complete.
 *
 * @param b  Buffer.
 * @return   Pointer to the NUL-terminated contents.
 */
char *bufCstr(Buf *b) {
    bufReserve(b, 1);
    b->data[b->len] = '\0';
    return b->data;
}

/* ================================================================ Vec
 *
 * Elements are stored back to back with no header per element, so this code does
 * not know the element type: callers cast the pointers vecPush and vecAt return.
 */

/**
 * @brief Initialize an empty vector.
 *
 * @param v         Vector to initialize.
 * @param a         Arena that provides the memory.
 * @param elemSize  Size of one element in bytes; passing 0 makes every element land
 *                  at the same address, so callers always pass sizeof.
 */
void vecInit(Vec *v, Arena *a, size_t elemSize) {
    v->arena = a;
    v->data = NULL;
    v->len = 0;
    v->cap = 0;
    v->elemSize = elemSize;
}

/**
 * @brief Double the capacity and move the live elements into a new block.
 *
 * An empty vector starts at 8 elements. Every element pointer handed out before
 * this call dangles: the result of vecPush or vecAt must not be used across the
 * next push on the same vector.
 *
 * @param v  Vector to grow.
 */
static void vecGrow(Vec *v) {
    size_t ncap = v->cap ? v->cap * 2 : 8;

    char *nd = (char *)arenaAlloc(v->arena, ncap * v->elemSize);
    if (v->len) memcpy(nd, v->data, v->len * v->elemSize);
    v->data = nd;
    v->cap = ncap;
    /* The old block is not given back: the arena owns it. A dynamic array living in
     * an arena therefore leaves garbage behind on every growth until the arena ends.
     * Irrelevant for a compiler that runs once and exits, but a cost to remember for
     * a long-running program. */
}

/**
 * @brief Append one **uninitialized** element and return its address.
 *
 * The pointer dangles at the next push (growth moves the elements), so read what
 * you need early.
 *
 * @param v  Vector.
 * @return   Address of the new element, aligned for the element type; the caller
 *           must write all `elemSize` bytes.
 */
void *vecPush(Vec *v) {
    if (v->len == v->cap) vecGrow(v);
    void *p = v->data + v->len * v->elemSize;
    v->len++;
    return p;
}

/**
 * @brief Return the address of element `i`.
 *
 * Bounds are not checked: an out-of-range index reads the memory after the
 * elements.
 *
 * @param v  Vector.
 * @param i  Index (zero-based, must be below the current length).
 * @return   Element address.
 */
void *vecAt(Vec *v, size_t i) {
    return v->data + i * v->elemSize;
}

/**
 * @brief Current element count.
 *
 * @param v  Vector.
 * @return   Number of elements.
 */
size_t vecLen(const Vec *v) {
    return v->len;
}

/* ================================================================ Ctx
 *
 * An error is recorded, not printed: the driver decides when and where the
 * diagnostic text appears. Warnings are the exception and go to stderr at once,
 * because a warning does not stop the run and its position in the output is of no
 * consequence.
 */

/**
 * @brief Initialize the diagnostic context.
 *
 * Each file starts with empty diagnostics and default flags. The driver and
 * module loader install command-line options after initialization.
 *
 * @param c       Context to initialize.
 * @param a       Arena.
 * @param path    Source path (appears in diagnostics; the built-in prelude uses
 *                PRELUDE_PATH).
 * @param src     Source text, kept so diagnostics can quote the line.
 * @param srcLen  Source length in bytes, excluding the final NUL.
 */
void ctxInit(Ctx *c, Arena *a, const char *path, const char *src, size_t srcLen) {
    /* Every flag starts false and every counter at zero, including the ones this function does
     * not name: a caller that only sets the options it was given would otherwise read an
     * indeterminate `warnCount` or `warnOwnedView` later. */
    memset(c, 0, sizeof *c);
    c->arena = a;
    c->path = path;
    c->src = src;
    c->srcLen = srcLen;
    c->hasError = false;
    c->diagCount = 0;
    c->diagOverflow = false;
}

#include "source.inc"

static _Thread_local bool g_diagJson;
static _Thread_local DiagPhase currentPhase;
static const char *const phaseNames[] = {"check", "comptime", "emit", "output"};
typedef struct {
    Buf rows;
    bool quiet, rejected;
} DiagReport;
static _Thread_local DiagReport *report;

/** @brief Select the per-row stdout transport independently of a Forge report. */
void ctxSetDiagJson(bool on) { g_diagJson = on; }

/** @brief Allocate no report buffer on the normal CLI and editor paths. */
void ctxBeginReport(Arena *arena, bool quiet) {
    report = arenaAllocZero(arena, sizeof *report);
    report->quiet = quiet;
    bufInit(&report->rows, arena);
}

/** @brief Tag diagnostics by the phase that produced them, including delayed failures. */
void ctxDiagPhase(DiagPhase phase) { currentPhase = phase; }

/** @brief Unreached stages remain unverified. An I/O failure is not a rejected program. */
const char *ctxFinishReport(bool ok) {
    DiagReport *r = report;
    report = NULL;
    if (!r) return NULL;
    Buf out;
    bufInit(&out, r->rows.arena);
    bufPrintf(&out, "{\"schema\":1,\"ok\":%s,\"verification\":{", ok ? "true" : "false");
    for (int i = DIAG_CHECK; i < DIAG_DONE; ++i) {
        const char *state = i < (int)currentPhase ? "passed" :
                            i == (int)currentPhase && r->rejected ? "rejected" : "unverified";
        bufPrintf(&out, "%s\"%s\":\"%s\"", i ? "," : "", phaseNames[i], state);
    }
    bufPuts(&out, "},\"diagnostics\":[");
    if (r->rows.len) bufPutn(&out, r->rows.data, r->rows.len);
    bufPuts(&out, "]}");
    return bufCstr(&out);
}

/** @brief Copy a variable argument list and keep the formatted diagnostic in the context arena. */
const char *diagFormat(Arena *a, const char *fmt, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0) return "diagnostic formatting failed";
    char *msg = arenaAlloc(a, (size_t)n + 1);
    vsnprintf(msg, (size_t)n + 1, fmt, ap);
    return msg;
}

/** @brief Escape one UTF-8 string for JSON, excluding its surrounding quotes. */
void bufJsonEscape(Buf *out, const char *s) {
    if (!s) return;
    size_t len = strlen(s);
    for (size_t i = 0; i < len;) {
        size_t start = i;
        unsigned ch = readScalar(s, &i, len);
        switch (ch) {
        case '"':  bufPuts(out, "\\\""); break;
        case '\\': bufPuts(out, "\\\\"); break;
        case '\n': bufPuts(out, "\\n"); break;
        case '\r': bufPuts(out, "\\r"); break;
        case '\t': bufPuts(out, "\\t"); break;
        default:
            if (ch < 0x20 || ch == 0xfffd) bufPrintf(out, "\\u%04x", ch);
            else bufPutn(out, s + start, i - start);
        }
    }
}

/** @brief Write one JSON record to stdout in editor mode or append the annotated source to the
 * text buffer. */
static void renderOneDiag(Ctx *c, Buf *out, const Diag *d) {
    const char *severity = d->warning ? "warning" : "error";
    Ctx *other = d->related && d->related->source ? d->related->source : c;
    if (g_diagJson || c->editor || report) {
        Buf j;
        bufInit(&j, c->arena);
        bufPrintf(&j, "{\"severity\":\"%s\",\"code\":\"%s\",\"category\":\"%s\",\"phase\":\"%s\",\"file\":\"",
                  severity, d->code, d->category, phaseNames[currentPhase]);
        bufJsonEscape(&j, c->path);
        bufPrintf(&j, "\",\"line\":%d,\"col\":%d,\"columnKnown\":%s,\"message\":\"",
                  d->line, d->col > 0 ? d->col : 1, d->col > 0 ? "true" : "false");
        bufJsonEscape(&j, d->msg);
        bufPuts(&j, "\",\"note\":\"");
        bufJsonEscape(&j, d->note);
        bufPuts(&j, "\",\"help\":\"");
        bufJsonEscape(&j, d->help);
        bufPutc(&j, '"');
        jsonLocation(c, &j, d);
        if (d->replacement && d->col) {
            bufPuts(&j, ",\"fix\":{\"applicability\":\"needs-review\",\"replacement\":\"");
            bufJsonEscape(&j, d->replacement);
            bufPrintf(&j, "\",\"line\":%d,\"col\":%d", d->line, d->col);
            jsonLocation(c, &j, d);
            bufPutc(&j, '}');
        }
        if (d->related) {
            const Diag *r = &d->related->location;
            bufPrintf(&j, ",\"related\":{\"line\":%d,\"col\":%d,\"columnKnown\":true,\"message\":\"", r->line, r->col);
            bufJsonEscape(&j, r->msg);
            bufPutc(&j, '"');
            if (other != c) {
                bufPuts(&j, ",\"file\":\"");
                bufJsonEscape(&j, other->path);
                bufPutc(&j, '"');
            }
            jsonLocation(other, &j, r);
            bufPutc(&j, '}');
        }
        bufPutc(&j, '}');
        if (report) {
            if (report->rows.len) bufPutc(&report->rows, ',');
            bufPutn(&report->rows, j.data, j.len);
            if (!d->warning) report->rejected = true;
        }
        bufPutc(&j, '\n');
        if (c->editor)
            c->editor->emit(c->editor->user, &(ExtcFact){.kind=EC_DIAG,
                .site.path=c->path, .detail=bufCstr(&j)});
        else if (g_diagJson) fputs(bufCstr(&j), stdout);
        if (g_diagJson || (report && report->quiet)) return;
    }
    bufPuts(out, c->path);
    if (d->line > 0) bufPrintf(out, ":%d:%d", d->line, d->col > 0 ? d->col : 1);
    bufPrintf(out, ": %s: %s\n", severity, d->msg);
    renderSource(c, out, d);
    if (d->related) {
        const Diag *r = &d->related->location;
        bufPrintf(out, "  note: %s (%s:%d:%d)\n", r->msg, other->path, r->line, r->col);
        renderSource(other, out, r);
    }
    if (d->note && *d->note) bufPrintf(out, "  note: %s\n", d->note);
    if (d->help && *d->help) bufPrintf(out, "  help: %s\n", d->help);
}

/** @brief One insertion, deletion, substitution or adjacent transposition. Avoid
 * quadratic distance tables and guesses for short or generated names. */
bool diagOneEdit(const char *a, const char *b) {
    if (!b || !*b || *b == '_' || strspn(b, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != strlen(b))
        return false;
    while (*a && *a == *b) { ++a; ++b; }
    if (!*a || !*b) return (*a && !a[1]) || (*b && !b[1]);
    return !strcmp(a+1, b+1) || !strcmp(a, b+1) || !strcmp(a+1, b) ||
           (a[0] == b[1] && a[1] == b[0] && !strcmp(a+2, b+2));
}

/** @brief Record a spelling candidate. Any two distinct candidates make the choice ambiguous. */
void diagChoose(DiagChoice *pick, const char *name) {
    if (pick->name && strcmp(name, pick->name)) pick->ambiguous = true;
    pick->name = name;
}

/** @brief Attach a reviewable rename only when exactly one new error spans the misspelled name. */
void diagSuggest(Ctx *ctx, int before, const char *bad, DiagChoice pick) {
    if (ctx->diagCount != before + 1 || !pick.name || pick.ambiguous) return;
    Diag *d = &ctx->diags[before];
    /* Never edit lowered names or a wider, synthetic expression. */
    if (!d->col || d->span.end > ctx->srcLen || d->span.begin > d->span.end ||
        d->span.end - d->span.begin != strlen(bad) ||
        memcmp(ctx->src + d->span.begin, bad, strlen(bad))) return;
    d->replacement = pick.name;
    d->help = arenaPrintf(ctx->arena, "did you mean `%s`?", pick.name);
    d->note = NULL;
}

/** @brief Resolve both source locations, emit enabled warnings immediately and queue distinct
 * errors up to the context limit. */
void ctxReport(Ctx *c, Diag d) {
    locateDiag(c, &d);
    if (d.related) {
        Ctx *other = d.related->source ? d.related->source : c;
        Diag *r = &d.related->location;
        locateDiag(other, r);
        if (!r->col || (other == c && r->span.begin == d.span.begin &&
            r->span.end == d.span.end)) d.related = NULL;
    }
    if (!d.code) d.code = d.warning ? "W0100" : "E0100";
    if (!d.category) d.category = "frontend";
    if (d.warning) {
        if (c->noWarn) return;
        ++c->warnCount;
        Buf out;
        bufInit(&out, c->arena);
        renderOneDiag(c, &out, &d);
        fputs(bufCstr(&out), stderr);
        return;
    }
    c->hasError = true;
    for (int i = 0; i < c->diagCount; ++i) {
        Diag *prev = &c->diags[i];
        if (prev->line == d.line && prev->col == d.col && prev->span.end == d.span.end && !strcmp(prev->code, d.code) &&
            !strcmp(prev->msg, d.msg)) return;
    }
    if (c->diagCount == EXTC_MAX_DIAGS) { c->diagOverflow = true; return; }
    if (d.note) d.note = arenaPrintf(c->arena, "%s", d.note);
    c->diags[c->diagCount++] = d;
}

/** @brief Report a formatted error at an exact source span with an optional explanatory note. */
void ctxErrorAt(Ctx *c, int line, SourceSpan span, const char *note, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ctxReport(c, (Diag){.line=line, .span=span, .note=note, .msg=diagFormat(c->arena, fmt, ap)});
    va_end(ap);
}

/** @brief Record an error at a line and byte column. A missing column leaves only the line
 * highlighted. */
void ctxError(Ctx *c, int line, int col, const char *note, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ctxReport(c, (Diag){.line=line, .col=col, .note=note, .msg=diagFormat(c->arena, fmt, ap)});
    va_end(ap);
}

/** @brief Format an optional warning using the diagnostic context's output mode. */
void ctxWarn(Ctx *c, int line, int col, const char *note, const char *fmt, ...) {
    if (c->noWarn) return;
    va_list ap;
    va_start(ap, fmt);
    ctxReport(c, (Diag){.line=line, .col=col, .warning=true, .note=note, .msg=diagFormat(c->arena, fmt, ap)});
    va_end(ap);
}

/** @brief Render queued errors in insertion order and emit a single limit diagnostic if any
 * were omitted. */
void ctxRenderDiag(Ctx *c, Buf *out) {
    for (int i = 0; i < c->diagCount; ++i) renderOneDiag(c, out, &c->diags[i]);
    if (c->diagOverflow)
        renderOneDiag(c, out, &(Diag){.code="E0000", .category="limit",
            .msg=arenaPrintf(c->arena, "too many errors; stopped after %d", EXTC_MAX_DIAGS)});
}

/** @brief Emit all buffered errors without consuming them. Text goes to stderr and JSON to
 * stdout. */
void ctxFlushErrors(Ctx *c) {
    Buf out;
    bufInit(&out, c->arena);
    ctxRenderDiag(c, &out);
    fputs(bufCstr(&out), stderr);
}

/* ------------------------------------------------------- C identifier names */

/**
 * @brief Is this identifier a C keyword, one of `bool`/`true`/`false`, or the GNU
 * `asm`/`typeof` that gnu11 accepts by default?
 *
 * extC names must work as C names, so they have to avoid this vocabulary. Three
 * groups collide: C keywords (extC accepts `fn double(...)`, but the generated C
 * would not compile and the error would point into code the user never wrote),
 * `bool`/`true`/`false` from `<stdbool.h>` (macros in the generated C), and the GNU
 * `asm`/`typeof` that gnu11 lets through by default. Rule: a name in extC source is
 * never rewritten; only names in the generated C get a suffix.
 *
 * The table is NULL-terminated and scanned linearly; it is small enough that a
 * lookup structure would only add code.
 *
 * @param name  Identifier to test.
 * @return      `true` when the generated C must rename it (codegen adds a suffix).
 */
bool cIdentIsKeyword(const char *name) {
    static const char *KW[] = {
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "inline", "int", "long", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
        "unsigned", "void", "volatile", "while",
        "_Bool", "_Complex", "_Imaginary",
        "_Alignas", "_Alignof", "_Atomic", "_Generic", "_Noreturn",
        "_Static_assert", "_Thread_local",
        "bool", "true", "false",
        "asm", "typeof",
        NULL
    };
    for (size_t i = 0; KW[i]; i++)
        if (strcmp(KW[i], name) == 0) return true;
    return false;
}

/**
 * @brief Read a whole file into the arena and NUL-terminate it.
 *
 * `n + 1` bytes are requested for the length reported by `ftell`; a short read ends
 * the buffer at the bytes actually read, and `outLen` reports that number.
 *
 * @param a       Arena that provides the memory.
 * @param path    File to read.
 * @param outLen  Receives the byte count, excluding the final NUL; may be `NULL`.
 * @return        The buffer, or `NULL` when the file cannot be opened, sought, or sized.
 */
char *readWholeFile(Arena *a, const char *path, size_t *outLen) {
    FILE *f = hostOpen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)arenaAlloc(a, (size_t)n + 1);
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    if (outLen) *outLen = got;
    return buf;
}

/** @brief Verify source spelling before publishing a name. Synthesized expressions
 * and implicit conversions must never turn into phantom reference locations. */
ExtcLocation editorLocation(Ctx *c, SourceSpan span, const char *name) {
    if (!c || !c->editor || !name || !*name || span.end <= span.begin || span.end > c->srcLen)
        return (ExtcLocation){0};
    size_t n = strlen(name);
    if (span.end-span.begin < n || memcmp(c->src + span.end-n, name, n))
        return (ExtcLocation){0};
    size_t start = span.end-n;
    if (start != span.begin && c->src[start-1] != ':' && c->src[start-1] != '.')
        return (ExtcLocation){0};
    indexSource(c);
    int line = sourceLine(c, start);
    return (ExtcLocation){c->path, (uint32_t)start, span.end, line-1,
                         utf16Column(c,line,start), utf16Column(c,line,span.end)};
}

/** @brief Keep the full MIR extent in bytes and an anchor for editor hints. */
ExtcLocation editorExtent(Ctx *c, SourceSpan span) {
    if (!c || !c->editor || span.begin>=span.end || span.end>c->srcLen)
        return (ExtcLocation){0};
    indexSource(c);
    int line=sourceLine(c,span.begin);
    size_t stop=span.end;
    if ((size_t)line<c->lineCount && stop>=c->lineStarts[line])
        stop=c->lineStarts[line]-1;
    return (ExtcLocation){c->path,span.begin,span.end,line-1,
        utf16Column(c,line,span.begin),utf16Column(c,line,stop)};
}
