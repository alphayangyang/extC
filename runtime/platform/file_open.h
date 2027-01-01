/* std::sys::io uses stable flag values independent of the host C library. */
#include <fcntl.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif
static void extc_ct_checkOpen(const char *p, int writing);
static void extc_ct_noteOpen(const char *p, int writing);
int64_t extc_file_open_cstr(const uint8_t *path, int64_t flags, int64_t mode) {
    const char *p = (const char *)path;
#if defined(__linux__)
    int f = (int)flags;
#else
    if (flags & ~(int64_t)(3 | 64 | 512 | 1024)) return -1;
    int f = (int)(flags & 3);
    if (flags & 64) f |= O_CREAT;
    if (flags & 512) f |= O_TRUNC;
    if (flags & 1024) f |= O_APPEND;
#endif
    int writing = (f & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0;
    extc_ct_checkOpen(p, writing);
#ifdef _WIN32
    wchar_t wide[4096];
    int fd = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, wide, 4096)
        ? _wopen(wide, f | _O_BINARY, (mode & 0200) ? _S_IREAD | _S_IWRITE : _S_IREAD) : -1;
#else
    int fd = open(p, f, (mode_t)mode);
#endif
    if (fd < 0) extc_ct_noteOpen(p, writing);
    return fd;
}
int64_t extc_file_open_at(const uint8_t *path, int64_t len, int64_t flags, int64_t mode) {
    uint8_t p[4096];
    if (len <= 0 || len >= (int64_t)sizeof p || memchr(path, 0, (size_t)len)) return -1;
    memcpy(p, path, (size_t)len);
    p[len] = 0;
    return extc_file_open_cstr(p, flags, mode);
}
