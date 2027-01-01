/** @brief Standard library lexical images are local compiler inputs.
 * A tape records spelling offsets and literal values, never pointers or
 * permission decisions. Each parser receives its own mutable Token vector. */
#define TAPE_MAGIC "!extc-tokens-v1\n"

#ifdef EXTC_TAPE_WRITER
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
/** @brief Encode a small unsigned integer in groups of seven bits. */
static void tapePut(Buf *b, uint64_t v) {
    while (v >= 128) {
        bufPutc(b, (char)(128 | (v & 127)));
        v >>= 7;
    }
    bufPutc(b, (char)v);
}

/** @brief Retain exact source positions but omit non-token comment contents. */
static int tapeWrite(Ctx *ctx, Vec *tokens) {
    Buf out;
    bufInit(&out, ctx->arena);
    size_t n = ctx->srcLen;
    if (ctx->hasError || n > (64u << 20) || tokens->len > (1u << 20)) return 1;
    tapePut(&out, n);
    tapePut(&out, tokens->len);
    size_t last = 0;
    for (size_t i = 0; i < tokens->len; i++) {
        Token *t = vecAt(tokens, i);
        size_t start = t->span.begin, end = t->span.end;
        if (start < last || end < start || end > n) return 1;
        tapePut(&out, t->kind);
        tapePut(&out, start-last);
        tapePut(&out, end-start);
        tapePut(&out, t->line);
        tapePut(&out, t->col);
        for (; last < start; last++) {
            char c = ctx->src[last];
            bufPutc(&out, c == '\n' || c == '\r' || c == '\t' ? c : ' ');
        }
        bufPutn(&out, ctx->src+start, end-start);
        last = end;
        if (end-start == t->len && !memcmp(ctx->src+start, t->text, t->len)) {
            tapePut(&out, 0);
        } else {
            tapePut(&out, t->len+1);
            bufPutn(&out, t->text, t->len);
        }
        if (t->kind == TK_FLOAT) {
            uint64_t bits;
            memcpy(&bits, &t->fval, sizeof bits);
            tapePut(&out, bits);
        } else if (t->kind == TK_INT || t->kind == TK_PUNCT) tapePut(&out, t->uval);
    }
    if (last != n) return 1;
    Sha256 h;
    unsigned char bytes[32];
    char hex[65];
    sha256Init(&h);
    sha256Update(&h, out.data, out.len);
    sha256Final(&h, bytes);
    sha256Hex(bytes, hex);
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) < 0) return 1;
#endif
    if (printf(TAPE_MAGIC "%s", hex) < 0) return 1;
    return fwrite(out.data, 1, out.len, stdout) == out.len ? 0 : 1;
}
#else
/** @brief Read one unsigned operand without overflowing the destination. */
static bool tapeGet(const unsigned char **cursor, const unsigned char *end, uint64_t *value) {
    uint64_t v = 0;
    for (int shift = 0; shift <= 63 && *cursor < end; shift += 7) {
        unsigned byte = *(*cursor)++;
        if (shift == 63 && byte > 1) return false;
        v |= (uint64_t)(byte & 127) << shift;
        if (byte < 128) { *value = v; return true; }
    }
    return false;
}

/** @brief Rebuild the diagnostic buffer and parser inputs before any checking. */
static bool tapeRead(Ctx *ctx, Vec *tokens) {
    size_t header = sizeof TAPE_MAGIC-1;
    if (ctx->srcLen < header+64) return false;
    const unsigned char *p = (const unsigned char *)ctx->src + header + 64;
    const unsigned char *end = (const unsigned char *)ctx->src + ctx->srcLen;
    Sha256 h;
    unsigned char bytes[32];
    char hex[65];
    sha256Init(&h);
    sha256Update(&h, p, (size_t)(end-p));
    sha256Final(&h, bytes);
    sha256Hex(bytes, hex);
    if (memcmp(ctx->src+header, hex, 64)) return false;
    uint64_t n, count;
    if (!tapeGet(&p,end,&n) || n > (64u << 20) || !tapeGet(&p,end,&count) ||
        count < 2 || count > (1u << 20) || n+count*6 > (size_t)(end-p)) return false;
    char *src = arenaAlloc(ctx->arena, n+1);
    src[n] = 0;
    tokens->data = arenaAllocZero(tokens->arena, count*sizeof(Token));
    tokens->len = tokens->cap = count;
    size_t last = 0;
    for (size_t i = 0; i < count; i++) {
        uint64_t kind, gap, width, line, col, extra;
        if (!tapeGet(&p,end,&kind) || kind > TK_WIDE_INT ||
            (kind == TK_EOF) != (i+1 == count) ||
            (i+2 == count && kind != TK_NEWLINE) ||
            !tapeGet(&p,end,&gap) || gap > n-last ||
            !tapeGet(&p,end,&width) || width > n-last-gap ||
            !tapeGet(&p,end,&line) || !line || line > INT32_MAX ||
            !tapeGet(&p,end,&col) || !col || col > INT32_MAX ||
            gap+width > (size_t)(end-p)) return false;
        Token *t = vecAt(tokens, i);
        t->kind = (TokenKind)kind;
        t->line = (int)line;
        t->col = (int)col;
        memcpy(src+last, p, gap+width);
        p += gap+width;
        last += gap;
        t->span = (SourceSpan){last, last+width};
        if (!tapeGet(&p,end,&extra) || (extra && extra-1 > (size_t)(end-p))) return false;
        t->len = extra ? extra-1 : width;
        t->text = arenaStrndup(ctx->arena, extra ? (const char *)p : src+last, t->len);
        if (extra) p += extra-1;
        last += width;
        if (kind == TK_FLOAT || kind == TK_INT || kind == TK_PUNCT) {
            uint64_t bits;
            if (!tapeGet(&p,end,&bits)) return false;
            if (kind == TK_FLOAT) memcpy(&t->fval, &bits, sizeof bits);
            else {
                t->uval = bits;
                if (kind == TK_INT) t->ival = (long long)bits;
            }
        }
    }
    if (last != n || p != end) return false;
    ctx->src = src;
    ctx->srcLen = n;
    return true;
}
#endif
