/* Single-descriptor wait for std::io. Socket IDs are distinct from CRT fds. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
int32_t extc_os_waitReadable(int32_t fd, int32_t timeout) {
    if (fd < 0) return 0;
#ifdef EXTC_WINSOCK
    if (fd >= EXTC_SOCKET_BASE) {
        WSAPOLLFD p = {extc_native_socket(fd), POLLRDNORM, 0};
        if (p.fd == INVALID_SOCKET) return 0;
        return WSAPoll(&p, 1, timeout) > 0 && (p.revents & (POLLRDNORM | POLLHUP | POLLERR | POLLNVAL));
    }
#endif
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (GetFileType(h) == FILE_TYPE_PIPE) {
        ULONGLONG start = GetTickCount64();
        for (;;) {
            DWORD available;
            if (!PeekNamedPipe(h, NULL, 0, NULL, &available, NULL) || available) return 1;
            if (timeout >= 0 && GetTickCount64() - start >= (DWORD)timeout) return 0;
            Sleep(1);
        }
    }
    if (GetFileType(h) == FILE_TYPE_DISK) return 1;
    return WaitForSingleObject(h, timeout < 0 ? INFINITE : (DWORD)timeout) == WAIT_OBJECT_0;
}
#else
#include <poll.h>
int32_t extc_os_waitReadable(int32_t fd, int32_t timeout) {
    if (fd < 0) return 0;
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, timeout) > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL));
}
#endif
