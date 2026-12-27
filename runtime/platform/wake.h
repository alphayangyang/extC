/* The channel lock serializes transitions. Only the queue consumes the
 * notification. Pollers borrow the readable endpoint until Arena drop. */
#define EXTC_CHANNEL_WAKE 1
#ifdef _WIN32
typedef struct { SOCKET rx, tx; ExtcWinSocket socket; } ExtcWake;
static inline void extc_wake_init(ExtcWake *w) { w->rx = w->tx = INVALID_SOCKET; }
static inline void extc_wake_destroy(ExtcWake *w) {
    if (w->rx != INVALID_SOCKET) { extc_socket_detach(&w->socket); closesocket(w->tx); }
}
static inline void extc_wake_set(ExtcWake *w, bool ready) {
    if (w->rx == INVALID_SOCKET) return;
    char byte = 1;
    /* A single byte is outstanding. Consume it before the next transition. */
    if ((ready ? send(w->tx, &byte, 1, 0) : recv(w->rx, &byte, 1, 0)) != 1) abort();
}
static inline int64_t extc_wake_open(ExtcWake *w, bool ready) {
    if (w->rx == INVALID_SOCKET) {
        SOCKET pair[2];
        if (extc_win_pair(pair)) return -1;
        w->rx = pair[0];
        w->tx = pair[1];
        extc_socket_attach(&w->socket, w->rx);
        if (ready) extc_wake_set(w, true);
    }
    return w->socket.id;
}
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif
typedef struct { int rx, tx; } ExtcWake;
static inline void extc_wake_init(ExtcWake *w) { w->rx = w->tx = -1; }
static inline void extc_wake_destroy(ExtcWake *w) {
    if (w->rx >= 0) close(w->rx);
    if (w->tx != w->rx) close(w->tx);
}
static inline void extc_wake_set(ExtcWake *w, bool ready) {
    if (w->rx < 0) return;
    uint64_t value = 1;
    ssize_t n;
    do {
        n = ready ? write(w->tx, &value, sizeof value) : read(w->rx, &value, sizeof value);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno != EAGAIN) abort();
}
static inline int64_t extc_wake_open(ExtcWake *w, bool ready) {
    if (w->rx >= 0) return w->rx;
#ifdef __linux__
    w->rx = w->tx = eventfd(ready, EFD_NONBLOCK | EFD_CLOEXEC);
#else
    int ends[2];
    if (pipe(ends)) return -1;
    for (int i = 0; i < 2; ++i) {
        if (fcntl(ends[i], F_SETFD, FD_CLOEXEC) ||
            fcntl(ends[i], F_SETFL, O_NONBLOCK)) {
            close(ends[0]);
            close(ends[1]);
            return -1;
        }
    }
    w->rx = ends[0];
    w->tx = ends[1];
    if (ready) extc_wake_set(w, true);
#endif
    return w->rx;
}
#endif
