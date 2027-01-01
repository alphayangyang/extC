/* POSIX operations for build workers. Called before any threads are started.
 * Each child has private descriptors and memory. */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

int64_t fqCPUs(void) { return sysconf(_SC_NPROCESSORS_ONLN); }

int64_t fqStamp(const uint8_t *bytes, int64_t n, uint8_t *out, int64_t cap) {
    if (n <= 0 || memchr(bytes, 0, n)) return -1;
    char *path = strndup((const char *)bytes, n);
    struct stat st;
    int ok = path && !stat(path, &st);
    free(path);
    if (!ok) return -1;
#ifdef __APPLE__
    struct timespec m = st.st_mtimespec, c = st.st_ctimespec;
#else
    struct timespec m = st.st_mtim, c = st.st_ctim;
#endif
    int len = snprintf((char *)out, cap, "%ju:%ju:%jd:%jd:%ld:%jd:%ld",
                       (uintmax_t)st.st_dev, (uintmax_t)st.st_ino, (intmax_t)st.st_size,
                       (intmax_t)m.tv_sec, m.tv_nsec, (intmax_t)c.tv_sec, c.tv_nsec);
    return len < cap ? len : -1;
}

int64_t fqPlatform(uint8_t *out, int64_t cap) {
    struct utsname u;
    if (uname(&u)) return -1;
    int len = snprintf((char *)out, cap, "%s/%s", u.sysname, u.machine);
    return len < cap ? len : -1;
}

int32_t fqFork(const uint8_t *err, int64_t n) {
    if (n < 0 || memchr(err, 0, n)) return -1;
    char *path = n ? strndup((const char *)err, n) : NULL;
    if (n && !path) return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0 && path && !freopen(path, "wb", stderr)) _exit(2);
    free(path);
    return pid;
}

void fqFinish(int32_t status) { fflush(NULL); _exit(status); }

int32_t fqWait(int32_t pid, int32_t *code) {
    int status;
    pid_t child;
    do child = waitpid(pid, &status, 0); while (child < 0 && errno == EINTR);
    if (child < 0) return -1;
    *code = WIFEXITED(status) ? WEXITSTATUS(status) :
            WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 2;
    return child;
}

extern char **environ;
int64_t fqEnvironment(uint8_t *out, int64_t cap) {
    int64_t size = 0;
    for (char **p = environ; *p; ++p) {
        size_t n = strlen(*p) + 1;
        if (n > (size_t)(INT64_MAX - size)) return -1;
        if (size + (int64_t)n <= cap) memcpy(out + size, *p, n);
        size += (int64_t)n;
    }
    return size;
}
