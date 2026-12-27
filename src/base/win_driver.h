#ifndef EXTC_WIN_DRIVER_H
#define EXTC_WIN_DRIVER_H
/* Driver-only Win32 implementation. CreateProcess takes a single mutable
 * command line. Double slashes before each quote, including the closing one. */
#include <shellapi.h>
#include <locale.h>
static WCHAR *winCommand(char *const argv[]) {
    size_t cap = 1;
    for (size_t i = 0; argv[i]; ++i) cap += 3 + 2 * strlen(argv[i]);
    char *line = malloc(cap);
    if (!line) return NULL;
    char *p = line;
    for (size_t i = 0; argv[i]; ++i) {
        if (i) *p++ = ' ';
        *p++ = '"';
        for (const char *s = argv[i];;) {
            size_t n = 0;
            while (*s == '\\') { ++s; ++n; }
            if (!*s || *s == '"') n *= 2;
            while (n--) *p++ = '\\';
            if (!*s) break;
            if (*s == '"') *p++ = '\\';
            *p++ = *s++;
        }
        *p++ = '"';
    }
    *p = 0;
    WCHAR *wide = winWide(line);
    free(line);
    return wide;
}

static long winBudget(const char *key, long fallback) {
    const char *s = getenv(key);
    long v = s ? strtol(s, NULL, 10) : 0;
    return v > 0 ? v : fallback;
}

static int winSpawn(char *const argv[], Buf *capture, bool runner) {
    WCHAR *line = winCommand(argv);
    PROCESS_INFORMATION pi = {0};
    STARTUPINFOW si = {0};
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE rd = NULL, wr = NULL, job = NULL, input = NULL;
    int result = -1;
    DWORD code, timeout = INFINITE;
    if (!line) return -1;
    si.cb = sizeof si;
    if (capture || runner) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = si.hStdError;
    }
    if (capture) {
        if (!CreatePipe(&rd, &wr, &sa, 0) || !SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0)) goto done;
        si.hStdOutput = wr;
    }
    if (runner) {
        long secs = winBudget("EXTC_COMPTIME_TIMEOUT", 10);
        if (secs > 4294965) goto done;
        timeout = ((DWORD)secs + 2) * 1000;
        input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        if (input == INVALID_HANDLE_VALUE) goto done;
        si.hStdInput = input;
        job = CreateJobObjectW(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
            JOB_OBJECT_LIMIT_PROCESS_TIME | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limits.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = (LONGLONG)secs * 10000000;
        limits.ProcessMemoryLimit = (SIZE_T)winBudget("EXTC_COMPTIME_MEM", 1024) * 1048576;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) goto done;
    }
    if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, runner ? CREATE_SUSPENDED : 0,
                        NULL, NULL, &si, &pi)) goto done;
    if (runner && (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == (DWORD)-1)) {
        TerminateProcess(pi.hProcess, 1);
        goto done;
    }
    if (capture) {
        CloseHandle(wr);
        wr = NULL;
        char chunk[4096];
        DWORD count;
        while (ReadFile(rd, chunk, sizeof chunk, &count, NULL)) bufPutn(capture, chunk, count);
        if (GetLastError() != ERROR_BROKEN_PIPE) { TerminateProcess(pi.hProcess, 1); goto done; }
    }
    if (WaitForSingleObject(pi.hProcess, timeout) == WAIT_TIMEOUT) {
        TerminateJobObject(job, 1);
        WaitForSingleObject(pi.hProcess, INFINITE);
        result = -2;
    } else if (GetExitCodeProcess(pi.hProcess, &code)) result = (int)code;
done:
    if (result == -1) fprintf(stderr, "extc: cannot run %s (Win32 %lu)\n", argv[0], GetLastError());
    if (pi.hThread) CloseHandle(pi.hThread);
    if (pi.hProcess) CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);
    if (input && input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (wr) CloseHandle(wr);
    if (rd) CloseHandle(rd);
    free(line);
    return result;
}
static int runCmd(char *const argv[]) { return winSpawn(argv, NULL, false); }
static int runCapture(char *const argv[], Buf *out) { return winSpawn(argv, out, false); }

static int ctRunChild(char *const argv[], const char *path, const char *manifest,
                      const char *dir, const char *allow) {
    const WCHAR *keys[] = {L"EXTC_COMPTIME_OUT", L"EXTC_COMPTIME", L"EXTC_COMPTIME_MANIFEST",
                           L"EXTC_COMPTIME_BUILD_DIR", L"EXTC_COMPTIME_ALLOW"};
    const char *values[] = {path, "1", manifest, dir, allow};
    WCHAR *old[5] = {0};
    size_t i = 0;
    for (; i < 5; ++i) {
        DWORD n = GetEnvironmentVariableW(keys[i], NULL, 0);
        if (n) {
            old[i] = malloc(n * sizeof(WCHAR));
            if (!old[i]) break;
            GetEnvironmentVariableW(keys[i], old[i], n);
        }
        WCHAR *v = values[i] ? winWide(values[i]) : NULL;
        bool ok = values[i] ? v && SetEnvironmentVariableW(keys[i], v)
                            : !n || SetEnvironmentVariableW(keys[i], NULL);
        free(v);
        if (!ok) { free(old[i]); break; }
    }
    int rc = i == 5 ? winSpawn(argv, NULL, true) : -1;
    while (i) {
        --i;
        SetEnvironmentVariableW(keys[i], old[i]);
        free(old[i]);
    }
    return rc;
}
#endif /* EXTC_WIN_DRIVER_H */
