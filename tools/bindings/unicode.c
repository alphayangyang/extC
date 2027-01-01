#include <glib.h>
#include <stdint.h>
#include <string.h>

// GLib's UTF-8 transforms stop at U+0000. Transform each non-NUL run,
// preserving separators (including trailing and adjacent zeros).
void *extcUcTransform(const uint8_t *src, int64_t len, int32_t upper, int64_t *size) {
    if (len < 0 || (uint64_t)len > G_MAXSSIZE || (!src && len)) return NULL;
    const char *p = src ? (const char *)src : "";
    GString *joined = NULL;
    for (;;) {
        const char *zero = memchr(p, 0, (size_t)len);
        gssize n = zero ? zero - p : (gssize)len;
        if (!g_utf8_validate(p, n, NULL)) break;
        char *part = upper ? g_utf8_strup(p, n) : g_utf8_normalize(p, n, G_NORMALIZE_NFC);
        if (!part) break;
        if (!zero && !joined) {
            *size = (int64_t)strlen(part);
            return part;
        }
        if (!joined) joined = g_string_new(NULL);
        g_string_append(joined, part);
        g_free(part);
        if (!zero) {
            *size = (int64_t)joined->len;
            return g_string_free(joined, FALSE);
        }
        g_string_append_c(joined, '\0');
        len -= n + 1;
        p = zero + 1;
    }
    if (joined) g_string_free(joined, TRUE);
    return NULL;
}
void extcUcCopy(void *src, uint8_t *dst, int64_t len) {
    if (len > 0) memcpy(dst, src, (size_t)len);
}
void extcUcFree(void *p) { g_free(p); }
