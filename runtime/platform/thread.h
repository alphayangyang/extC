/* Private ABI. The task owns its launch record until join. */
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#ifndef EXTC_THREAD_STACK
#define EXTC_THREAD_STACK (8u * 1024 * 1024)
#define EXTC_STACK_FIELD
#define EXTC_STACK_SIZE(t) EXTC_THREAD_STACK
#else
/* A host override may be an expression. Evaluate it once, before publishing
 * the launch record, and use the same size for the worker's recursion guard. */
#define EXTC_STACK_FIELD size_t stack_size;
#define EXTC_STACK_SIZE(t) ((t)->stack_size = EXTC_THREAD_STACK)
#define EXTC_CUSTOM_THREAD_STACK 1
#endif
#if defined(__GNUC__) || defined(__clang__)
#define EXTC_SYNC static inline __attribute__((unused))
#else
#define EXTC_SYNC static inline
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
typedef SRWLOCK ExtcMutex;
typedef CONDITION_VARIABLE ExtcCond;
EXTC_SYNC int extc_mutex_init(ExtcMutex *m) { InitializeSRWLock(m); return 0; }
EXTC_SYNC void extc_mutex_destroy(ExtcMutex *m) { (void)m; }
EXTC_SYNC void extc_mutex_lock(ExtcMutex *m) { AcquireSRWLockExclusive(m); }
EXTC_SYNC void extc_mutex_unlock(ExtcMutex *m) { ReleaseSRWLockExclusive(m); }
EXTC_SYNC int extc_cond_init(ExtcCond *c) { InitializeConditionVariable(c); return 0; }
EXTC_SYNC void extc_cond_destroy(ExtcCond *c) { (void)c; }
EXTC_SYNC void extc_cond_signal(ExtcCond *c) { WakeConditionVariable(c); }
EXTC_SYNC void extc_cond_broadcast(ExtcCond *c) { WakeAllConditionVariable(c); }
EXTC_SYNC void extc_cond_wait(ExtcCond *c, ExtcMutex *m, unsigned ms) {
    if (!SleepConditionVariableSRW(c, m, ms, 0) && GetLastError() != ERROR_TIMEOUT) abort();
}
EXTC_SYNC void extc_thread_yield(void) { SwitchToThread(); }
EXTC_SYNC int64_t extc_cpu_count(void) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors;
}
typedef struct {
    HANDLE handle;
    EXTC_STACK_FIELD
    void *(*run)(void *);
    void *arg;
} ExtcThread;
static unsigned __stdcall extc_thread_entry(void *p) {
    ExtcThread *t = p;
    t->run(t->arg);
    return 0;
}
EXTC_SYNC int extc_thread_start(ExtcThread *t, void *(*run)(void *), void *arg) {
    t->run = run;
    t->arg = arg;
    t->handle = (HANDLE)_beginthreadex(NULL, EXTC_STACK_SIZE(t), extc_thread_entry, t,
                                      STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    return !t->handle;
}
EXTC_SYNC void extc_thread_join(ExtcThread *t) {
    if (WaitForSingleObject(t->handle, INFINITE) != WAIT_OBJECT_0 || !CloseHandle(t->handle)) abort();
}
#else
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <sched.h>
#include <unistd.h>
typedef pthread_mutex_t ExtcMutex;
typedef pthread_cond_t ExtcCond;
typedef struct { pthread_t handle; EXTC_STACK_FIELD } ExtcThread;
EXTC_SYNC int extc_mutex_init(ExtcMutex *m) { return pthread_mutex_init(m, NULL); }
EXTC_SYNC void extc_mutex_destroy(ExtcMutex *m) { pthread_mutex_destroy(m); }
EXTC_SYNC void extc_mutex_lock(ExtcMutex *m) { pthread_mutex_lock(m); }
EXTC_SYNC void extc_mutex_unlock(ExtcMutex *m) { pthread_mutex_unlock(m); }
EXTC_SYNC int extc_cond_init(ExtcCond *c) { return pthread_cond_init(c, NULL); }
EXTC_SYNC void extc_cond_destroy(ExtcCond *c) { pthread_cond_destroy(c); }
EXTC_SYNC void extc_cond_signal(ExtcCond *c) { pthread_cond_signal(c); }
EXTC_SYNC void extc_cond_broadcast(ExtcCond *c) { pthread_cond_broadcast(c); }
EXTC_SYNC void extc_cond_wait(ExtcCond *c, ExtcMutex *m, unsigned ms) {
    struct timespec until;
    if (!timespec_get(&until, TIME_UTC)) abort();
    until.tv_nsec += (long)(ms % 1000) * 1000000L;
    until.tv_sec += ms / 1000 + until.tv_nsec / 1000000000L;
    until.tv_nsec %= 1000000000L;
    int rc = pthread_cond_timedwait(c, m, &until);
    if (rc && rc != ETIMEDOUT) abort();
}
EXTC_SYNC void extc_thread_yield(void) { sched_yield(); }
EXTC_SYNC int64_t extc_cpu_count(void) { return sysconf(_SC_NPROCESSORS_ONLN); }
EXTC_SYNC int extc_thread_start(ExtcThread *t, void *(*run)(void *), void *arg) {
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc) return rc;
    rc = pthread_attr_setstacksize(&attr, EXTC_STACK_SIZE(t));
    if (!rc) rc = pthread_create(&t->handle, &attr, run, arg);
    pthread_attr_destroy(&attr);
    return rc;
}
EXTC_SYNC void extc_thread_join(ExtcThread *t) {
    if (pthread_join(t->handle, NULL)) abort();
}
#endif
#undef EXTC_SYNC
#undef EXTC_STACK_FIELD
#undef EXTC_STACK_SIZE
