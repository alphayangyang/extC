/* The descriptor belongs to the caller. Never close its console handle. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
typedef DWORD ExtcMode;
static inline int extc_mode_get(int fd, ExtcMode *mode) {
    return GetConsoleMode((HANDLE)_get_osfhandle(fd), mode) ? 0 : -1;
}
static inline int extc_mode_set(int fd, int action, ExtcMode *mode) {
    return !action && SetConsoleMode((HANDLE)_get_osfhandle(fd), *mode) ? 0 : -1;
}
static inline void extc_mode_raw(ExtcMode *mode) {
    *mode &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
}
#else
#include <termios.h>
typedef struct termios ExtcMode;
static inline int extc_mode_get(int fd, ExtcMode *mode) {
    return tcgetattr(fd, mode);
}
static inline int extc_mode_set(int fd, int action, ExtcMode *mode) {
    return tcsetattr(fd, action, mode);
}
static inline void extc_mode_raw(ExtcMode *mode) {
    cfmakeraw(mode);
}
#endif

_Static_assert(sizeof(ExtcMode) <= 128, "terminal buffer too small");
static inline int32_t extc_terminal_get(int32_t fd, uint8_t *p) {
    ExtcMode mode = {0};
    int rc = extc_mode_get(fd, &mode);
    if (!rc) memcpy(p, &mode, sizeof mode);
    return rc;
}
static inline int32_t extc_terminal_set(int32_t fd, int32_t action, const uint8_t *p) {
    ExtcMode mode;
    memcpy(&mode, p, sizeof mode);
    return extc_mode_set(fd, action, &mode);
}
static inline void extc_terminal_raw(uint8_t *p) {
    ExtcMode mode;
    memcpy(&mode, p, sizeof mode);
    extc_mode_raw(&mode);
    memcpy(p, &mode, sizeof mode);
}
