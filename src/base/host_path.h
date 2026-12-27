#ifndef EXTC_HOST_PATH_H
#define EXTC_HOST_PATH_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <direct.h>
#include <sys/utime.h>
static inline WCHAR *winWide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    WCHAR *w = n ? malloc((size_t)n * sizeof *w) : NULL;
    if (w) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
    return w;
}

static inline void hostSlashes(char *s) {
    for (; *s; ++s) if (*s == '\\') *s = '/';
}

static inline char *hostCwd(char *path, size_t cap) {
    WCHAR cwd[32768];
    DWORD n = GetCurrentDirectoryW(32768, cwd);
    if (!n || n >= 32768 ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, cwd, -1, path, (int)cap, NULL, NULL))
        return NULL;
    hostSlashes(path);
    return path;
}

static inline FILE *hostOpen(const char *path, const char *mode) {
    WCHAR *w = winWide(path);
    if (!w) return NULL;
    WCHAR *flags = winWide(mode);
    FILE *f = flags ? _wfopen(w, flags) : NULL;
    free(flags);
    free(w);
    return f;
}

static inline int hostAbsolute(const char *s) {
    return *s == '/' || *s == '\\' || (*s && s[1] == ':' && (s[2] == '/' || s[2] == '\\'));
}

static inline const char *hostLastSlash(const char *path) {
    const char *a = strrchr(path, '/'), *b = strrchr(path, '\\');
    return b && (!a || b > a) ? b : a;
}
#else
#define hostCwd getcwd
#define hostOpen fopen
#define hostAbsolute(s) ((s)[0] == '/')
#define hostLastSlash(path) strrchr(path, '/')
#endif
#endif
