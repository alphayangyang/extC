#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <tomlc17.h>

void *extcTomlParse(const uint8_t *p, int64_t n) {
    if (n < 0 || n > INT_MAX || (n && (!p || memchr(p, 0, (size_t)n)))) return NULL;
    toml_result_t *doc = malloc(sizeof *doc);
    if (!doc) return NULL;
    *doc = toml_parse(p ? (const char *)p : "", (int)n);
    if (doc->ok) return doc;
    toml_free(*doc);
    free(doc);
    return NULL;
}
void extcTomlFree(void *p) {
    toml_free(*(toml_result_t *)p);
    free(p);
}
void *extcTomlRoot(void *p) { return &((toml_result_t *)p)->toptab; }

// Components are literal table keys. Only an array interprets decimal indexes.
void *extcTomlStep(void *p, const uint8_t *key, int64_t n) {
    const toml_datum_t *d = p;
    if (n < 0 || n > INT_MAX || (n && !key)) return NULL;
    if (d->type == TOML_TABLE) {
        for (int i = 0; i < d->u.tab.size; i++)
            if (d->u.tab.len[i] == n && (!n || !memcmp(d->u.tab.key[i], key, (size_t)n)))
                return &d->u.tab.value[i];
    } else if (d->type == TOML_ARRAY && n) {
        int64_t pos = 0;
        for (int i = 0; i < n; i++) {
            if (key[i] < '0' || key[i] > '9') return NULL;
            pos = pos * 10 + key[i] - '0';
            if (pos >= d->u.arr.size) return NULL;
        }
        return &d->u.arr.elem[pos];
    }
    return NULL;
}
int64_t extcTomlSize(const void *p) {
    const toml_datum_t *d = p;
    if (d->type == TOML_TABLE) return d->u.tab.size;
    if (d->type == TOML_ARRAY) return d->u.arr.size;
    return -1;
}
int64_t extcTomlText(const void *p, int64_t index, uint8_t *out, int64_t cap) {
    const toml_datum_t *d = p;
    const char *s;
    int n;
    if (index == -1 && d->type == TOML_STRING) {
        n = d->u.str.len;
        s = d->u.str.ptr;
    } else if (d->type == TOML_TABLE && index >= 0 && index < d->u.tab.size) {
        n = d->u.tab.len[index];
        s = d->u.tab.key[index];
    } else return -1;
    if (out && n > 0 && cap >= n) memcpy(out, s, (size_t)n);
    return n;
}
int32_t extcTomlInteger(const void *p, int64_t *v) {
    const toml_datum_t *d = p;
    if (d->type != TOML_INT64) return 0;
    *v = d->u.int64;
    return 1;
}
int32_t extcTomlReal(const void *p, double *v) {
    const toml_datum_t *d = p;
    if (d->type != TOML_FP64) return 0;
    *v = d->u.fp64;
    return 1;
}
int32_t extcTomlBoolean(const void *p) {
    const toml_datum_t *d = p;
    return d->type == TOML_BOOLEAN ? (int)d->u.boolean : -1;
}
int32_t extcTomlStamp(const void *p, int32_t *v) {
    const toml_datum_t *d = p;
    int kind;
    switch (d->type) {
        case TOML_DATE: kind = 1; break;
        case TOML_TIME: kind = 2; break;
        case TOML_DATETIME: kind = 3; break;
        case TOML_DATETIMETZ: kind = 4; break;
        default: return 0;
    }
    v[0] = d->u.ts.year; v[1] = d->u.ts.month; v[2] = d->u.ts.day;
    v[3] = d->u.ts.hour; v[4] = d->u.ts.minute; v[5] = d->u.ts.second;
    v[6] = d->u.ts.usec; v[7] = d->u.ts.tz;
    return kind;
}
