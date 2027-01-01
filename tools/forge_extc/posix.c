/* POSIX primitives for the extC build driver. No project formats, command
 * selection or cache policy here. Paths and argv arrive as counted bytes. */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int64_t fqClock(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) ? 0 :
        (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int order(const struct dirent **a, const struct dirent **b) {
    return strcmp((*a)->d_name, (*b)->d_name);
}

/* The caller can retry a directory read when its buffer was too small. */
int64_t fqList(const uint8_t *p, int64_t n, uint8_t *out, int64_t cap, int32_t canonical) {
    if (n <= 0 || memchr(p, 0, n)) return -1;
    char *path = strndup((const char *)p, n);
    if (!path) return -1;
    if (canonical) {
        char *real = realpath(path, NULL);
        free(path);
        if (!real) return -1;
        int64_t len = (int64_t)strlen(real);
        if (len <= cap) memcpy(out, real, len);
        free(real);
        return len;
    }
    struct dirent **files = NULL;
    int count = scandir(path, &files, NULL, order);
    free(path);
    if (count < 0) return -1;
    int64_t pos = 0;
    for (int i = 0; i < count; ++i) {
        int64_t len = (int64_t)strlen(files[i]->d_name) + 1;
        if (pos + len <= cap) memcpy(out + pos, files[i]->d_name, len);
        pos += len;
        free(files[i]);
    }
    free(files);
    return pos;
}

int32_t fqPath(const uint8_t *p, int64_t n, int32_t op) {
    if (n <= 0 || memchr(p, 0, n)) return -1;
    char *path = strndup((const char *)p, n);
    if (!path) return -1;
    int result = -1;
    if (!op) {
        struct stat st;
        if (lstat(path, &st)) result = errno == ENOENT ? 0 : -1;
        else if (S_ISREG(st.st_mode)) result = 1;
        else if (S_ISDIR(st.st_mode)) result = 2;
    } else if (op == 1) {
        result = !access(path, X_OK);
    } else if (op == 2) {
        int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
            int rc;
            do rc = fcntl(fd, F_SETLKW, &lock); while (rc && errno == EINTR);
            if (!rc) result = fd;
            else close(fd);
        }
    } else if (op == 3) {
        result = !unlink(path) || errno == ENOENT;
    }
    free(path);
    return result;
}

void fqUnlock(int32_t fd) { close(fd); }

int32_t fqHasenv(const uint8_t *p, int64_t n) {
    char *name = strndup((const char *)p, n);
    int present = !name || getenv(name);
    free(name);
    return present;
}

/* cwd, stderr and stdout paths, environment name/value pairs, empty name, argv. */
int32_t fqExecute(const uint8_t *p, int64_t n, int32_t replace) {
    if (n < 6 || p[n-1]) return 2;
    size_t count = 0;
    for (int64_t i = 0; i < n; ++i) count += !p[i];
    char **fields = calloc(count+1, sizeof *fields);
    if (!fields) return 2;
    size_t at = 0;
    for (int64_t i = 0; i < n; i += (int64_t)strlen((char *)p+i)+1)
        fields[at++] = (char *)p+i;
    size_t start = 3;
    while (start < count && *fields[start]) start += 2;
    if (++start >= count || !*fields[start]) { free(fields); return 2; }
    pid_t pid = replace ? 0 : fork();
    if (!pid) {
        if (*fields[0] && chdir(fields[0])) { perror(fields[0]); _exit(2); }
        if (*fields[1] && !freopen(fields[1], "wb", stderr)) _exit(2);
        if (*fields[2] && !freopen(fields[2], "wb", stdout)) _exit(2);
        for (size_t i = 3; i < start - 1; i += 2) {
            int rc = *fields[i+1] ? setenv(fields[i], fields[i+1], 1) : unsetenv(fields[i]);
            if (rc) _exit(2);
        }
        execvp(fields[start], fields+start);
        perror(fields[start]);
        _exit(2);
    }
    free(fields);
    if (pid < 0) return 2;
    int status;
    pid_t child;
    do child = waitpid(pid, &status, 0); while (child < 0 && errno == EINTR);
    if (child != pid) return 2;
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 2;
}
/* Copy an environment entry, reporting the exact length needed on retry. */
int64_t fqGetEnv(const uint8_t *p, int64_t n, uint8_t *out, int64_t cap) {
    if (n <= 0 || memchr(p, 0, n) || memchr(p, '=', n)) return -1;
    char *key = strndup((const char *)p, n);
    if (!key) return -1;
    const char *s = getenv(key);
    free(key);
    if (!s) return -1;
    int64_t len = (int64_t)strlen(s);
    if (len <= cap) memcpy(out, s, len);
    return len;
}
