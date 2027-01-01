/** @brief Read one bounded decimal operand of the lexical dictionary. */
static bool imageNumber(const char **cursor, const char *end, size_t *out) {
    const char *p = *cursor;
    size_t value = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        value = value * 10 + (unsigned)(*p++ - '0');
        if (value > 64u * 1024 * 1024) return false;
    }
    if (p == *cursor || p == end) return false;
    *cursor = p;
    *out = value;
    return true;
}

/** @brief Expand a staged spelling dictionary. Preserve source offsets, never
 * deserialize compiler pointers, token kinds, privileges or proof results. */
static char *expandImage(Arena *a, const char *src, size_t *len) {
    const char *end = src + *len, *p = src + sizeof("!extc-staged-v1 ") - 1;
    size_t total;
    if (!imageNumber(&p, end, &total) || *p++ != ' ' || end - p < 65 || p[64] != '\n') return NULL;
    const char *expected = p;
    p += 65;
    Sha256 h;
    unsigned char digest[32];
    char hex[65];
    sha256Init(&h);
    sha256Update(&h, p, end - p);
    sha256Final(&h, digest);
    sha256Hex(digest, hex);
    if (memcmp(expected, hex, 64)) return NULL;
    char *out = arenaAlloc(a, total + 1);
    size_t used = 0;
    Vec dict;
    vecInit(&dict, a, sizeof(SourceSpan));
    while (p < end) {
        if (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') {
            if (used >= total) return NULL;
            out[used++] = *p++;
            continue;
        }
        size_t n;
        if (!imageNumber(&p, end, &n)) return NULL;
        const char *text;
        if (*p == ':') {
            p++;
            if (!n || n > (size_t)(end - p) || n > total - used) return NULL;
            text = p;
            p += n;
            *(SourceSpan *)vecPush(&dict) = (SourceSpan){(uint32_t)used, (uint32_t)(used + n)};
        } else if (*p == ';' && n < dict.len) {
            p++;
            SourceSpan *s = vecAt(&dict, n);
            text = out + s->begin;
            n = s->end - s->begin;
            if (n > total - used) return NULL;
        } else return NULL;
        memcpy(out + used, text, n);
        used += n;
    }
    if (used != total || memchr(out, 0, total)) return NULL;
    out[used] = 0;
    *len = used;
    return out;
}
