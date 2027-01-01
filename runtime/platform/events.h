/* The scheduler owns each poller. It passes i64 tags and borrows the
 * caller's output buffer only for the duration of wait. */
#include <limits.h>
#ifdef _WIN32
#include <io.h>
typedef SOCKET ExtcSocket;
#define EXTC_BAD_SOCKET INVALID_SOCKET
#define extc_close_socket closesocket
typedef struct {
    WSAPOLLFD *poll;
    struct ExtcWatch { int64_t id, tag; } *tags;
    size_t count, capacity, cursor;
} ExtcPoll;
#else
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <errno.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#endif
typedef int ExtcSocket;
static inline int extc_native_socket(int64_t fd) { return (int)fd; }
#define EXTC_BAD_SOCKET (-1)
#define extc_close_socket close
#endif

/* A poller or socket belongs to the invoking program until explicit close.
 * Discard runs after the last worker has joined. */
typedef struct ExtcEndpoint {
    struct ExtcEndpoint *next;
    int64_t fd;
    bool loop;
#ifdef _WIN32
    ExtcWinSocket socket;
    ExtcPoll set;
#endif
} ExtcEndpoint;

static inline ExtcEndpoint **extc_endpoint_bucket(int64_t fd) {
    return &extc_storage->endpoints[(uint64_t)fd % 257];
}
static int extc_endpoint_release(ExtcEndpoint *e) {
#ifdef _WIN32
    if (e->loop) {
        extc_rt_free(e->set.poll);
        extc_rt_free(e->set.tags);
    }
    return extc_socket_detach(&e->socket);
#else
    return close((int)e->fd);
#endif
}
static void extc_endpoint_discard(void *p) {
    (void)extc_endpoint_release(p);
}
static inline int64_t extc_keep_endpoint(ExtcSocket fd, bool loop) {
    if (fd == EXTC_BAD_SOCKET) return -1;
    ExtcEndpoint *e = extc_owned(1, sizeof *e, true);
    if (!e) { extc_close_socket(fd); return -1; }
#ifdef _WIN32
    e->fd = extc_socket_attach(&e->socket, fd);
#else
    e->fd = fd;
#endif
    e->loop = loop;
    extc_on_discard(e, extc_endpoint_discard);
    extc_lock_storage();
    ExtcEndpoint **head = extc_endpoint_bucket(e->fd);
    e->next = *head;
    *head = e;
    extc_unlock_storage();
    return e->fd;
}
static inline int32_t extc_endpoint_close(int32_t fd) {
    extc_lock_storage();
    ExtcEndpoint **at = extc_endpoint_bucket(fd);
    while (*at && (*at)->fd != fd) at = &(*at)->next;
    ExtcEndpoint *e = *at;
    if (e) *at = e->next;
    extc_unlock_storage();
    if (!e) {
#ifdef _WIN32
        return fd < 0 || fd >= EXTC_SOCKET_BASE ? -1 : _close(fd);
#else
        return close(fd);
#endif
    }
    int rc = extc_endpoint_release(e);
    extc_disown(e);
    return rc;
}

#ifdef _WIN32
/* A socket gives this set a distinct closeable identity. No operation is
 * outstanding after wait, including a timeout. */
static inline ExtcPoll *extc_poll_set(int64_t ep) {
    extc_lock_storage();
    ExtcEndpoint *e = *extc_endpoint_bucket(ep);
    while (e && e->fd != ep) e = e->next;
    ExtcPoll *set = e && e->loop ? &e->set : NULL;
    extc_unlock_storage();
    return set;
}
int64_t extc_epoll_new(void) {
    if (!extc_wsa_ready()) return -1;
    return extc_keep_endpoint(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP), true);
}
static int extc_watch(int64_t ep, int64_t fd, bool read, int64_t tag, bool replace) {
    ExtcPoll *s = extc_poll_set(ep);
    SOCKET handle = extc_native_socket(fd);
    if (!s || handle == INVALID_SOCKET) return -1;
    size_t i = 0;
    while (i < s->count && s->tags[i].id != fd) ++i;
    if (i < s->count && !replace) return -1;
    if (i == s->capacity) {
        size_t cap = i ? i * 2 : 8;
        if (cap < i || cap > ULONG_MAX || cap > SIZE_MAX / sizeof *s->poll ||
            cap > SIZE_MAX / sizeof *s->tags) return -1;
        WSAPOLLFD *poll = extc_rt_realloc(s->poll, cap * sizeof *poll);
        if (!poll) return -1;
        s->poll = poll;
        struct ExtcWatch *tags = extc_rt_realloc(s->tags, cap * sizeof *tags);
        if (!tags) return -1;
        s->tags = tags;
        s->capacity = cap;
    }
    s->poll[i] = (WSAPOLLFD){handle, read ? POLLRDNORM : POLLWRNORM, 0};
    s->tags[i] = (struct ExtcWatch){fd, tag};
    if (i == s->count) ++s->count;
    return 0;
}
static int extc_wait_tags(int64_t ep, int64_t *out, int cap, int timeout) {
    ExtcPoll *s = extc_poll_set(ep);
    if (!s) return -1;
    for (size_t j = 0; j < s->count;) {
        if (extc_native_socket(s->tags[j].id) == s->poll[j].fd) { ++j; continue; }
        --s->count;
        s->poll[j] = s->poll[s->count];
        s->tags[j] = s->tags[s->count];
    }
    if (s->cursor >= s->count) s->cursor = 0;
    if (!s->count) { Sleep(timeout < 0 ? INFINITE : (DWORD)timeout); return 0; }
    int n = WSAPoll(s->poll, (ULONG)s->count, timeout);
    if (n <= 0) return n;
    int used = 0;
    for (size_t j = 0; j < s->count && used < cap; ++j) {
        size_t i = s->cursor++;
        if (s->cursor == s->count) s->cursor = 0;
        if (s->poll[i].revents) out[used++] = s->tags[i].tag;
    }
    return used;
}
#elif defined(__APPLE__)
int64_t extc_epoll_new(void) {
    int fd = kqueue();
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC)) { close(fd); return -1; }
    return extc_keep_endpoint(fd, true);
}
static int extc_watch(int64_t ep, int64_t fd, bool read, int64_t tag, bool replace) {
    struct kevent change;
    if (fd < 0 || ep < 0) return -1;
    if (replace) {
        EV_SET(&change, fd, read ? EVFILT_WRITE : EVFILT_READ, EV_DELETE, 0, 0, NULL);
        if (kevent((int)ep, &change, 1, NULL, 0, NULL) && errno != ENOENT) return -1;
    }
    EV_SET(&change, fd, read ? EVFILT_READ : EVFILT_WRITE, EV_ADD | EV_ENABLE,
           0, 0, (void *)(intptr_t)tag);
    return kevent((int)ep, &change, 1, NULL, 0, NULL);
}
static int extc_wait_tags(int64_t ep, int64_t *out, int cap, int timeout) {
    struct kevent events[64];
    struct timespec interval = {timeout / 1000, (timeout % 1000) * 1000000L};
    int n = kevent((int)ep, NULL, 0, events, cap, timeout < 0 ? NULL : &interval);
    for (int i = 0; i < n; ++i) out[i] = (intptr_t)events[i].udata;
    return n;
}
#else
int64_t extc_epoll_new(void) {
    return extc_keep_endpoint(epoll_create1(EPOLL_CLOEXEC), true);
}
static int extc_watch(int64_t ep, int64_t fd, bool read, int64_t tag, bool replace) {
    struct epoll_event event = {0};
    event.events = read ? EPOLLIN : EPOLLOUT;
    event.data.u64 = (uint64_t)tag;
    int rc = epoll_ctl((int)ep, EPOLL_CTL_ADD, (int)fd, &event);
    if (rc && replace && errno == EEXIST) rc = epoll_ctl((int)ep, EPOLL_CTL_MOD, (int)fd, &event);
    return rc;
}
static int extc_wait_tags(int64_t ep, int64_t *out, int cap, int timeout) {
    struct epoll_event events[64];
    int n = epoll_wait((int)ep, events, cap, timeout);
    for (int i = 0; i < n; ++i) out[i] = (int64_t)events[i].data.u64;
    return n;
}
#endif

int64_t extc_epoll_add(int64_t ep, int64_t fd, int64_t readable, int64_t tag) {
    return extc_watch(ep, fd, readable != 0, tag, false);
}
int64_t extc_epoll_arm(int64_t ep, int64_t fd, int64_t readable, int64_t tag) {
    return extc_watch(ep, fd, readable != 0, tag, true);
}
int64_t extc_epoll_wait_into(int64_t ep, int64_t *out, int64_t cap, int64_t timeout_ms) {
    if (ep < 0 || !out || cap <= 0) return -1;
    int timeout = timeout_ms < 0 ? -1 : timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms;
    int count = cap > 64 ? 64 : (int)cap;
#ifdef _WIN32
    return extc_wait_tags(ep, out, count, timeout);
#else
    /* A signal (including stop/resume on Linux) can interrupt a valid wait.
     * Only a finite, blocking wait needs a clock. Charge every interruption
     * to the original budget, not to the last rounded kernel timeout. */
    struct timespec start;
    if (timeout > 0 && clock_gettime(CLOCK_MONOTONIC, &start)) return -1;
    int remaining = timeout;
    for (;;) {
        int n = extc_wait_tags(ep, out, count, remaining);
        if (n >= 0 || errno != EINTR) return n;
        if (timeout < 0) continue;
        if (timeout == 0) return 0;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
        int64_t elapsed = ((int64_t)now.tv_sec - start.tv_sec) * 1000000000LL
                        + now.tv_nsec - start.tv_nsec;
        if (elapsed >= (int64_t)timeout * 1000000) return 0;
        remaining = timeout - (int)(elapsed / 1000000);
    }
#endif
}
