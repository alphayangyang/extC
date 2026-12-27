/* Durations and timestamps are in ns, independent of the target clock. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
static int64_t extc_clock_ns(bool wall) {
    if (wall) {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        return ((int64_t)ticks - 116444736000000000LL) * 100;
    }
    LARGE_INTEGER frequency, ticks;
    if (!QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&ticks)) return -1;
    int64_t hz = frequency.QuadPart, t = ticks.QuadPart;
    return (t / hz) * 1000000000LL + (int64_t)((double)(t % hz) * 1e9 / hz);
}
void extc_time_sleep_ns(int64_t ns) {
    while (ns > 0) {
        int64_t before = extc_clock_ns(false);
        int64_t ms = (ns - 1) / 1000000 + 1;
        Sleep(ms > 60000 ? 60000 : (DWORD)ms);
        int64_t after = extc_clock_ns(false);
        if (before < 0 || after < before) return;
        ns -= after - before;
    }
}
#else
#include <errno.h>
#include <time.h>
static int64_t extc_clock_ns(bool wall) {
    struct timespec ts;
    if (clock_gettime(wall ? CLOCK_REALTIME : CLOCK_MONOTONIC, &ts)) return -1;
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
void extc_time_sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    struct timespec ts = {(time_t)(ns / 1000000000LL), (long)(ns % 1000000000LL)};
    while (nanosleep(&ts, &ts) && errno == EINTR) { }
}
#endif
int64_t extc_time_mono_ns(void) {
    if (extc_ct_mode() && !extc_ct_allowed("time")) extc_ct_forbid("read the clock", "time");
    return extc_clock_ns(false);
}
int64_t extc_time_real_ns(void) {
    if (extc_ct_mode() && !extc_ct_allowed("time")) extc_ct_forbid("read the clock", "time");
    return extc_clock_ns(true);
}
