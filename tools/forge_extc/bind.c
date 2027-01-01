/* Additional POSIX primitives for short-lived compiler processes. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int32_t fqRedirectInput(const uint8_t *p, int64_t n) {
    if (n <= 0 || memchr(p, 0, n)) return 0;
    char *path = strndup((const char *)p, n);
    int ok = path && freopen(path, "rb", stdin) && !setpgid(0, 0);
    free(path);
    return ok;
}

int32_t fqTimedWait(int32_t pid, int32_t seconds) {
    if (pid <= 0 || seconds <= 0) return -1;
    struct timespec t, delay = {0, 1000000};
    int status;
    int valid = !clock_gettime(CLOCK_MONOTONIC, &t);
    time_t end = valid ? t.tv_sec + seconds : 0;
    long nanos = valid ? t.tv_nsec : 0;
    while (valid) {
        pid_t rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (rc < 0 && errno != EINTR) return -1;
        if (clock_gettime(CLOCK_MONOTONIC, &t) || t.tv_sec > end ||
            (t.tv_sec == end && t.tv_nsec >= nanos)) break;
        nanosleep(&delay, NULL);
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return -2;
}

/* src is a private staging file on the destination filesystem. */
int32_t fqCommitFile(const uint8_t *a, int64_t n, const uint8_t *b, int64_t m, int32_t replace) {
    if (n<=0 || m<=0 || memchr(a,0,n) || memchr(b,0,m)) return 0;
    char *from = strndup((const char *)a,n), *to = strndup((const char *)b,m);
    struct stat st;
    int ok = 0;
    if (from && to) {
        if (!replace) ok = !link(from,to);
        else if (!lstat(to,&st) && S_ISREG(st.st_mode) && !chmod(from,st.st_mode & 0777))
            ok = !rename(from,to);
    }
    free(from);
    free(to);
    return ok;
}
