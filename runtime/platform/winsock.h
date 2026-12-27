#ifdef _WIN32
#define EXTC_WINSOCK 1
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
/* The public close ABI takes an i32 CRT descriptor, while SOCKET is
 * pointer-sized and uses closesocket. Assign separate, nonnegative IDs to
 * live sockets. A stale poll registration cannot follow handle reuse. */
typedef struct ExtcWinSocket {
    struct ExtcWinSocket *next;
    SOCKET handle;
    int32_t id;
} ExtcWinSocket;
enum { EXTC_SOCKET_BASE = 0x40000000, EXTC_SOCKET_BUCKETS = 257 };
static SRWLOCK extc_socket_guard = SRWLOCK_INIT;
static ExtcWinSocket *extc_socket_ids[EXTC_SOCKET_BUCKETS];
static int32_t extc_next_socket = EXTC_SOCKET_BASE;
static inline ExtcWinSocket **extc_socket_slot(int32_t id) {
    ExtcWinSocket **at = &extc_socket_ids[id % EXTC_SOCKET_BUCKETS];
    while (*at && (*at)->id != id) at = &(*at)->next;
    return at;
}
static inline int32_t extc_socket_attach(ExtcWinSocket *s, SOCKET handle) {
    AcquireSRWLockExclusive(&extc_socket_guard);
    do {
        s->id = extc_next_socket;
        extc_next_socket = s->id == INT32_MAX ? EXTC_SOCKET_BASE : s->id + 1;
    } while (*extc_socket_slot(s->id));
    s->handle = handle;
    s->next = extc_socket_ids[s->id % EXTC_SOCKET_BUCKETS];
    extc_socket_ids[s->id % EXTC_SOCKET_BUCKETS] = s;
    ReleaseSRWLockExclusive(&extc_socket_guard);
    return s->id;
}
static inline SOCKET extc_native_socket(int64_t id) {
    if (id < EXTC_SOCKET_BASE || id > INT32_MAX) return INVALID_SOCKET;
    AcquireSRWLockShared(&extc_socket_guard);
    ExtcWinSocket *s = *extc_socket_slot((int32_t)id);
    SOCKET handle = s ? s->handle : INVALID_SOCKET;
    ReleaseSRWLockShared(&extc_socket_guard);
    return handle;
}
static inline int extc_socket_detach(ExtcWinSocket *s) {
    AcquireSRWLockExclusive(&extc_socket_guard);
    *extc_socket_slot(s->id) = s->next;
    ReleaseSRWLockExclusive(&extc_socket_guard);
    return closesocket(s->handle);
}
static void extc_wsa_finish(void) { WSACleanup(); }
static BOOL CALLBACK extc_wsa_start(PINIT_ONCE once, PVOID arg, PVOID *ctx) {
    (void)once; (void)arg; (void)ctx;
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data)) return FALSE;
    if (!atexit(extc_wsa_finish)) return TRUE;
    WSACleanup();
    return FALSE;
}
static inline bool extc_wsa_ready(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    return InitOnceExecuteOnce(&once, extc_wsa_start, NULL, NULL) != FALSE;
}
/* A connected loopback pair lets WSAPoll observe both sockets and channels
 * without changing a user's blocking mode or borrowing user buffers. */
static inline int extc_win_pair(SOCKET pair[2]) {
    if (!extc_wsa_ready()) return -1;
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return -1;
    SOCKET writer = INVALID_SOCKET, reader = INVALID_SOCKET;
    struct sockaddr_in addr = {0}, peer = {0}, local = {0};
    int size = sizeof addr;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, (struct sockaddr *)&addr, size) ||
        getsockname(listener, (struct sockaddr *)&addr, &size) || listen(listener, 1)) goto fail;
    writer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (writer == INVALID_SOCKET || connect(writer, (struct sockaddr *)&addr, size) ||
        getsockname(writer, (struct sockaddr *)&local, &size)) goto fail;
    reader = accept(listener, (struct sockaddr *)&peer, &size);
    if (reader == INVALID_SOCKET || peer.sin_port != local.sin_port ||
        peer.sin_addr.s_addr != local.sin_addr.s_addr) goto fail;
    closesocket(listener);
    pair[0] = reader;
    pair[1] = writer;
    return 0;
fail:
    closesocket(listener);
    if (writer != INVALID_SOCKET) closesocket(writer);
    if (reader != INVALID_SOCKET) closesocket(reader);
    return -1;
}
#endif
