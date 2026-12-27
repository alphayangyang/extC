#ifndef EXTC_HOST_H
#define EXTC_HOST_H
#include <stddef.h>
#include <string.h>
#include "host_path.h"
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif !defined(_WIN32)
#include <unistd.h>
#endif

/* Never use a truncated executable path for implicit stdlib lookup. */
static inline int hostExecutable(char *path, size_t cap) {
#ifdef _WIN32
    WCHAR wide[32768];
    DWORD n = GetModuleFileNameW(NULL, wide, 32768);
    if (!n || n >= 32768) return -1;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, path, (int)cap, NULL, NULL);
    if (!bytes) return -1;
    hostSlashes(path);
    return bytes - 1;
#elif defined(__APPLE__)
    uint32_t bytes = (uint32_t)cap;
    return _NSGetExecutablePath(path, &bytes) ? -1 : (int)strlen(path);
#else
    return (int)readlink("/proc/self/exe", path, cap);
#endif
}
#endif
