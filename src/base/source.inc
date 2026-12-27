/* File-relative, half-open byte offsets. Build the line index only for files
 * needing a diagnostic or a fragment lookup. A final newline starts an empty line. */
static void indexSource(Ctx *c) {
    if (c->lineStarts) return;
    size_t count = 1;
    for (size_t i = 0; i < c->srcLen; ++i) count += c->src[i] == '\n';
    c->lineStarts = arenaAlloc(c->arena, count * sizeof *c->lineStarts);
    c->lineStarts[0] = 0;
    c->lineCount = 1;
    for (size_t i = 0; i < c->srcLen; ++i)
        if (c->src[i] == '\n') c->lineStarts[c->lineCount++] = i + 1;
}

size_t ctxOffset(Ctx *c, int line, int col) {
    indexSource(c);
    if (line <= 0 || (size_t)line > c->lineCount || col <= 0) return SIZE_MAX;
    size_t end = (size_t)line < c->lineCount ? c->lineStarts[line] - 1 : c->srcLen;
    size_t start = c->lineStarts[line - 1];
    return (size_t)(col - 1) <= end - start ? start + col - 1 : SIZE_MAX;
}

static int sourceLine(Ctx *c, size_t pos) {
    size_t lo = 0, hi = c->lineCount;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (c->lineStarts[mid] <= pos) lo = mid;
        else hi = mid;
    }
    return (int)lo + 1;
}

/* Decode one scalar without reading beyond the range. A malformed byte takes
 * one cell and one UTF-16 unit, and cannot make a diagnostic invalid JSON. */
static unsigned readScalar(const char *s, size_t *pos, size_t end) {
    unsigned ch = (unsigned char)s[(*pos)++];
    if (ch < 128) return ch;
    if (ch < 0xc2 || ch > 0xf4) return 0xfffd;
    unsigned n = ch < 0xe0 ? 1 : ch < 0xf0 ? 2 : 3;
    unsigned cp = ch & (0x3f >> n);
    if (end - *pos < n) return 0xfffd;
    for (unsigned k = 0; k < n; ++k) {
        unsigned b = (unsigned char)s[*pos + k];
        if ((b & 0xc0) != 0x80) return 0xfffd;
        cp = (cp << 6) | (b & 0x3f);
    }
    if ((n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) ||
        cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return 0xfffd;
    *pos += n;
    return cp;
}

static unsigned cellWidth(unsigned cp) {
    if (cp < 128) return 1;
    static const struct { unsigned lo, hi, cells; } ranges[] = {
#include "diag_width.inc"
    };
    size_t lo = 0, hi = sizeof ranges / sizeof *ranges;
    while (lo < hi) {
        size_t mid = lo + (hi-lo)/2;
        if (cp < ranges[mid].lo) hi = mid;
        else if (cp > ranges[mid].hi) lo = mid+1;
        else return ranges[mid].cells;
    }
    return 1;
}

static size_t utf16Column(Ctx *c, int line, size_t pos) {
    size_t n = 0;
    for (size_t i = c->lineStarts[line-1]; i < pos;)
        n += readScalar(c->src, &i, pos) > 0xffff ? 2 : 1;
    return n;
}

static void locateDiag(Ctx *c, Diag *d) {
    indexSource(c);
    size_t pos = ctxOffset(c, d->line, d->col);
    if (d->span.end > d->span.begin && d->span.end <= c->srcLen) {
        pos = d->span.begin;
        d->line = sourceLine(c, pos);
        d->col = (int)(pos - c->lineStarts[d->line - 1]) + 1;
    } else if (pos != SIZE_MAX) {
        size_t end = pos;
        if (end < c->srcLen && c->src[end] != '\n' && c->src[end] != '\r')
            readScalar(c->src, &end, c->srcLen);
        d->span = (SourceSpan){pos, end};
    } else {
        d->col = 0;
        d->span = (SourceSpan){0};
    }
}

static void jsonLocation(Ctx *c, Buf *out, const Diag *d) {
    if (!d->col) return;
    size_t begin = d->span.begin, end = d->span.end;
    int last = sourceLine(c, end);
    bufPrintf(out, ",\"byteStart\":%zu,\"byteEnd\":%zu,\"endLine\":%d,\"endCol\":%zu,"
                   "\"utf16Start\":%zu,\"utf16End\":%zu",
              begin, end, last, end - c->lineStarts[last-1] + 1,
              utf16Column(c, d->line, begin), utf16Column(c, last, end));
}

static void renderSource(Ctx *c, Buf *out, const Diag *d) {
    if (d->line < 1 || (size_t)d->line > c->lineCount) return;
    size_t start = c->lineStarts[d->line-1];
    size_t end = (size_t)d->line < c->lineCount ? c->lineStarts[d->line]-1 : c->srcLen;
    if (end > start && c->src[end-1] == '\r') --end;
    size_t cells = 0, before = 0, mark = 0;
    bufPuts(out, "  ");
    for (size_t i = start; i < end;) {
        size_t at = i;
        unsigned cp = readScalar(c->src, &i, end);
        unsigned width = cp == '\t' ? 4 - cells % 4 : cellWidth(cp);
        if (cp == '\t') bufPutn(out, "    ", width);
        else if (cp < 32 || cp == 127) bufPutc(out, '?');
        else if (cp == 0xfffd) bufPuts(out, "\xef\xbf\xbd");
        else bufPutn(out, c->src + at, i - at);
        if (at < d->span.begin) before += width;
        else if (at < d->span.end) mark += width;
        cells += width;
    }
    bufPutc(out, '\n');
    if (!d->col) return;
    bufPuts(out, "  ");
    for (size_t k = 0; k < before; ++k) bufPutc(out, ' ');
    bufPutc(out, '^');
    for (size_t k = 1; k < mark; ++k) bufPutc(out, '~');
    bufPutc(out, '\n');
}
