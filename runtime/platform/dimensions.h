/* Pack rows and columns into two 16-bit fields. Zero requests the caller's fallback. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
int64_t extc_term_size(int32_t fd) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (fd < 0) return 0;
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    DWORD mode;
    if (!GetConsoleMode(h, &mode)) return 0;
    if (fd == 0) h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleScreenBufferInfo(h, &info)) return 0;
    SMALL_RECT r = info.srWindow;
    return ((int64_t)(r.Bottom - r.Top + 1) << 16) | (r.Right - r.Left + 1);
}
#else
#include <sys/ioctl.h>
int64_t extc_term_size(int32_t fd) {
    struct winsize w;
    if (ioctl(fd, TIOCGWINSZ, &w)) return 0;
    return ((int64_t)w.ws_row << 16) | w.ws_col;
}
#endif
