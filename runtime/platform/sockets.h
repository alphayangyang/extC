/* Level-triggered readiness. A return from recv/send ends the buffer loan.
 * Listener sockets and accepted clients are always nonblocking. */
#ifdef _WIN32
#define EXTC_SEND_FLAGS 0
static inline bool extc_sock_interrupted(void) { return WSAGetLastError() == WSAEINTR; }
#define EXTC_SHUT_WRITE SD_SEND
static inline bool extc_would_block(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static inline ExtcSocket extc_tcp_open(void) {
    return extc_wsa_ready() ? socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) : INVALID_SOCKET;
}
static int extc_native_nonblock(ExtcSocket fd) {
    u_long flag = 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &flag);
}
#else
#define EXTC_SEND_FLAGS MSG_NOSIGNAL
static inline bool extc_sock_interrupted(void) { return errno == EINTR; }
#define EXTC_SHUT_WRITE SHUT_WR
static inline bool extc_would_block(void) { return errno == EAGAIN || errno == EWOULDBLOCK; }
static inline ExtcSocket extc_tcp_open(void) { return socket(AF_INET, SOCK_STREAM, 0); }
static int extc_native_nonblock(ExtcSocket fd) {
    int flags = fcntl((int)fd, F_GETFL, 0);
    return flags < 0 ? -1 : fcntl((int)fd, F_SETFL, flags | O_NONBLOCK);
}
#endif

int64_t extc_sock_nonblock(int64_t fd) {
    return extc_native_nonblock(extc_native_socket(fd));
}
int64_t extc_sock_read(int64_t fd, uint8_t *buf, int64_t n) {
    if (n < 0) return -1;
    return recv(extc_native_socket(fd), (char *)buf, n > INT_MAX ? INT_MAX : (int)n, 0);
}
int64_t extc_sock_write(int64_t fd, uint8_t *buf, int64_t n) {
    if (n < 0) return -1;
    return send(extc_native_socket(fd), (const char *)buf, n > INT_MAX ? INT_MAX : (int)n, EXTC_SEND_FLAGS);
}
int64_t extc_sock_read_why(int64_t fd, uint8_t *buf, int64_t n) {
    if (n < 0) return -1001;
    int64_t rc;
    do { rc = extc_sock_read(fd, buf, n); } while (rc < 0 && extc_sock_interrupted());
    return rc >= 0 ? rc : extc_would_block() ? -1000 : -1001;
}
int64_t extc_sock_write_why(int64_t fd, uint8_t *buf, int64_t n) {
    if (n < 0) return -1001;
    int64_t rc;
    do { rc = extc_sock_write(fd, buf, n); } while (rc < 0 && extc_sock_interrupted());
    return rc >= 0 ? rc : extc_would_block() ? -1000 : -1001;
}
int64_t extc_sock_write_from(int64_t fd, uint8_t *buf, int64_t from, int64_t n) {
    return from < 0 ? -1 : extc_sock_write(fd, buf + from, n);
}
int64_t extc_sock_shutdown_wr(int64_t fd) {
    return shutdown(extc_native_socket(fd), EXTC_SHUT_WRITE);
}
int64_t extc_sock_pair(int64_t *out) {
    if (!out) return -1;
    ExtcSocket pair[2];
#ifdef _WIN32
    if (extc_win_pair(pair)) return -1;
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
#endif
    int64_t a = extc_keep_endpoint(pair[0], false);
    if (a < 0) { extc_close_socket(pair[1]); return -1; }
    int64_t b = extc_keep_endpoint(pair[1], false);
    if (b < 0) { extc_endpoint_close((int32_t)a); return -1; }
    out[0] = a;
    out[1] = b;
    return 0;
}
int64_t extc_sock_nodelay(int64_t fd) {
    int one = 1;
    return setsockopt(extc_native_socket(fd), IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
}
int64_t extc_sock_timeout(int64_t fd, int64_t ms) {
    if (ms < 0) return -1;
#ifdef _WIN32
    DWORD value = ms > UINT32_MAX ? UINT32_MAX : (DWORD)ms;
#else
    struct timeval value = {ms / 1000, (int)(ms % 1000) * 1000};
#endif
    if (setsockopt(extc_native_socket(fd), SOL_SOCKET, SO_RCVTIMEO, (const char *)&value, sizeof value)) return -1;
    return setsockopt(extc_native_socket(fd), SOL_SOCKET, SO_SNDTIMEO, (const char *)&value, sizeof value);
}
static inline int64_t extc_keep_client(ExtcSocket fd) {
    if (fd == EXTC_BAD_SOCKET) return -1;
    if (extc_native_nonblock(fd)) { extc_close_socket(fd); return -1; }
    return extc_keep_endpoint(fd, false);
}
int64_t extc_sock_accept(int64_t listener) {
    return extc_keep_client(accept(extc_native_socket(listener), NULL, NULL));
}
static int64_t extc_tcp_start(uint8_t *ip, int64_t len, int64_t port, int64_t backlog,
                              bool server, bool shared) {
    if (port < 0 || port > 65535) return -1;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    ExtcSocket fd = extc_tcp_open();
    if (fd == EXTC_BAD_SOCKET) return -1;
    if (ip) {
        char name[64];
        if (len <= 0 || len >= (int64_t)sizeof name) goto fail;
        memcpy(name, ip, (size_t)len);
        name[len] = 0;
        if (inet_pton(AF_INET, name, &addr.sin_addr) != 1) goto fail;
    }
    if (!server) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof addr)) goto fail;
        return extc_keep_endpoint(fd, false);
    }
#ifndef _WIN32
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    if (shared && setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one)) goto fail;
#elif defined(__linux__)
    if (shared && setsockopt(fd, SOL_SOCKET, 15, &one, sizeof one)) goto fail;
#else
    if (shared) goto fail;
#endif
#else
    if (shared) goto fail;
#endif
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) || listen(fd, (int)backlog)) goto fail;
    return extc_keep_client(fd);
fail:
    extc_close_socket(fd);
    return -1;
}
int64_t extc_tcp_listen(int64_t port, int64_t backlog) {
    return extc_tcp_start(NULL, 0, port, backlog, true, false);
}
int64_t extc_tcp_listen_shared(int64_t port, int64_t backlog) {
    return extc_tcp_start(NULL, 0, port, backlog, true, true);
}
int64_t extc_tcp_connect(int64_t port) {
    return extc_tcp_start(NULL, 0, port, 0, false, false);
}
int64_t extc_tcp_connect_to(uint8_t *ip, int64_t len, int64_t port) {
    return ip ? extc_tcp_start(ip, len, port, 0, false, false) : -1;
}
int64_t extc_sock_local_port(int64_t fd) {
    struct sockaddr_in addr = {0};
    socklen_t len = sizeof addr;
    if (getsockname(extc_native_socket(fd), (struct sockaddr *)&addr, &len)) return -1;
    return ntohs(addr.sin_port);
}
static int64_t extc_unix_start(uint8_t *path, int64_t len, int64_t backlog, bool server) {
#ifdef _WIN32
    (void)path; (void)len; (void)backlog; (void)server;
    return -1;
#else
    struct sockaddr_un addr = {0};
    if (!path || len <= 0 || len > (int64_t)sizeof addr.sun_path) return -1;
#ifdef __APPLE__
    if (!path[0]) return -1;
#endif
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, (size_t)len);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (server) {
        if (!bind(fd, (struct sockaddr *)&addr, sizeof addr) && !listen(fd, (int)backlog))
            return extc_keep_client(fd);
    } else if (!connect(fd, (struct sockaddr *)&addr, sizeof addr)) {
        return extc_keep_endpoint(fd, false);
    }
    close(fd);
    return -1;
#endif
}
int64_t extc_unix_listen(uint8_t *path, int64_t len, int64_t backlog) {
    return extc_unix_start(path, len, backlog, true);
}
int64_t extc_unix_connect(uint8_t *path, int64_t len) {
    return extc_unix_start(path, len, 0, false);
}
