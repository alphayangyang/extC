/** @file product.c
 *  @brief Source names embedded in built programs and emitted C.
 */
#include "product.h"
#include <string.h>

/** @brief Recognize directory boundaries using the host file name syntax. */
static bool separator(char ch) {
#ifdef _WIN32
    return ch == '/' || ch == '\\';
#else
    return ch == '/';
#endif
}

/** @brief Apply at most one directory or file mapping, preserving virtual compiler names. */
const char *productSourcePath(Arena *arena, const CPathRule *rules, const char *file) {
    if (!file || !rules || file[0] == '<') return file;
    for (const CPathRule *r = rules; r; r = r->next) {
        if (!r->length || strncmp(file, r->from, r->length)) continue;
        const char *tail = file + r->length;
        if (*tail && !separator(*tail) && !separator(tail[-1])) continue;
        while (separator(*tail)) ++tail;
        if (!*tail) return r->to;
        if (!*r->to) return tail;
        const char *join = separator(r->to[strlen(r->to) - 1]) ? "" : "/";
        return arenaPrintf(arena, "%s%s%s", r->to, join, tail);
    }
    return file;
}
