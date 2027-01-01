#include <zip.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static char *extcZipName(const uint8_t *p, int64_t n) {
    if (!p || n <= 0 || (uint64_t)n >= SIZE_MAX || memchr(p, 0, (size_t)n)) return NULL;
    char *s = malloc((size_t)n + 1);
    if (!s) return NULL;
    memcpy(s, p, (size_t)n);
    s[n] = 0;
    return s;
}
void *extcZipOpen(const uint8_t *p, int64_t n, int32_t create) {
    char *path = extcZipName(p, n);
    if (!path) return NULL;
    zip_t *z = zip_open(path, create ? ZIP_CREATE | ZIP_EXCL : ZIP_RDONLY, NULL);
    free(path);
    return z;
}
void extcZipDiscard(void *z) { zip_discard(z); }
int32_t extcZipCommit(void *z) { return zip_close(z) == 0; }
int32_t extcZipAdd(void *z, const uint8_t *name, int64_t n, const uint8_t *p, int64_t len) {
    if (n > UINT16_MAX || len < 0 || (uint64_t)len > SIZE_MAX || (len && !p)) return 0;
    char *s = extcZipName(name, n);
    if (!s) return 0;
    // libzip reads lazily at zip_close. Do not retain a borrowed extC slice.
    void *buf = len ? malloc((size_t)len) : NULL;
    if (len && !buf) { free(s); return 0; }
    if (len) memcpy(buf, p, (size_t)len);
    zip_source_t *src = zip_source_buffer(z, buf, (zip_uint64_t)len, 1);
    if (!src) { free(buf); free(s); return 0; }
    zip_int64_t idx = zip_file_add(z, s, src, ZIP_FL_ENC_UTF_8);
    free(s);
    if (idx < 0) { zip_source_free(src); return 0; }
    return zip_set_file_compression(z, (zip_uint64_t)idx, ZIP_CM_DEFLATE, 0) == 0;
}
int64_t extcZipCount(void *z) { return zip_get_num_entries(z, 0); }
int64_t extcZipFind(void *z, const uint8_t *name, int64_t n, int64_t *size) {
    if (n > UINT16_MAX) return -1;
    char *s = extcZipName(name, n);
    if (!s) return -1;
    zip_stat_t st;
    zip_stat_init(&st);
    int err = zip_stat(z, s, 0, &st);
    free(s);
    if (err || !(st.valid & ZIP_STAT_SIZE) || !(st.valid & ZIP_STAT_INDEX) ||
        st.size > INT64_MAX || st.index > INT64_MAX) return -1;
    *size = (int64_t)st.size;
    return (int64_t)st.index;
}
int32_t extcZipRead(void *z, int64_t i, uint8_t *out, int64_t n) {
    if (i < 0 || n < 0 || (uint64_t)n > SIZE_MAX || (n && !out)) return 0;
    zip_file_t *f = zip_fopen_index(z, (zip_uint64_t)i, 0);
    if (!f) return 0;
    int64_t done = 0;
    while (done < n) {
        zip_int64_t got = zip_fread(f, out + done, (zip_uint64_t)(n - done));
        if (got <= 0) break;
        done += got;
    }
    uint8_t extra;
    int ok = done == n && zip_fread(f, &extra, 1) == 0;
    return zip_fclose(f) == 0 && ok;
}
