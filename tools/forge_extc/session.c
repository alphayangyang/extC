/* Connected subprocess and descriptor operations for the POSIX driver.
 * The worker packet, command selection and response format live in extC. */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <signal.h>

int32_t fqChannel(const uint8_t *cmd, int64_t n, int32_t *fd, int32_t *response) {
    if (n < 3 || cmd[n-1] || strlen((const char *)cmd) + 1 >= (size_t)n) return -1;
    int input[2], output[2];
    if (pipe(input)) return -1;
    if (pipe(output)) { close(input[0]); close(input[1]); return -1; }
    if (fcntl(input[1], F_SETFD, FD_CLOEXEC) || fcntl(output[0], F_SETFD, FD_CLOEXEC)) goto fail;
    pid_t pid = fork();
    if (pid == 0) {
        close(input[1]);
        close(output[0]);
        if (dup2(input[0], 0) < 0 || dup2(output[1], 1) < 0) _exit(2);
        if (input[0] > 1) close(input[0]);
        if (output[1] > 1) close(output[1]);
        const char *path = (const char *)cmd;
        execl(path, path, path+strlen(path)+1, (char *)NULL);
        _exit(2);
    }
    if (pid < 0) goto fail;
    close(input[0]);
    close(output[1]);
    *fd = input[1];
    *response = output[0];
    return pid;
fail:
    close(input[0]); close(input[1]); close(output[0]); close(output[1]);
    return -1;
}

static int writeAll(int fd, const uint8_t *bytes, size_t left) {
    while (left) {
        ssize_t n = write(fd, bytes, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        bytes += n;
        left -= n;
    }
    return 0;
}

int32_t fqPacket(int32_t fd, int32_t response, const uint8_t *p, int64_t len, uint8_t *out, int32_t cap) {
    if (len <= 0 || len > UINT32_MAX || cap < 0) return -1;
    uint32_t size = (uint32_t)len;
    // Each request is single threaded. A dead worker is a protocol error.
    struct sigaction ignore = {0}, previous;
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGPIPE, &ignore, &previous)) return -1;
    int failed = writeAll(fd, (const uint8_t *)&size, sizeof size) || writeAll(fd, p, len);
    if (sigaction(SIGPIPE, &previous, NULL) || failed) return -1;
    if (!cap) return 0;
    for (int i = 0; i < cap; ) {
        ssize_t n = read(response, out+i, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) return -1;
        if (out[i] == '\n') return i;
        ++i;
    }
    return -1;
}

int32_t fqRedirect(int32_t fd, const uint8_t *name, int64_t len) {
    if (fd < 0 || fd > 2 || len < 1 || memchr(name,0,len)) return -1;
    char *p = strndup((const char *)name,len);
    if (!p) return -1;
    fflush(NULL);
    int backup = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    FILE *file = backup < 0 ? NULL : freopen(p,fd ? "wb" : "rb",fd==0 ? stdin : fd==1 ? stdout : stderr);
    free(p);
    if (!file && backup >= 0) close(backup);
    return file ? backup : -1;
}

int32_t fqRestore(int32_t fd, int32_t saved) {
    fflush(NULL);
    int rc = fd >= 0 ? dup2(saved,fd) : 0;
    close(saved);
    return rc;
}
