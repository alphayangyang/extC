/* POSIX adapter for one Forge process. Buffers only cross the ABI by length.
 * The driver owns descriptors. No pointer to an extC object survives a call. */
#ifdef __linux__
#define _GNU_SOURCE
#endif
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#include <mach-o/dyld.h>
#endif
#define _POSIX_C_SOURCE 200809L
#include "sha256.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static FILE *files[4];

static char *pathOf(const uint8_t *p, int64_t n) {
    if (n <= 0 || memchr(p, 0, n)) return NULL;
    return strndup((const char *)p, n);
}

int64_t fqLocation(int32_t which, uint8_t *out, int64_t n) {
    if (!which) return getcwd((char *)out, n) ? (int64_t)strlen((char *)out) : -1;
    if (which == 7) {
#ifdef __APPLE__
        uint32_t size = (uint32_t)n;
        return _NSGetExecutablePath((char *)out, &size) ? -1 : (int64_t)strlen((char *)out);
#else
        ssize_t k = readlink("/proc/self/exe", (char *)out, (size_t)n);
        return k == n ? -1 : k;
#endif
    }
    const char *s = getenv(which == 6 ? "FORGE_EXTC" : which == 2 ? "CC" : which == 3 ? "EXTC_HOST_CC" :
                           which == 4 ? "PATH" : which == 5 ? "EXTC_FORGE_SELFHOST" :
                           "EXTC_FORGE_DIR");
    if (!s) return 0;
    if (strlen(s) >= (size_t)n) return -1;
    memcpy(out, s, strlen(s));
    return (int64_t)strlen(s);
}

int32_t fqExists(const uint8_t *p, int64_t n, int32_t readable) {
    char *path = pathOf(p, n);
    if (!path) return 0;
    struct stat st;
    int ok = readable ? stat(path, &st) == 0 && S_ISREG(st.st_mode) && !access(path, R_OK)
                      : !lstat(path, &st);
    free(path);
    return ok;
}

/* A module lookup follows symlinks. Unlike project creation, a dangling
 * link is a negative probe. Other errors cannot establish absence. */
int32_t fqAbsent(const uint8_t *p, int64_t n) {
    char *path = pathOf(p, n);
    if (!path) return 0;
    struct stat st;
    int missing = stat(path, &st) && (errno == ENOENT || errno == ENOTDIR);
    free(path);
    return missing;
}

int32_t fqSameFile(const uint8_t *left, int64_t n, const uint8_t *right, int64_t m) {
    char *a = pathOf(left, n), *b = pathOf(right, m);
    struct stat x, y;
    int same = a && b && !stat(a, &x) && !stat(b, &y)
            && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
    free(a);
    free(b);
    return same;
}

int32_t fqDigest(const uint8_t *p, int64_t n, int32_t mode, uint8_t *out) {
    Sha256 ctx;
    uint8_t digest[32];
    char hex[65];
    sha256Init(&ctx);
    if (mode == 1) {
        char *path = pathOf(p, n);
        struct stat st;
        FILE *f = path && !stat(path, &st) && S_ISREG(st.st_mode) ? fopen(path, "rb") : NULL;
        free(path);
        if (!f) return 0;
        uint8_t data[32768];
        size_t bytes;
        while ((bytes = fread(data, 1, sizeof data, f)) > 0) sha256Update(&ctx, data, bytes);
        int ok = !ferror(f);
        fclose(f);
        if (!ok) return 0;
    } else if (mode == 2) {
        for (char **v = environ; *v; ++v)
            if (!strncmp(*v, "EXTC_", 5) && strncmp(*v, "EXTC_FORGE_DIR=", 15))
                sha256Update(&ctx, *v, strlen(*v) + 1);
    } else if (mode == 3) {
        for (char **v = environ; *v; ++v)
            if (strncmp(*v, "_=", 2) && strncmp(*v, "CODEX_TOOL_CALL_ID=", 19))
                sha256Update(&ctx, *v, strlen(*v) + 1);
    } else sha256Update(&ctx, p, n);
    sha256Final(&ctx, digest);
    sha256Hex(digest, hex);
    memcpy(out, hex, 64);
    return 1;
}

/* A read uses a single open handle even during concurrent atomic replacement.
 * Slots 1 and 2 are the worker output and its private input manifest. */
int64_t fqOpen(const uint8_t *p, int64_t n, int32_t slot) {
    if (slot < 0 || slot >= 4) return -1;
    if (!slot) {
        char *path = pathOf(p, n);
        if (files[0]) fclose(files[0]);
        files[0] = path ? fopen(path, "rb") : NULL;
        free(path);
    }
    FILE *f = files[slot];
    struct stat st;
    if (!f || fstat(fileno(f), &st) || !S_ISREG(st.st_mode) || st.st_size >= INT64_MAX)
        return -1;
    rewind(f);
    return st.st_size;
}

int32_t fqRead(int32_t slot, uint8_t *p, int64_t n) {
    if (slot < 0 || slot >= 4 || !files[slot]) return 0;
    FILE *f = files[slot];
    files[slot] = NULL;
    int ok = fread(p, 1, n, f) == (size_t)n && !ferror(f);
    fclose(f);
    return ok;
}

static int parents(char *path) {
    for (char *s = path + 1; *s; ++s) if (*s == '/') {
        *s = 0;
        if (mkdir(path, 0777) && errno != EEXIST) return 0;
        *s = '/';
    }
    return 1;
}

int32_t fqParents(const uint8_t *p, int64_t n) {
    char *path = pathOf(p, n);
    int ok = path && parents(path);
    free(path);
    return ok;
}

/* This single-threaded command uses private temporary files. Generated project
 * files should have normal umask-derived modes when published. */
static mode_t creationMode(mode_t mode) {
    mode_t mask = umask(0777);
    umask(mask);
    return mode & ~mask;
}

int32_t fqPublish(const uint8_t *p, int64_t n, const uint8_t *bytes, int64_t len, int32_t project) {
    char *path = pathOf(p, n);
    if (!path || !parents(path)) { free(path); return 0; }
    char *tmp = malloc((size_t)n + 8);
    if (!tmp) { free(path); return 0; }
    memcpy(tmp, path, n);
    memcpy(tmp+n, ".XXXXXX", 8);
    int fd = mkstemp(tmp);
    int ok = 0;
    if (fd >= 0) {
        FILE *f = project && fchmod(fd, creationMode(project == 2 ? 0777 : 0666))
                ? NULL : fdopen(fd,"wb");
        if (f) {
            ok = fwrite(bytes,1,len,f) == (size_t)len;
            if (fclose(f)) ok = 0;
            if (ok) ok = rename(tmp, path) == 0;
        } else close(fd);
        if (!ok) unlink(tmp);
    }
    free(tmp);
    free(path);
    return ok;
}

/* Keep a new tree private until every file was written successfully. */
int32_t fqStage(uint8_t *p, int64_t n) {
    char *path = pathOf(p, n);
    int ok = path && parents(path) && mkdtemp(path);
    if (ok) memcpy(p, path, n);
    free(path);
    return ok;
}

int32_t fqInstall(const uint8_t *src, int64_t n, const uint8_t *dest, int64_t m) {
    char *from = pathOf(src, n), *to = pathOf(dest, m);
    int ok = 0;
    if (from && to && !chmod(from, creationMode(0777))) {
#if defined(__linux__) && defined(RENAME_NOREPLACE)
        ok = renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE) == 0;
#elif defined(__APPLE__)
        ok = renamex_np(from, to, RENAME_EXCL) == 0;
#else
        struct stat st;
        ok = lstat(to, &st) && errno == ENOENT && !rename(from, to);
#endif
    }
    free(from);
    free(to);
    return ok;
}

void fqDiscard(const uint8_t *p, int64_t n) {
    char *path = pathOf(p, n);
    if (path) remove(path);
    free(path);
}

/* The argv vector is already constructed by extC. Only insert the temporary
 * manifest path. Pass stdin directly through, including unsaved overlays. */
int32_t fqWorker(const uint8_t *p, int64_t n, int32_t overlay) {
    if (n < 2 || p[n-1]) return 2;
    char *argv[4110] = {0};
    int argc = 0;
    for (int64_t i = 0; i < n; i += (int64_t)strlen((char *)p+i)+1) {
        if (argc >= 4109) return 2;
        argv[argc++] = (char *)p+i;
    }
    if (argc < 5) return 2;
    if (overlay) {
        files[3] = tmpfile();
        if (!files[3]) return 2;
        uint8_t bytes[16384];
        size_t len;
        while ((len = fread(bytes, 1, sizeof bytes, stdin)) != 0)
            if (fwrite(bytes, 1, len, files[3]) != len) return 2;
        if (ferror(stdin) || fseeko(files[3], 0, SEEK_SET)) return 2;
    }
    char record[] = "/tmp/extc-query-XXXXXX";
    int fd = mkstemp(record);
    if (fd < 0) return 2;
    close(fd);
    argv[3] = record;
    int result = 2;
    files[1] = tmpfile();
    if (files[1]) {
        pid_t pid = fork();
        if (!pid) {
            if (overlay && dup2(fileno(files[3]), STDIN_FILENO) < 0) _exit(2);
            if (dup2(fileno(files[1]), STDOUT_FILENO) < 0) _exit(2);
            execv(argv[0], argv);
            _exit(2);
        }
        if (pid > 0) {
            int status;
            pid_t child;
            do child = waitpid(pid, &status, 0); while (child < 0 && errno == EINTR);
            if (child == pid && WIFEXITED(status)) result = WEXITSTATUS(status);
        }
    }
    files[2] = fopen(record, "rb");
    unlink(record);
    return result;
}
