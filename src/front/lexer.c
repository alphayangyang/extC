/**
 * @file lexer.c
 * @brief Implementation of the scanner declared in lexer.h.
 *
 * lexAll walks ctx->src once and appends one Token per number, identifier, keyword,
 * builtin type name, string literal, newline, or punctuation mark. Every token text is
 * copied into the context arena, so no token outlives the run and the parser never
 * touches the source buffer directly. Nothing here resolves names or checks grammar:
 * that is the parser's job.
 */
#include "lexer.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================ tables */

static const char *KEYWORDS[] = {
    "fn", "let", "var", "if", "else", "while", "for", "return", "match",
    "break", "continue", "struct", "type", "true", "false", "ref", "mut",
    "use",                            /* semantic import: `use std::io` */
    "extern",                         /* C interop: `extern!("libc")` + effect declaration */
    "inline_c",                       /* a function body written in C, standard library only */
    NULL
};

static const char *BUILTIN_TYPES[] = {
    "i8", "i16", "i32", "i64",
    "u8", "u16", "u32", "u64",
    "f32", "f64",
    "bool", "void",
    NULL
};

/* Longer symbols must come before the shorter ones they start with: lexPunct
 * takes the first table entry that matches, so `->` has to be reached before
 * `-`, or a function type would lex as a minus sign. */
static const char *PUNCTS[] = {
    "->", "==", "!=", "<=", ">=", "&&", "||", "...", "..", "::", "=>", "??",
    "+=", "-=", "*=", "/=", "%=", "|>",
    "|", "&", "^", "~", "@",
    "+", "-", "*", "/", "%", "=", "<", ">", "!", "?",
    "(", ")", "{", "}", "[", "]", ",", ":", ";", ".",
    NULL
};

/**
 * @brief Tell whether the first `n` bytes of `s` equal a spelling in `list` byte for byte.
 *
 * The length comparison must come first: `s` is a slice of the source text, so a NUL at
 * `s[n]` is not guaranteed.
 *
 * @param list  NUL-terminated spelling table, e.g. KEYWORDS.
 * @param s     Bytes to test; need not be NUL-terminated.
 * @param n     Byte count to compare.
 * @return      `true` when an entry of exactly `n` bytes matches byte for byte.
 */
static bool inList(const char **list, const char *s, size_t n) {
    for (size_t i = 0; list[i]; i++) {
        if (strlen(list[i]) == n && memcmp(list[i], s, n) == 0) return true;
    }
    return false;
}

/* Identifier-to-reserved-word lookup.
 *
 * `inList` costs a `strlen` plus a `memcmp` per table entry, which for ~50k identifiers times
 * 31 entries was the largest single block of time in the front end. The reserved words are a
 * fixed set, so hash them once into a 64-slot table: one FNV-1a pass over the identifier and
 * one probe answer the same question, and the probe only compares when the hash matches. */
#define WORD_SLOTS 64
typedef struct { const char *text; size_t hash; TokenKind kind; } WordSlot;
static WordSlot wordSlots[WORD_SLOTS];
static bool wordsReady;
/**
 * @brief Hash a spelling with FNV-1a, for the reserved-word table.
 *
 * @param s  Bytes to hash; need not be NUL-terminated.
 * @param n  Byte count.
 * @return   The hash value.
 */
static size_t wordHash(const char *s, size_t n) {
    size_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ull; }
    return h;
}
/**
 * @brief Put one spelling into the reserved-word table, probing for a free slot.
 *
 * The table is filled once at start-up from two fixed lists and never grows, so it cannot fill
 * up; the spelling must outlive the process, which holds for the static lists.
 *
 * @param w  The spelling.
 * @param h  Its hash, from `wordHash`.
 * @param k  The token kind the spelling lexes to.
 */
static void wordPut(const char *w, size_t h, TokenKind k) {
    size_t i = h & (WORD_SLOTS - 1);
    while (wordSlots[i].text) i = (i + 1) & (WORD_SLOTS - 1);
    wordSlots[i].text = w;
    wordSlots[i].hash = h;
    wordSlots[i].kind = k;
}
/**
 * @brief Fill the reserved-word table from `KEYWORDS` and `BUILTIN_TYPES`.
 */
static void wordsInit(void) {
    for (size_t i = 0; KEYWORDS[i]; i++) wordPut(KEYWORDS[i], wordHash(KEYWORDS[i], strlen(KEYWORDS[i])), TK_KEYWORD);
    for (size_t i = 0; BUILTIN_TYPES[i]; i++) wordPut(BUILTIN_TYPES[i], wordHash(BUILTIN_TYPES[i], strlen(BUILTIN_TYPES[i])), TK_TYPE);
    wordsReady = true;
}
/**
 * @brief The kind a spelling lexes to.
 *
 * @param s  Bytes to classify; need not be NUL-terminated.
 * @param n  Byte count.
 * @return   `TK_KEYWORD` for a reserved word, `TK_TYPE` for a builtin type name, and
 *           `TK_IDENT` for anything else.
 */
static TokenKind wordKind(const char *s, size_t n) {
    if (!wordsReady) wordsInit();
    size_t h = wordHash(s, n);
    size_t i = h & (WORD_SLOTS - 1);
    while (wordSlots[i].text) {
        if (wordSlots[i].hash == h) {
            const char *w = wordSlots[i].text;
            if (strlen(w) == n && memcmp(w, s, n) == 0) return wordSlots[i].kind;
        }
        i = (i + 1) & (WORD_SLOTS - 1);
    }
    return TK_IDENT;
}

/**
 * @brief Tell whether `s` is a reserved word (`fn`, `let`, `if`, ...).
 *
 * @param s  Spelling to test.
 * @return   `true` when it is a reserved word (reserved words are TK_KEYWORD).
 */
bool isKeyword(const char *s)     { return inList(KEYWORDS, s, strlen(s)); }

/**
 * @brief Tell whether `s` is a builtin scalar type name (`i32`, `f64`, `bool`, `void`,
 *        ...).
 *
 * @param s  Spelling to test.
 * @return   `true` when it is a builtin type name.
 */
bool isBuiltinType(const char *s) { return inList(BUILTIN_TYPES, s, strlen(s)); }

/* ================================================================ character classes */

/**
 * @brief Tell whether `c` is an ASCII digit.
 *
 * Only ASCII counts; no other digit does, because the source language is ASCII.
 *
 * @param c  Character to test.
 * @return   `true` when it is in 0..9.
 */
static bool isDigit(char c) { return c >= '0' && c <= '9'; }

/**
 * @brief Tell whether `c` is a hexadecimal digit, in either case.
 *
 * @param c  Character to test.
 * @return   `true` when it is a hexadecimal digit.
 */
static bool isHex(char c)   { return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

/**
 * @brief Tell whether `c` may start an identifier: a letter or an underscore.
 *
 * @param c  Character to test.
 * @return   `true` when it may start an identifier.
 */
static bool isAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

/**
 * @brief Tell whether `c` may continue an identifier.
 *
 * @param c  Character to test.
 * @return   `true` when it is a letter, a digit, or an underscore.
 */
static bool isAlnum(char c) { return isAlpha(c) || isDigit(c); }

/* ================================================================ Lexer */

/* Scanning state: the source slice plus the cursor.
 *
 * `line` and `col` are 1-based, and lxAdvance is the only place that updates
 * them -- every token records the position it started at, for diagnostics.
 */
typedef struct {
    Ctx        *ctx;
    const char *src;
    size_t      len;
    size_t      pos;
    int         line, col;
    size_t      base, start;
} Lexer;

/**
 * @brief Return the `k`-th character ahead of the cursor without consuming it.
 *
 * @param lx  Scanner state.
 * @param k   Number of bytes to look ahead; 0 is the current character.
 * @return    That character; '\0' past the end of the source.
 */
static char lxPeek(const Lexer *lx, size_t k) {
    size_t j = lx->pos + k;
    return j < lx->len ? lx->src[j] : '\0';
}

/**
 * @brief Consume one character and advance the line and column counters with it.
 *
 * The cursor may move only through here: `pos` and `line`/`col` have to move together,
 * or every later diagnostic points at the wrong place.
 *
 * @param lx  Scanner state.
 * @return    The consumed character.
 */
static char lxAdvance(Lexer *lx) {
    char c = lx->src[lx->pos++];
    if (c == '\n') { lx->line++; lx->col = 1; }
    else           { lx->col++; }
    return c;
}

/**
 * @brief Append a token built from `text[0..n)` to `out`.
 *
 * The text is copied into the context arena and NUL-terminated. The token's length is
 * kept separately because a literal's contents may contain a NUL byte, so the caller's
 * buffer may be reused.
 *
 * @param lx    Scanner state, which supplies the arena the token text is copied into.
 * @param out   Token vector to append to.
 * @param kind  Token kind to record.
 * @param text  Token bytes; they are copied, so the caller may reuse the buffer.
 * @param n     Token length; 0 is legal and yields empty text.
 * @param line  1-based line number of the token's first character.
 * @param col   1-based column number of the token's first character.
 * @return      The token just pushed, for the caller to fill in `ival` or `fval`.
 */
static Token *lxPushAt(Lexer *lx, Vec *out, TokenKind kind,
                       const char *text, size_t n, int line, int col) {
    Token *t = (Token *)vecPush(out);
    size_t end = lx->base + lx->pos;
    if (end <= UINT32_MAX) t->span = (SourceSpan){lx->base + lx->start, end};
    else t->span = (SourceSpan){0};
    t->kind = kind;
    t->text = arenaStrndup(lx->ctx->arena, text, n);
    t->len  = n;
    t->ival = 0;
    t->uval = 0;
    t->fval = 0.0;
    t->line = line;
    t->col  = col;
    return t;
}

/**
 * @brief Return the most recently pushed token in `out`.
 *
 * @param out  Token vector.
 * @return     The last token; NULL while the vector is still empty.
 */
static Token *lxLast(Vec *out) {
    return out->len ? (Token *)vecAt(out, out->len - 1) : NULL;
}

/* ---------------------------------------------------------------- token kinds */

/*! @brief Is `c` a digit in `radix` (2, 8, 10, or 16), in either case? */
static bool isDigitInRadix(char c, int radix) {
    if (radix == 2) return c == '0' || c == '1';
    if (radix == 8) return c >= '0' && c <= '7';
    if (radix == 16) return isHex(c);
    return isDigit(c);
}

/* The lexer has already validated digits and separators. */
static void lexInteger(Lexer *lx, Vec *out, size_t start, size_t first, unsigned radix,
                       int line, int col) {
    Token *t = lxPushAt(lx, out, TK_INT, lx->src + start, lx->pos - start, line, col);
    unsigned long long v = 0;
    for (size_t i = first; i < lx->pos; ++i) {
        char c = lx->src[i];
        if (c == '_') continue;
        unsigned d = isDigit(c) ? (unsigned)(c - '0') : (unsigned)((c | 32) - 'a' + 10);
        if (v > (ULLONG_MAX - d) / radix) {
            t->kind = TK_WIDE_INT;
            return;
        }
        v = v * radix + d;
    }
    t->uval = v;
    t->ival = (long long)v;
}

/**
 * @brief Lex one number into `out`: a decimal, 0x hexadecimal, 0b binary, or 0o octal
 *        integer, or a float with a fractional part and/or an exponent.
 *
 * `_` may stand between digits to group them (`1_000_000`); it is not part of the value, so
 * the accumulator skips it. It may not lead, trail, or sit next to the radix prefix, which
 * keeps `1_` and `0x_1` from becoming silent typos.
 *
 * Every number produced here is non-negative: a leading `-` is a separate token consumed
 * by the parser. A builtin integer is at most 64 bits. A wider integer
 * remains a distinct token until a type selects its own parser. Keeping
 * the two kinds separate prevents array extents and constant folding
 * from ever reading a truncated prefix. A dot starts a fraction only
 * before a digit, so ranges and field accesses remain unambiguous.
 *
 * @param lx   Cursor, sitting on the first digit.
 * @param out  Token vector to append to.
 */
static void lexNumber(Lexer *lx, Vec *out) {
    int line = lx->line, col = lx->col;
    size_t start = lx->pos;
    bool isFloat = false;

    /* Integer radix prefixes: 0x hexadecimal, 0b binary, 0o octal. */
    int radix = 10;
    if (lxPeek(lx, 0) == '0' && (lxPeek(lx, 1) == 'x' || lxPeek(lx, 1) == 'X')) {
        radix = 16;
    } else if (lxPeek(lx, 0) == '0' && (lxPeek(lx, 1) == 'b' || lxPeek(lx, 1) == 'B')) {
        radix = 2;
    } else if (lxPeek(lx, 0) == '0' && (lxPeek(lx, 1) == 'o' || lxPeek(lx, 1) == 'O')) {
        radix = 8;
    }

    if (radix != 10) {
        lxAdvance(lx);
        lxAdvance(lx);
        size_t digStart = lx->pos;
        for (;;) {
            char c = lxPeek(lx, 0);
            if (c == '_' && lx->pos > digStart && isDigitInRadix(lxPeek(lx, 1), radix)) {
                lxAdvance(lx);
                continue;
            }
            if (!isDigitInRadix(c, radix)) break;
            lxAdvance(lx);
        }

        if (lx->pos == digStart) {
            ctxError(lx->ctx, line, col, NULL,
                     radix == 16 ? "hexadecimal literal needs at least one digit"
                     : radix == 2 ? "binary literal needs at least one digit"
                                  : "octal literal needs at least one digit");
            return;
        }

        lexInteger(lx, out, start, digStart, radix, line, col);
        return;
    }

    while (isDigit(lxPeek(lx, 0)) || (lxPeek(lx, 0) == '_' && isDigit(lxPeek(lx, 1)) &&
                                      lx->pos > start))
        lxAdvance(lx);

    if (lxPeek(lx, 0) == '.' && isDigit(lxPeek(lx, 1))) {
        isFloat = true;
        lxAdvance(lx);
        while (isDigit(lxPeek(lx, 0)) || (lxPeek(lx, 0) == '_' && isDigit(lxPeek(lx, 1))))
            lxAdvance(lx);
    }

    if (lxPeek(lx, 0) == 'e' || lxPeek(lx, 0) == 'E') {
        size_t k = (lxPeek(lx, 1) == '+' || lxPeek(lx, 1) == '-') ? 2 : 1;
        if (isDigit(lxPeek(lx, k))) {
            isFloat = true;
            for (size_t i = 0; i < k; i++) lxAdvance(lx);
            while (isDigit(lxPeek(lx, 0)) || (lxPeek(lx, 0) == '_' && isDigit(lxPeek(lx, 1))))
                lxAdvance(lx);
        }
    }

    if (!isFloat) {
        lexInteger(lx, out, start, start, 10, line, col);
        return;
    }
    size_t len = lx->pos - start;
    Token *t = lxPushAt(lx, out, TK_FLOAT, lx->src + start, len, line, col);
    const char *text = t->text;
    if (memchr(text, '_', len)) {
        char *buf = arenaAlloc(lx->ctx->arena, len + 1);
        size_t n = 0;
        for (size_t i = 0; i < len; ++i) if (text[i] != '_') buf[n++] = text[i];
        buf[n] = 0;
        text = buf;
    }
    t->fval = strtod(text, NULL);
}

/**
 * @brief Lex one identifier, keyword, or builtin type name into `out`.
 *
 * Keywords and builtin type names get their own kinds (TK_KEYWORD, TK_TYPE); every other
 * identifier is TK_IDENT.
 *
 * @param lx    Cursor, sitting on the first identifier character.
 * @param out   Token vector to append to.
 * @param line  Line number of the first character, taken by the caller beforehand.
 * @param col   Column number of the first character, taken by the caller beforehand.
 */
static void lexIdent(Lexer *lx, Vec *out, int line, int col) {
    size_t start = lx->pos;
    while (isAlnum(lxPeek(lx, 0))) lxAdvance(lx);
    size_t n = lx->pos - start;
    const char *text = lx->src + start;

    /* `__` is reserved for compiler-generated names (C reserves it for the implementation
     * too), so a program may not use it; the token is still pushed after the error, so the
     * user sees this one message instead of a following string of unknown-name errors. */
    if (n >= 2 && text[0] == '_' && text[1] == '_')
        ctxError(lx->ctx, line, col,
                 "The compiler gives its own generated names the `__` prefix (C reserves it for the"
                 " implementation too), so a program may not use it.",
                 "identifiers starting with `__` are reserved for the compiler");

    TokenKind kind = wordKind(text, n);

    lxPushAt(lx, out, kind, text, n, line, col);
}

/* `lexEscape` is defined below, and the escape table is shared with character literals,
 * so `lexStringTagged` needs this forward declaration. */
static long lexEscape(Lexer *lx, int line, int col, const char *what);

/**
 * @brief Scan one string literal; for an f-string it also has to watch quotes inside a
 *        slot.
 *
 * A plain `"..."` runs to the next `"`. An f-string (`f"..."`) is different: the
 * expression in a `{ ... }` slot may contain **string literals**, and in `f"c={\"hi\"}"`
 * the `"` belongs to the expression inside the slot, not to the end of the f-string. So
 * when `fstr` is set the scan first follows `{{` / `}}` and the brace depth; inside a slot
 * a `"` or `'` skips the whole literal (escapes included), and the slot's braces do not
 * take part in pairing. The parser then runs the real lexer and parser over the fragment;
 * the slot text itself can be kept verbatim.
 *
 * @param lx    Cursor, sitting on the `f` (when `fstr`) or on the opening quote.
 * @param out   Token vector to append to.
 * @param line  Line the opening quote is on.
 * @param col   Column the opening quote is on.
 * @param fstr  Whether this is an f-string.
 */
static void lexStringTagged(Lexer *lx, Vec *out, int line, int col, bool fstr) {
    lxAdvance(lx);                              /* the opening quote (`f` was already consumed by the caller) */
    size_t start = lx->pos;
    int depth = 0;                              /* brace depth of the slot; always 0 for a non-f-string */

    while (lx->pos < lx->len) {
        char c = lxPeek(lx, 0);
        if (c == '\n') {
            ctxError(lx->ctx, line, col, NULL, fstr ? "unterminated f-string literal"
                                                   : "unterminated string literal");
            return;
        }
        if (c == '\\') {
            /* The escape has to be validated through `lexEscape` (the only judge of
             * "which escapes exist"): passed through to the C backend unchanged, it is
             * rejected outright, e.g. `"\u64"` reports "incomplete universal character
             * name \u64". `lexEscape` has already consumed the escape and its arguments,
             * so this code must not advance again, or it eats one literal character too
             * many. */
            lxAdvance(lx);
            if (lexEscape(lx, line, col, "a string literal") < 0) return;
            continue;
        }
        if (fstr) {
            if (!depth && c == '{' && lxPeek(lx, 1) == '{') { lxAdvance(lx); lxAdvance(lx); continue; }
            if (!depth && c == '}' && lxPeek(lx, 1) == '}') { lxAdvance(lx); lxAdvance(lx); continue; }
            if (c == '{') { depth += 1; lxAdvance(lx); continue; }
            if (c == '}') { if (depth > 0) depth -= 1; lxAdvance(lx); continue; }
            if (depth > 0 && (c == '"' || c == '\'')) {
                /* a literal inside a slot: skip the whole thing; its quotes do not end the f-string */
                char q = c;
                lxAdvance(lx);
                while (lx->pos < lx->len) {
                    char d = lxPeek(lx, 0);
                    if (d == '\n') {
                        ctxError(lx->ctx, line, col, NULL, "unterminated f-string literal");
                        return;
                    }
                    if (d == '\\') { lxAdvance(lx); lxAdvance(lx); continue; }
                    lxAdvance(lx);
                    if (d == q) break;
                }
                continue;
            }
            if (c == '"' && depth == 0) break;
            lxAdvance(lx);
            continue;
        }
        if (c == '"') break;
        lxAdvance(lx);
    }
    if (lx->pos >= lx->len || (fstr && lxPeek(lx, 0) != '"')) {
        ctxError(lx->ctx, line, col, NULL, fstr ? "unterminated f-string literal"
                                               : "unterminated string literal");
        return;
    }

    size_t n = lx->pos - start;
    lxAdvance(lx);  /* Include the closing quote in the raw token range. */
    lxPushAt(lx, out, TK_STRING, lx->src + start, n, line, col);
}

/**
 * @brief Decode one escape sequence to its byte value; on error, report it and return -1.
 *
 * It sits next to `lexChar` so that "which escapes exist" and the error wording live in
 * one place. `\0` is the NUL byte; `\xHH` accepts one or two hexadecimal digits.
 *
 * @param lx    Cursor, sitting on the character to decode after the backslash.
 * @param line  Line the escape is on, for diagnostics.
 * @param col   Column the escape is on, for diagnostics.
 * @param what  Context name used in the error wording (e.g. `string literal`).
 * @return      The byte value the escape stands for; -1 after reporting an unknown escape
 *              or a hex escape that has no digits.
 */
static long lexEscape(Lexer *lx, int line, int col, const char *what) {
    int c = lxPeek(lx, 0);
    lxAdvance(lx);
    switch (c) {
    case 'n': return 10;
    case 't': return 9;
    case 'r': return 13;
    case '0': return 0;
    case '\\': return '\\';
    case '\'': return '\'';
    case '"': return '"';
    case 'a': return 7;
    case 'b': return 8;
    case 'f': return 12;
    case 'v': return 11;
    case 'x': {
        long v = 0;
        int n = 0;
        for (; n < 2; n++) {
            int h = lxPeek(lx, 0);
            int d;
            if (h >= '0' && h <= '9') d = h - '0';
            else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
            else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
            else break;
            v = v * 16 + d;
            lxAdvance(lx);
        }
        if (n == 0) {
            ctxError(lx->ctx, line, col, NULL, "`\\x` needs at least one hex digit");
            return -1;
        }
        return v;
    }
    default:
        ctxError(lx->ctx, line, col, NULL,
                 "unknown escape `\\%c` in %s", c, what);
        return -1;
    }
}

/**
 * @brief Lex one character literal: `'a'`, `'\n'`, `'\x41'`, `'\''`.
 *
 * What it produces is an ordinary **integer literal** carrying the byte value, so neither
 * the parser nor the type checker needs a new branch: `'a'` is `u8(97)` with the noise
 * removed, and the rule "no `char`; a type name carries its width" stays true. The scan
 * first looks for the closing quote on this line (skipping `\\`), which tells
 * "unterminated" apart from "more than one byte", and only then decodes the contents. The
 * token text is the source spelling, so `--dump-tokens` shows what was written; only
 * `ival` is meaningful to the parser.
 *
 * @param lx    Cursor, sitting on the opening quote.
 * @param out   Token vector to append to.
 * @param line  Line number of the opening quote, taken by the caller beforehand.
 * @param col   Column number of the opening quote, taken by the caller beforehand.
 */
static void lexChar(Lexer *lx, Vec *out, int line, int col) {
    size_t start = lx->pos;
    size_t p = start + 1;
    size_t close = 0;
    bool closed = false;
    while (p < lx->len && lx->src[p] != '\n') {
        if (lx->src[p] == '\\') { p += 2; continue; }
        if (lx->src[p] == '\'') { closed = true; close = p; break; }
        p++;
    }
    if (!closed) {
        ctxError(lx->ctx, line, col, NULL, "unterminated character literal");
        return;
    }
    if (close == start + 1) {
        ctxError(lx->ctx, line, col, NULL,
                 "empty character literal (write `'\\''` for the quote itself)");
        return;
    }
    long v;
    if (lx->src[start + 1] == '\\') {
        lx->pos = start + 2;                       /* skip the backslash; lexEscape decodes from just after it */
        v = lexEscape(lx, line, col, "a character literal");
        if (v < 0) return;
        if (lx->pos != close) {
            ctxError(lx->ctx, line, col, NULL,
                     "a character literal holds exactly one byte; use a string literal for"
                     " multi-byte text");
            return;
        }
    } else if (close == start + 2) {
        v = (long)(unsigned char)lx->src[start + 1];
    } else {
        ctxError(lx->ctx, line, col, NULL,
                 "a character literal holds exactly one byte; use a string literal for"
                 " multi-byte text");
        return;
    }
    lx->col = col + (int)(close + 1 - start);
    lx->pos = close + 1;                           /* consume the closing quote along with the literal */
    Token *t = lxPushAt(lx, out, TK_INT, lx->src + start, close + 1 - start, line, col);
    t->ival = v;
    t->uval = (unsigned long long)v;
}

/**
 * @brief Tell whether a spelling is one of the language's punctuation tokens.
 *
 * A string token stores its contents without the quotes (a string literal's text), so a
 * string token whose contents are a closing parenthesis has the same text as the
 * punctuation `)`. The parser must ask this before comparing token text, or that closing
 * parenthesis in `println` is taken as the end of the arguments, while a string whose
 * contents are `x)` is fine -- the difference is one byte.
 *
 * @param value  Spelling to test, e.g. the symbol string `)` or `=>`; NULL and the empty
 *               string are not punctuation.
 * @return       `true` when `value` appears in PUNCTS.
 */
bool lexIsPunct(const char *value) {
    if (!value || !*value) return false;
    for (size_t i = 0; PUNCTS[i]; i++)
        if (strcmp(PUNCTS[i], value) == 0) return true;
    return false;
}

/**
 * @brief Report the byte under the cursor as an unexpected character.
 *
 * Printing it with `%c` would copy one byte of a multi-byte UTF-8 character, so the compiler's
 * own message would stop being valid UTF-8 -- a terminal prints a replacement box, and a tool
 * reading the diagnostics fails to decode them. A whole UTF-8 sequence is copied instead; an
 * unprintable or malformed byte is reported in hex, which needs no encoding.
 *
 * @param lx    Cursor, sitting on the offending byte.
 * @param line  Line number of that byte.
 * @param col   Column number of that byte.
 */
static void lexUnexpectedChar(Lexer *lx, int line, int col) {
    unsigned char b = (unsigned char)lxPeek(lx, 0);
    if (b >= 0x20 && b < 0x7f) {
        ctxError(lx->ctx, line, col, NULL, "unexpected character `%c`", (int)b);
        return;
    }
    int n = 0;
    unsigned cp = 0;
    if ((b & 0xe0) == 0xc0) { n = 2; cp = b & 0x1fu; }
    else if ((b & 0xf0) == 0xe0) { n = 3; cp = b & 0x0fu; }
    else if ((b & 0xf8) == 0xf0) { n = 4; cp = b & 0x07u; }
    bool ok = n > 0;
    for (int i = 1; ok && i < n; i++) {
        unsigned char c = (unsigned char)lxPeek(lx, (size_t)i);
        if ((c & 0xc0) != 0x80) { ok = false; break; }
        cp = (cp << 6) | (c & 0x3fu);
    }
    if (ok)
        ctxError(lx->ctx, line, col, NULL, "unexpected character `%.*s` (U+%04X)", n, lx->src + lx->pos, cp);
    else
        ctxError(lx->ctx, line, col, NULL, "unexpected byte 0x%02X", (unsigned)b);
}

/**
 * @brief Lex one punctuation mark into `out`, taking the first match in the table.
 *
 * The table is tried in order, so a longer symbol must come before the shorter symbol it
 * starts with, or a multi-character entry could never match longest. `<<` and `>>` are
 * deliberately absent: the parser reads them as two adjacent `<` / `>` tokens, which is
 * what lets `box<box<i32>>` close its generic arguments.
 *
 * @param lx    Cursor, sitting on the symbol's first character.
 * @param out   Token vector to append to.
 * @param line  Line number of that character, taken by the caller beforehand.
 * @param col   Column number of that character, taken by the caller beforehand.
 * @return      `true` when a symbol matched and was consumed; otherwise `false` after
 *              reporting "unexpected character" through `ctxError`.
 */
static bool lexPunct(Lexer *lx, Vec *out, int line, int col) {
    for (size_t i = 0; PUNCTS[i]; i++) {
        size_t n = strlen(PUNCTS[i]);
        if (lx->pos + n <= lx->len && memcmp(lx->src + lx->pos, PUNCTS[i], n) == 0) {
            for (size_t k = 0; k < n; k++) lxAdvance(lx);
            lxPushAt(lx, out, TK_PUNCT, PUNCTS[i], n, line, col);
            return true;
        }
    }
    lexUnexpectedChar(lx, line, col);
    return false;
}

/* ------------------------------------------------------------- C bodies */

/**
 * @brief Copy C text into the arena, removing the indentation every non-blank line shares.
 *
 * A C body is written inside an extC function in an extC file, so it is indented by
 * whatever the surrounding extC code uses. The generated C already carries its own
 * indentation, and keeping the source one would make the shape of the body a function of
 * how deep its function happened to sit in the file.
 *
 * @param ctx   Context: supplies the arena.
 * @param text  First byte of the body.
 * @param n     Number of bytes.
 * @return      Arena-owned NUL-terminated copy.
 */
static char *cbodyDedent(Ctx *ctx, const char *text, size_t n, int *line) {
    /* A body that starts on the line after the brace begins with the newline that ended
     * that line: drop it, so the first line of the copy is the first line of C. */
    size_t i = 0;
    while (i < n && (text[i] == 32 || text[i] == 9 || text[i] == 13)) i++;
    if (i < n && text[i] == 10) {
        text += i + 1;
        n -= i + 1;
        (*line)++;
    }
    /* Trailing whitespace belongs to the line of the closing brace, not to the C. */
    while (n > 0 && (text[n - 1] == 32 || text[n - 1] == 9
                     || text[n - 1] == 13 || text[n - 1] == 10))
        n--;
    /* The common indentation is the smallest run of spaces/tabs on a line that has
     * anything else on it. A blank line does not take part: it may be empty. */
    size_t indent = (size_t)-1;
    for (size_t k = 0; k < n; ) {
        size_t lead = 0;
        while (k + lead < n && (text[k + lead] == 32 || text[k + lead] == 9)) lead++;
        size_t end = k + lead;
        while (end < n && text[end] != 10) end++;
        bool blank = true;
        for (size_t j = k + lead; j < end; j++)
            if (text[j] != 13) { blank = false; break; }
        if (!blank && lead < indent) indent = lead;
        k = end < n ? end + 1 : n;
    }
    if (indent == (size_t)-1) indent = 0;

    char *out = (char *)arenaAlloc(ctx->arena, n + 1);
    size_t w = 0;
    for (size_t k = 0; k < n; ) {
        size_t lead = 0;
        while (k + lead < n && (text[k + lead] == 32 || text[k + lead] == 9)) lead++;
        size_t end = k + lead;
        while (end < n && text[end] != 10) end++;
        size_t from = k + (lead < indent ? lead : indent);
        for (size_t j = from; j < end; j++) out[w++] = text[j];
        if (end < n) out[w++] = 10;
        k = end < n ? end + 1 : n;
    }
    out[w] = 0;
    return out;
}

/**
 * @brief Scan the C text of an @c inline_c body and append it as one TK_CBODY token.
 *
 * The body is raw text, not extC tokens: capturing it here is the only place where the
 * source bytes are at hand, and the parser has no offsets to recover the text from later.
 * Braces are counted, and a C string, character literal, or comment hides its braces, so
 * the body ends where a C programmer would say it ends.
 *
 * @param lx    Cursor, sitting just past the @c inline_c keyword.
 * @param out   Token vector to append to.
 * @param line  Line of the keyword, blamed by every diagnostic here.
 * @param col   Column of that keyword.
 * @return      @c true when one TK_CBODY was appended; @c false after reporting an error.
 */
static bool lexCBody(Lexer *lx, Vec *out, int line, int col) {
    const char *need = "`inline_c` is followed by C code in braces: write `inline_c { ... }`";
    /* A keyword on a line of its own is allowed: whitespace and comments between it and
     * the brace are not part of the body. */
    for (;;) {
        if (lx->pos >= lx->len) { ctxError(lx->ctx, line, col, NULL, "%s", need); return false; }
        char c = lxPeek(lx, 0);
        if (c == 32 || c == 9 || c == 13 || c == 10) { lxAdvance(lx); continue; }
        if (c == 47 && lxPeek(lx, 1) == 47) {
            while (lx->pos < lx->len && lxPeek(lx, 0) != 10) lxAdvance(lx);
            continue;
        }
        if (c == 47 && lxPeek(lx, 1) == 42) {
            int l0 = lx->line, c0 = lx->col;
            lxAdvance(lx); lxAdvance(lx);
            while (lx->pos < lx->len && !(lxPeek(lx, 0) == 42 && lxPeek(lx, 1) == 47)) lxAdvance(lx);
            if (lx->pos >= lx->len) {
                ctxError(lx->ctx, l0, c0, NULL, "unterminated block comment");
                return false;
            }
            lxAdvance(lx); lxAdvance(lx);
            continue;
        }
        break;
    }
    if (lxPeek(lx, 0) != 123) { ctxError(lx->ctx, line, col, NULL, "%s", need); return false; }
    lxAdvance(lx);                       /* the opening brace */
    size_t start = lx->pos;
    int bodyLine = lx->line;
    int depth = 1;
    while (lx->pos < lx->len) {
        char c = lxPeek(lx, 0);
        const char qq = 34;              /* a double quote */
        const char sq = 39;              /* a single quote (a C character literal) */
        if (c == qq || c == sq) {
            char q = c;
            lxAdvance(lx);
            while (lx->pos < lx->len) {
                char d = lxPeek(lx, 0);
                if (d == 92) {           /* backslash: the next byte is part of the literal */
                    lxAdvance(lx);
                    if (lx->pos < lx->len) lxAdvance(lx);
                    continue;
                }
                lxAdvance(lx);
                if (d == q || d == 10) break;
            }
            continue;
        }
        if (c == 47 && lxPeek(lx, 1) == 47) {
            while (lx->pos < lx->len && lxPeek(lx, 0) != 10) lxAdvance(lx);
            continue;
        }
        if (c == 47 && lxPeek(lx, 1) == 42) {
            lxAdvance(lx); lxAdvance(lx);
            while (lx->pos < lx->len && !(lxPeek(lx, 0) == 42 && lxPeek(lx, 1) == 47)) lxAdvance(lx);
            if (lx->pos >= lx->len) break;
            lxAdvance(lx); lxAdvance(lx);
            continue;
        }
        if (c == 123) { depth++; lxAdvance(lx); continue; }
        if (c == 125) {
            depth--;
            if (depth == 0) break;
            lxAdvance(lx);
            continue;
        }
        lxAdvance(lx);
    }
    if (depth != 0) {
        ctxError(lx->ctx, line, col,
                 "The brace that closes the body is extC again, so the C text cannot run on past it.",
                 "this `inline_c` body never closes: the brace that ends it is missing");
        return false;
    }
    size_t n = lx->pos - start;
    char *text = cbodyDedent(lx->ctx, lx->src + start, n, &bodyLine);
    lxAdvance(lx);                       /* the closing brace belongs to extC again */
    lx->start = start - 1;
    lxPushAt(lx, out, TK_CBODY, text, strlen(text), bodyLine, col);
    return true;
}

/* ---------------------------------------------------------------- main loop */

/**
 * @brief Scan one stretch of source, appending tokens to `out` and ending with TK_EOF.
 *
 * An f-string (an `f` immediately followed by a quote) uses it to scan the fragments
 * inside its braces: positions start at the given line and column, so a diagnostic in a
 * fragment points back into the file instead of at offset 0 of the fragment. A newline is
 * a real token rather than whitespace: statements end at a newline, and only the parser
 * can say where that matters; a run of newlines collapses into one TK_NEWLINE, and the end
 * of the stream always has one, so the parser needs no end-of-file special case. Line and
 * block comments are skipped here and never reach the parser. A lexical error is reported
 * through `ctxError` and the scan returns early, leaving in `out` the tokens scanned before
 * the error; TK_EOF may be missing.
 *
 * @param ctx    Compilation context: supplies the source text and the arena every token
 *               text is copied into; errors go through `ctxError`, which sets
 *               `ctx->hasError`.
 * @param src    First byte to scan.
 * @param len    Number of bytes to scan.
 * @param line0  Starting line number (1-based).
 * @param col0   Starting column number (1-based).
 * @param out    Vector to append to; the caller initializes it.
 */
void lexRange(Ctx *ctx, const char *src, size_t len, int line0, int col0, Vec *out) {
    size_t base = src == ctx->src ? 0 : ctxOffset(ctx, line0, col0);
    if (base == SIZE_MAX) base = 0;
    Lexer lx = { ctx, src, len, 0, line0, col0, base, 0 };

    while (lx.pos < lx.len) {
        lx.start = lx.pos;
        char c = lxPeek(&lx, 0);
        int line = lx.line, col = lx.col;

        if (c == ' ' || c == '\t' || c == '\r') {
            lxAdvance(&lx);
            continue;
        }

        if (c == '\n') {
            lxAdvance(&lx);
            Token *last = lxLast(out);
            if (!last || last->kind != TK_NEWLINE)
                lxPushAt(&lx, out, TK_NEWLINE, "\n", 1, line, col);
            continue;
        }

        if (c == '/' && lxPeek(&lx, 1) == '/') {
            while (lx.pos < lx.len && lxPeek(&lx, 0) != '\n') lxAdvance(&lx);
            continue;
        }

        if (c == '/' && lxPeek(&lx, 1) == '*') {
            lxAdvance(&lx);
            lxAdvance(&lx);
            while (lx.pos < lx.len && !(lxPeek(&lx, 0) == '*' && lxPeek(&lx, 1) == '/'))
                lxAdvance(&lx);
            if (lx.pos >= lx.len) {
                ctxError(ctx, line, col, NULL, "unterminated block comment");
                return;
            }
            lxAdvance(&lx);
            lxAdvance(&lx);
            continue;
        }

        if (c == '$') {
            /* The ordinal is one token. Never size any storage from this
             * number before the input type and arity have been checked. */
            lxAdvance(&lx);
            if (lxPeek(&lx, 0) == '0') {
                ctxError(ctx, line, col, NULL, "placeholder numbers start at $1 without leading zeroes");
                return;
            }
            size_t slot = 0;
            while (isDigit(lxPeek(&lx, 0))) {
                unsigned digit = (unsigned)(lxPeek(&lx, 0) - '0');
                if (slot > (SIZE_MAX - digit) / 10) {
                    ctxError(ctx, line, col, NULL, "placeholder number is too large");
                    return;
                }
                slot = slot * 10 + digit;
                lxAdvance(&lx);
            }
            if (isAlpha(lxPeek(&lx, 0))) {
                ctxError(ctx, line, col, NULL, "expected $ or a decimal placeholder such as $1");
                return;
            }
            Token *t = lxPushAt(&lx, out, TK_PUNCT, src + lx.start, lx.pos - lx.start, line, col);
            t->uval = slot;
            continue;
        }
        if (isDigit(c))                      { lexNumber(&lx, out); if (ctx->hasError) return; continue; }
        /* `f"..."`: the identifier is exactly `f` and **immediately** precedes a quote,
         * which makes it an f-string. `f` is still a legal identifier on its own
         * (`f "x"`, with a space, is two tokens). */
        if (isAlpha(c)) {
            if (c == 'f' && lx.pos + 1 < lx.len && lx.src[lx.pos + 1] == '"') {
                lxAdvance(&lx);
                lexStringTagged(&lx, out, line, col, true);
                if (ctx->hasError) return;
                Token *ft = lxLast(out);
                if (ft && ft->kind == TK_STRING) ft->kind = TK_FSTRING;
                continue;
            }
            lexIdent(&lx, out, line, col);
            /* §inline_c§ is not a keyword with ordinary tokens after it: the text that follows the brace is C. Only this stage holds the source bytes, so it is captured here. */
            Token *it = lxLast(out);
            if (it && it->kind == TK_KEYWORD && strcmp(it->text, "inline_c") == 0) {
                if (!lexCBody(&lx, out, line, col)) return;
            }
            continue;
        }
        if (c == '"')                        { lexStringTagged(&lx, out, line, col, false); if (ctx->hasError) return; continue; }
        if (c == '\'')                      { lexChar(&lx, out, line, col); if (ctx->hasError) return; continue; }
        if (!lexPunct(&lx, out, line, col))  { return; }
    }

    lx.start = lx.pos;
    /* A statement terminator is always appended at end of file, so the parser needs no
     * end-of-file special case. */
    Token *last = lxLast(out);
    if (!last || last->kind != TK_NEWLINE)
        lxPushAt(&lx, out, TK_NEWLINE, "\n", 1, lx.line, lx.col);
    lxPushAt(&lx, out, TK_EOF, "", 0, lx.line, lx.col);
}

/**
 * @brief Lex all of `ctx->src`, appending tokens to `out`.
 *
 * A thin shell over `lexRange`: `f"..."` needs to scan substrings, so the scanner that
 * does the work takes a range; the whole file is just the case that starts at line 1,
 * column 1.
 *
 * @param ctx  Supplies the source text and the arena every token text is copied into.
 * @param out  Vector to append to; the caller initializes it.
 */
void lexAll(Ctx *ctx, Vec *out) {
    lexRange(ctx, ctx->src, ctx->srcLen, 1, 1, out);
}

/* ================================================================ display */

/**
 * @brief Spelling of a token kind, for diagnostics and `--dump-tokens`, e.g.
 *        TK_IDENT -> `IDENT`.
 *
 * @param k  Token kind.
 * @return   Its name; `?` for an unknown kind.
 */
const char *tokenKindName(TokenKind k) {
    switch (k) {
        case TK_EOF:     return "EOF";
        case TK_NEWLINE: return "NEWLINE";
        case TK_IDENT:   return "IDENT";
        case TK_INT:     return "INT";
        case TK_WIDE_INT:return "WIDE_INT";
        case TK_FLOAT:   return "FLOAT";
        case TK_STRING:  return "STRING";        case TK_FSTRING: return "FSTRING";

        case TK_CBODY:   return "CBODY";
        case TK_KEYWORD: return "KEYWORD";
        case TK_TYPE:    return "TYPE";
        case TK_PUNCT:   return "PUNCT";
    }
    return "?";
}

/**
 * @brief Append one readable line describing `t` to `out`, for `--dump-tokens`.
 *
 * Values are printed by token kind (TK_INT prints `ival` rather than the source
 * spelling), so the output is the token stream the parser sees.
 *
 * @param t    Token to describe.
 * @param out  Buffer that receives the text.
 */
void tokenDescribe(const Token *t, Buf *out) {
    bufPrintf(out, "%4d:%-3d %-8s ", t->line, t->col, tokenKindName(t->kind));
    switch (t->kind) {
        case TK_INT:     bufPrintf(out, "%lld", t->ival); break;
        case TK_FLOAT:   bufPrintf(out, "%g", t->fval); break;
        case TK_NEWLINE: bufPuts(out, "\\n"); break;
        case TK_EOF:     bufPuts(out, "<eof>"); break;
        case TK_CBODY:   bufPrintf(out, "<C body: %zu bytes>", t->len); break;
        case TK_STRING:  bufPrintf(out, "\"%s\"", t->text); break;
        default:         bufPuts(out, t->text); break;
    }
}

/** @brief Reuse character escape semantics on validated literal contents. */
size_t lexStringBytes(Ctx *ctx, const char *text, unsigned char *bytes) {
    Lexer lx = {.ctx = ctx, .src = text, .len = strlen(text)};
    size_t n = 0;
    while (lx.pos < lx.len) {
        unsigned char ch = (unsigned char)lxAdvance(&lx);
        if (ch == '\\') ch = (unsigned char)lexEscape(&lx, 1, 1, "a string literal");
        bytes[n++] = ch;
    }
    return n;
}
