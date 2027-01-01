/* File system operations for std::fs. Distinct from the small open-only provider.
 * Negative status codes are translated at the std::sys::file boundary. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <string.h>

enum {
    EXTC_FS_EXISTS = -1, EXTC_FS_MISSING = -2, EXTC_FS_NOT_DIR = -3,
    EXTC_FS_DENIED = -4, EXTC_FS_INVALID = -5, EXTC_FS_LONG = -6,
    EXTC_FS_DEVICE = -7, EXTC_FS_POSITION = -8, EXTC_FS_LINK = -9,
    EXTC_FS_COMPTIME = -10, EXTC_FS_DIRECTORY = -11,
    EXTC_FS_REG = 1, EXTC_FS_DIR = 2, EXTC_FS_SYMLINK = 3, EXTC_FS_OTHER = 4
};
static int64_t extc_fs_errno(int e) {
    switch (e) {
        case EEXIST: return EXTC_FS_EXISTS;
        case ENOENT: return EXTC_FS_MISSING;
        case ENOTDIR: return EXTC_FS_NOT_DIR;
        case EPERM: case EACCES: return EXTC_FS_DENIED;
        case EINVAL: return EXTC_FS_INVALID;
        case ENAMETOOLONG: return EXTC_FS_LONG;
        case EXDEV: return EXTC_FS_DEVICE;
        case EISDIR: return EXTC_FS_DIRECTORY;
#ifdef ELOOP
        case ELOOP: return EXTC_FS_LINK;
#endif
        default: return -1024 - (int64_t)e;
    }
}
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <direct.h>
typedef wchar_t ExtcPathChar;
static int64_t extc_fs_winerr(DWORD e) {
    switch (e) {
        case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return EXTC_FS_EXISTS;
        case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return EXTC_FS_MISSING;
        case ERROR_DIRECTORY: return EXTC_FS_NOT_DIR;
        case ERROR_ACCESS_DENIED: return EXTC_FS_DENIED;
        case ERROR_INVALID_NAME: case ERROR_NO_UNICODE_TRANSLATION: return EXTC_FS_INVALID;
        case ERROR_FILENAME_EXCED_RANGE: return EXTC_FS_LONG;
        case ERROR_NOT_SAME_DEVICE: return EXTC_FS_DEVICE;
        default: return -1024 - (int64_t)e;
    }
}
static int64_t extc_fs_win_kind(DWORD attr) {
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) return EXTC_FS_SYMLINK;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return EXTC_FS_DIR;
    return EXTC_FS_REG;
}
#else
#include <dirent.h>
#include <unistd.h>
typedef char ExtcPathChar;
static int64_t extc_fs_kind(mode_t m) {
    if (S_ISREG(m)) return EXTC_FS_REG;
    if (S_ISDIR(m)) return EXTC_FS_DIR;
    if (S_ISLNK(m)) return EXTC_FS_SYMLINK;
    return EXTC_FS_OTHER;
}
#endif

/* Directory observations and mutations are not replayable file content reads.
 * Fail explicitly instead of allowing an untracked build-time dependency. */
static int64_t extc_fs_path(const uint8_t *path, int64_t len, ExtcPathChar *out) {
    if (extc_ct_mode()) return EXTC_FS_COMPTIME;
    if (len <= 0) return EXTC_FS_INVALID;
    if (len >= 4096) return EXTC_FS_LONG;
    if (memchr(path, 0, (size_t)len)) return EXTC_FS_INVALID;
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path, (int)len, out, 4095);
    if (n <= 0) return extc_fs_winerr(GetLastError());
    out[n] = 0;
#else
    memcpy(out, path, (size_t)len);
    out[len] = 0;
#endif
    return 0;
}

/* A trailing slash makes POSIX lstat/open follow the last symlink.
 * Strip it for no-follow operations, preserving filesystem roots. */
static bool extc_fs_trim_dir(ExtcPathChar *p) {
#ifdef _WIN32
    size_t n = wcslen(p), orig = n;
    while (n > 1 && (p[n-1] == L'/' || p[n-1] == L'\\')) {
        if (n == 3 && p[1] == L':') break;
        p[--n] = 0;
    }
#else
    size_t n = strlen(p), orig = n;
    while (n > 1 && p[n-1] == '/') p[--n] = 0;
#endif
    return n != orig;
}

/* Inspect the final component without following a symlink. */
int64_t extc_fs_metadata(const uint8_t *path, int64_t len, int64_t *size) {
    ExtcPathChar p[4096];
    int64_t e = extc_fs_path(path, len, p);
    if (e) return e;
    bool needsDir = extc_fs_trim_dir(p);
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &data)) return extc_fs_winerr(GetLastError());
    *size = (int64_t)(((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow);
    int64_t kind = extc_fs_win_kind(data.dwFileAttributes);
#else
    struct stat st;
    if (lstat(p, &st)) return extc_fs_errno(errno);
    *size = (int64_t)st.st_size;
    int64_t kind = extc_fs_kind(st.st_mode);
#endif
    if (needsDir && kind != EXTC_FS_DIR && kind != EXTC_FS_SYMLINK) return EXTC_FS_NOT_DIR;
    return kind;
}

int64_t extc_fs_mkdir(const uint8_t *path, int64_t len) {
    ExtcPathChar p[4096];
    int64_t e = extc_fs_path(path, len, p);
    if (e) return e;
#ifdef _WIN32
    return CreateDirectoryW(p, NULL) ? 0 : extc_fs_winerr(GetLastError());
#else
    return mkdir(p, 0777) ? extc_fs_errno(errno) : 0;
#endif
}

int64_t extc_fs_create(const uint8_t *path, int64_t len) {
    ExtcPathChar p[4096];
    int64_t e = extc_fs_path(path, len, p);
    if (e) return e;
#ifdef _WIN32
    int fd = _wopen(p, _O_BINARY | _O_WRONLY | _O_CREAT | _O_EXCL | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
#else
    int fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
#endif
    return fd < 0 ? extc_fs_errno(errno) : fd;
}

int64_t extc_fs_replace(const uint8_t *source, int64_t n, const uint8_t *dest, int64_t m) {
    ExtcPathChar from[4096], to[4096];
    int64_t e = extc_fs_path(source, n, from);
    if (e) return e;
    e = extc_fs_path(dest, m, to);
    if (e) return e;
#ifdef _WIN32
    return MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : extc_fs_winerr(GetLastError());
#else
    return rename(from, to) ? extc_fs_errno(errno) : 0;
#endif
}

int64_t extc_fs_seek(int32_t fd, int64_t offset, int32_t origin) {
    int base = origin == 0 ? SEEK_SET : origin == 1 ? SEEK_CUR : SEEK_END;
#ifdef _WIN32
    int64_t pos = _lseeki64(fd, offset, base);
#else
    if ((int64_t)(off_t)offset != offset) return EXTC_FS_POSITION;
    off_t pos = lseek(fd, (off_t)offset, base);
#endif
    if (pos < 0) return errno == EINVAL ? EXTC_FS_POSITION : extc_fs_errno(errno);
    return (int64_t)pos;
}

/* The caller supplies a reusable name buffer. No native dirent or filename
 * pointer crosses this boundary. next returns bytes, 0 at EOF, <0 on error. */
#ifdef _WIN32
typedef struct {
    HANDLE handle;
    WIN32_FIND_DATAW item;
    bool first;
} ExtcDirectory;
#else
typedef DIR ExtcDirectory;
#endif

uint8_t *extc_fs_dir_open(const uint8_t *path, int64_t len, int64_t *error) {
    ExtcPathChar p[4099];
    *error = extc_fs_path(path, len, p);
    if (*error) return NULL;
    extc_fs_trim_dir(p);
#ifdef _WIN32
    DWORD attr = GetFileAttributesW(p);
    if (attr == INVALID_FILE_ATTRIBUTES) { *error = extc_fs_winerr(GetLastError()); return NULL; }
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) { *error = EXTC_FS_LINK; return NULL; }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) { *error = EXTC_FS_NOT_DIR; return NULL; }
    size_t n = wcslen(p);
    if (p[n-1] != L'/' && p[n-1] != L'\\' && p[n-1] != L':') p[n++] = L'\\';
    p[n++] = L'*'; p[n] = 0;
    ExtcDirectory *d = malloc(sizeof(*d));
    if (!d) { *error = extc_fs_errno(ENOMEM); return NULL; }
    d->handle = FindFirstFileW(p, &d->item);
    if (d->handle == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND) { *error = extc_fs_winerr(e); free(d); return NULL; }
    }
    d->first = true;
#else
    int fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { *error = extc_fs_errno(errno); return NULL; }
    ExtcDirectory *d = fdopendir(fd);
    if (!d) { *error = extc_fs_errno(errno); close(fd); return NULL; }
#endif
    return (uint8_t *)d;
}

int64_t extc_fs_dir_next(const uint8_t *handle, uint8_t *name, int64_t capacity, int64_t *kind) {
    ExtcDirectory *d = (ExtcDirectory *)handle;
    if (capacity < 1 || capacity > INT_MAX) return EXTC_FS_INVALID;
    for (;;) {
#ifdef _WIN32
        if (d->handle == INVALID_HANDLE_VALUE) return 0;
        if (!d->first && !FindNextFileW(d->handle, &d->item)) {
            DWORD e = GetLastError();
            return e == ERROR_NO_MORE_FILES ? 0 : extc_fs_winerr(e);
        }
        d->first = false;
        const wchar_t *s = d->item.cFileName;
        if (s[0] == L'.' && (!s[1] || (s[1] == L'.' && !s[2]))) continue;
        *kind = extc_fs_win_kind(d->item.dwFileAttributes);
        int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, (int)wcslen(s),
                                    (char *)name, (int)capacity, NULL, NULL);
        return n > 0 ? n : extc_fs_winerr(GetLastError());
#else
        errno = 0;
        struct dirent *item = readdir(d);
        if (!item) return errno ? extc_fs_errno(errno) : 0;
        const char *s = item->d_name;
        if (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2]))) continue;
        size_t n = strlen(s);
        if (n > (size_t)capacity) return EXTC_FS_LONG;
#if defined(DT_REG) || defined(__APPLE__)
        if (item->d_type == DT_REG) *kind = EXTC_FS_REG;
        else if (item->d_type == DT_DIR) *kind = EXTC_FS_DIR;
        else if (item->d_type == DT_LNK) *kind = EXTC_FS_SYMLINK;
        else if (item->d_type != DT_UNKNOWN) *kind = EXTC_FS_OTHER;
        else
#endif
        {
            struct stat st;
            if (fstatat(dirfd(d), s, &st, AT_SYMLINK_NOFOLLOW)) return extc_fs_errno(errno);
            *kind = extc_fs_kind(st.st_mode);
        }
        memcpy(name, s, n);
        return (int64_t)n;
#endif
    }
}

int64_t extc_fs_dir_close(const uint8_t *handle) {
    ExtcDirectory *d = (ExtcDirectory *)handle;
#ifdef _WIN32
    int64_t e = 0;
    if (d->handle != INVALID_HANDLE_VALUE && !FindClose(d->handle)) e = extc_fs_winerr(GetLastError());
    free(d);
    return e;
#else
    return closedir(d) ? extc_fs_errno(errno) : 0;
#endif
}

/* Read from an absolute offset. The exclusively borrowed Windows CRT
 * stream has no pread. Restore its physical offset, including read-ahead. */
int64_t extc_fs_read_at(int32_t fd, int64_t offset, uint8_t *dst, int64_t n) {
    if (offset < 0 || n < 0) return EXTC_FS_POSITION;
    if (n == 0) return 0;
#ifdef _WIN32
    int64_t pos = _lseeki64(fd, 0, SEEK_CUR);
    if (pos < 0) return extc_fs_errno(errno);
    if (_lseeki64(fd, offset, SEEK_SET) < 0) return extc_fs_errno(errno);
    int got = _read(fd, dst, n > INT_MAX ? INT_MAX : (unsigned)n);
    int err = errno;
    if (_lseeki64(fd, pos, SEEK_SET) < 0) return -12;
    return got < 0 ? extc_fs_errno(err) : got;
#else
    if ((int64_t)(off_t)offset != offset) return EXTC_FS_POSITION;
    ssize_t got;
    do { got = pread(fd, dst, n > INT_MAX ? INT_MAX : (size_t)n, (off_t)offset); }
    while (got < 0 && errno == EINTR);
    return got < 0 ? extc_fs_errno(errno) : (int64_t)got;
#endif
}
