/* POSIX pipes for std::proc. Higher-level ownership, deadlines, cancellation
 * and output limits stay in extC. No descriptor is retained here. */
#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

/* Keep both ends out of 0..2 even when the parent started with closed stdio.
 * dup2 in the child then unconditionally installs usable descriptors. */
int32_t extc_proc_pipe(int32_t *ends) {
    int fd[2];
#ifdef __linux__
    if (pipe2(fd, O_CLOEXEC) < 0) return -1;
#else
    if (pipe(fd) < 0) return -1;
#endif
    for (int i = 0; i < 2; ++i) {
        if (fd[i] < 3) {
            int high = fcntl(fd[i], F_DUPFD_CLOEXEC, 3);
            if (high < 0) goto fail;
            close(fd[i]);
            fd[i] = high;
        }
#ifndef __linux__
        else if (fcntl(fd[i], F_SETFD, FD_CLOEXEC) < 0) goto fail;
#endif
    }
    ends[0] = fd[0];
    ends[1] = fd[1];
    return 0;
fail:
    close(fd[0]);
    close(fd[1]);
    return -1;
}

int32_t extc_proc_nonblock(int32_t fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* -2 means retry against the original budget. HUP/ERR still need a final
 * read/write, since a closed pipe may have unread bytes before EOF. */
int32_t extc_proc_poll(int32_t r, int32_t w, int32_t ms) {
    struct pollfd fds[] = {{r, POLLIN, 0}, {w, POLLOUT, 0}};
    int n = poll(fds, 2, ms);
    if (n < 0) return errno == EINTR ? -2 : -1;
    return (fds[0].revents ? 1 : 0) | (fds[1].revents ? 2 : 0);
}

static inline int64_t extc_proc_io(ssize_t n) {
    if (n >= 0) return n;
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ? -2 : -1;
}

int64_t extc_proc_read(int32_t fd, uint8_t *dst, int64_t len) {
    return extc_proc_io(read(fd, dst, (size_t)len));
}

int64_t extc_proc_write(int32_t fd, const uint8_t *src, int64_t len) {
    return extc_proc_io(write(fd, src, (size_t)len));
}

int32_t extc_proc_interrupted(void) { return errno == EINTR; }
#endif
