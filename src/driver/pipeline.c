/**
 * @file pipeline.c
 * @brief The extC compiler driver: command line, pipeline, and the `--run` shortcut.
 *
 *   extc --dump-tokens foo.extc        lex only
 *   extc foo.extc                      print the generated C to stdout
 *   extc -o foo.c foo.extc             write it to a file
 *   extc --run foo.extc                generate C, compile it, run it
 */

#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "semantic.h"
#include "driver.h"
#include "forge_record.h"
#include "forge_facts.h"
#include "version.h"

#define EXTC_DRIVER
#include "platform_info.h"
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <sys/resource.h>
#endif
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

/* Each header is listed once, through the layer that actually needs it: `check.h`,
 * `codegen.h`, `modules.h` and `parser.h` all pull in the lower layers themselves. Asking
 * for a lower header again here costs nothing at runtime but does make the preprocessor
 * walk that file a second time, and gcc then reports its prototypes as redundant. */
#include "base.h"
#include "sha256.h"
#include "check.h"
#include "derived.h"
#include "product.h"
#include "runtime_inputs.h"
#include "checked_mir.h"
#include "mir_report.h"
#include "editor_mir.h"
#include "passes.h"
#include "mir_c.h"
#include "plan.h"      /* planBuiltinHolder: a builtin-name struct needs no C definition */
#include "lexer.h"
#include "parser.h"
#include "modules.h"
#include "prelude.h"
#include "forge_worker.h"
#include <time.h>
#include "host.h"
#ifdef __APPLE__
#include <libproc.h>
#endif
#ifdef _WIN32
#define HOST_EXE ".exe"
#define hostMkdir(dir, mode) _mkdir(dir)
#define hostSet(key, value, overwrite) _putenv_s(key, value)
/** @brief Locate the host directory for temporary compiler products. */
static bool hostTempDir(char *path) {
    return !_mktemp_s(path, strlen(path) + 1) && !_mkdir(path);
}
#else
#define HOST_EXE ""
#define hostMkdir mkdir
#define hostSet setenv
#define hostTempDir mkdtemp
#endif

/** @brief Construct a temporary path for the current compilation. */
static bool hostTemp(char *path, size_t size, const char *name) {
#ifdef _WIN32
    const char *dir = getenv("TEMP");
    if (!dir || !*dir) return false;
#else
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
#endif
    int n = snprintf(path, size, "%s/extc-%s-XXXXXX", dir, name);
    return n > 0 && (size_t)n < size;
}

/* PHASE(name, call): the timing variable lives in its own `do { } while (0)` scope, so
 * it cannot collide with a neighbour. */
/**
 * @brief Whether stage timing is on (environment variable `EXTC_DBG_TIME`); the
 *        environment is read once.
 *
 * @return  1 when on, 0 when off.
 */
static int timeOn(void) { static int v = -1; if (v < 0) v = getenv("EXTC_DBG_TIME") != NULL; return v; }

/**
 * @brief Process CPU time, in seconds.
 *
 * @return  CPU seconds consumed since the process started.
 */
static double nowSec(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

/** @brief Include child process execution in optional stage timings. */
static double stageTime(void) {
    if (!timeOn()) return 0;
    struct timespec t = {0};
#ifdef _WIN32
    timespec_get(&t, TIME_UTC);
#else
    clock_gettime(CLOCK_MONOTONIC, &t);
#endif
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** @brief Keep wall durations separate from the compiler process CPU clock. */
static void stageElapsed(const char *name, double start) {
    if (timeOn()) fprintf(stderr, "[wall-time] %s %.6f s\n", name, stageTime() - start);
}

/**
 * @brief Print one line of stage timing; does nothing while the switch is off.
 *
 * @param name  Stage name.
 * @param t0    CPU seconds when the stage started.
 */
static void phase(const char *name, double t0) { if (timeOn()) fprintf(stderr, "[time] %-9s %.3f s\n", name, nowSec() - t0); }
/** @brief Cumulative CPU and main arena usage. Compare consecutive checkpoints
 * separately from peak RSS, which also includes transient working sets. */
static void mirCheckpoint(const Arena *arena, const char *stage) {
    if (timeOn()) fprintf(stderr, "[mir-time] %s cpu=%.6f arena=%zu\n",
                          stage, nowSec(), arenaUsed(arena));
}
#define PHASE(name, call) do { double t_ = nowSec(); call; phase((name), t_); } while (0)

/* ------------------------------------------------------------- utilities */

/* Whether the memory report should be printed this time.
 *
 * `checkModule` runs once for the prelude and once for the file the user named, and only
 * the second is about the user's program: a report about the prelude would be noise, and
 * printing it twice would look like the program had been analysed twice. */
static bool g_explainRoot = false;

/**
 * @brief Write a run of bytes to a file, overwriting its contents.
 *
 * @param path  Path of the file to write.
 * @param data  Bytes to write.
 * @param len   Byte count.
 * @return      `true` when every byte was written; `false` when the file cannot be
 *              opened or the write is short.
 */
static bool writeFile(const char *path, const char *data, size_t len) {
    FILE *f = hostOpen(path, "wb");
    if (!f) return false;
    size_t n = fwrite(data, 1, len, f);
    return fclose(f) == 0 && n == len;
}

/**
 * @brief Take the file name out of a path and drop the extension:
 *        `examples/hello.extc` gives `hello`.
 *
 * Only `/` counts as a directory separator; the extension is whatever follows the last
 * dot in the name, so a dot in a directory name does not affect the result.
 *
 * @param a     Arena; it holds the returned string.
 * @param path  File path; the argument string is not modified.
 * @return      Arena copy of the file name.
 */
static const char *baseName(Arena *a, const char *path) {
    const char *slash = hostLastSlash(path);
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t n = dot ? (size_t)(dot - base) : strlen(base);
    return arenaStrndup(a, base, n);
}
#include "constfold.h"
#include "semantic_image.h"
#include "module_index.inc"
#define EXTC_TAPE_WRITER
#include "token_image.inc"
#undef EXTC_TAPE_WRITER

/**
 * @brief Run a program and wait for it to finish.
 *
 * The child inherits the three standard streams, so its output appears in place and the
 * compiled program can still read stdin. A failed exec is reported by the child itself
 * and turns into exit code 127; the parent sees an ordinary exit.
 *
 * @param argv  NULL-terminated argument vector; argv[0] is the program name, looked up
 *              along PATH.
 * @return      The program's exit code; -1 when it cannot be started, cannot be reaped,
 *              or is killed by a signal.
 */
#ifdef _WIN32
#include "win_driver.h"
#else
/** @brief Run a child command and report its termination status. */
static int runCmd(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "extc: fork failed: %s\n", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "extc: cannot exec `%s`: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

/**
 * @brief Run a program and capture its standard output.
 *
 * The pipe has to be read to EOF **before** the child is reaped: waiting for the child
 * first deadlocks once it has filled one pipe buffer. The child's standard error is left
 * alone, so its own complaints reach the user instead of being swallowed.
 *
 * @param argv  NULL-terminated argument vector, in the shape `runCmd` accepts.
 * @param out   Buffer the child's standard output is appended to.
 * @return      The program's exit code (0 on success); -1 when it cannot be started, is
 *              killed by a signal, or the pipe read fails.
 */
static int runCapture(char *const argv[], Buf *out) {
    int fds[2];
    if (pipe(fds) != 0) {
        fprintf(stderr, "extc: pipe failed: %s\n", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "extc: fork failed: %s\n", strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        close(fds[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "extc: cannot exec `%s`: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(fds[1]);
    char chunk[4096];
    for (;;) {
        ssize_t got = read(fds[0], chunk, sizeof chunk);
        if (got > 0) { bufPutn(out, chunk, (size_t)got); continue; }
        if (got == 0) break;
        if (errno == EINTR) continue;
        close(fds[0]);
        waitpid(pid, NULL, 0);
        return -1;
    }
    close(fds[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

#endif

/** @brief Run a command and append captured output to the supplied buffer. */
int driverCapture(char *const argv[], Buf *out) {
    return runCapture(argv, out);
}
/**
 * @brief Read a whole file into memory.
 *
 * @param path Path of the file to read.
 * @param len  Receives the byte count.
 * @return     A `malloc`-owned buffer, or NULL when the file cannot be read.
 */
static unsigned char *ctReadAll(const char *path, size_t *len) {
    FILE *f = hostOpen(path, "rb");
    if (!f) return NULL;
    size_t cap = 8192, n = 0;
    unsigned char *b = malloc(cap);
    if (!b) { fclose(f); return NULL; }
    for (;;) {
        if (n == cap) {
            unsigned char *nb = realloc(b, cap * 2);
            if (!nb) { free(b); fclose(f); return NULL; }
            b = nb;
            cap *= 2;
        }
        size_t r = fread(b + n, 1, cap - n, f);
        n += r;
        if (r == 0) break;
    }
    fclose(f);
    *len = n;
    return b;
}

/**
 * @brief Peak resident memory of a running process, in KiB.
 *
 * The memory budget cannot be an address-space limit: the language's own buffer substrate
 * reserves 64 GiB of address space per arena up front and touches pages only as it writes
 * bytes, so a limit on address space would stop the first string allocation instead of a
 * runaway allocation. What a build should be bounded by is memory actually touched.
 *
 * @param pid Process to read; it must be a child of this process.
 * @return Peak resident set size in KiB, or -1 when it could not be read (the child is gone).
 */
#ifndef _WIN32
/** @brief Read the evaluator's resident memory size in KiB when available. */
static long ctRssKb(pid_t pid) {
#ifdef __APPLE__
    struct proc_taskinfo task;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &task, sizeof task) != sizeof task) return -1;
    return (long)(task.pti_resident_size / 1024);
#else
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    FILE *f = hostOpen(path, "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "VmHWM:", 6) == 0 || strncmp(line, "VmRSS:", 6) == 0) {
            long v = 0;
            if (sscanf(line + 6, "%ld", &v) == 1 && v > kb) kb = v;
        }
    }
    fclose(f);
    return kb;
#endif
}

/**
 * @brief Run the build-time evaluation program under a CPU and memory budget.
 *
 * A `comptime` loop that does not terminate would otherwise take the build with it, so the
 * child gets `RLIMIT_CPU` from `EXTC_COMPTIME_TIMEOUT` (10 seconds by default) and an
 * `alarm` two seconds past it so a child blocked in a system call still dies; while it runs,
 * this process watches the resident set it touches and kills it past `EXTC_COMPTIME_MEM`
 * (1024 MiB by default). The value file is named through `EXTC_COMPTIME_OUT`, which the
 * runner reads.
 *
 * Inside the child stdin is `/dev/null` (a build-time program that reads standard
 * input would block on a terminal or steal bytes from a pipe the compiler does not own),
 * and `EXTC_COMPTIME` plus the manifest and build directory are exported so the
 * runtime guards can answer "is this a build-time run" once and record what the run
 * touched.
 *
 * @param argv          NULL-terminated argument vector; argv[0] is the program to run.
 * @param outPath       Path the child writes its value file to.
 * @param manifestPath  Path the child appends its reads and writes to.
 * @param buildDir      Directory a build-time program may write under.
 * @param allow         comma-separated --comptime-allow list, or NULL.
 * @return        0 when the child exits with status 0; the child's exit status when it exits
 *                non-zero; -1 when the child could not be started or waited for; -2 when the
 *                child was killed by a signal (the CPU budget does this); -3 when a live
 *                sample or the evaluator's final peak exceeds the resident memory budget.
 */
static int ctRunChild(char *const argv[], const char *outPath, const char *manifestPath,
                     const char *buildDir, const char *allow) {
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "extc: fork failed: %s\n", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        long secs = 10;
        const char *ts = getenv("EXTC_COMPTIME_TIMEOUT");
        if (ts && *ts) {
            long v = strtol(ts, NULL, 10);
            if (v > 0) secs = v;
        }
        struct rlimit rl;
        rl.rlim_cur = (rlim_t)secs;
        rl.rlim_max = (rlim_t)secs;
        setrlimit(RLIMIT_CPU, &rl);
        alarm((unsigned)(secs + 2));
        /* A build-time value is built in a stack frame before it leaves the evaluator: an
         * eight-megabyte array does not fit the default stack, so the evaluator gets room. */
        struct rlimit stk;
        stk.rlim_cur = (rlim_t)512 * 1024 * 1024;
        stk.rlim_max = stk.rlim_cur;
        setrlimit(RLIMIT_STACK, &stk);
        setenv("EXTC_COMPTIME_OUT", outPath, 1);
        setenv("EXTC_COMPTIME", "1", 1);
        setenv("EXTC_COMPTIME_BUILD_DIR", buildDir, 1);
        setenv("EXTC_COMPTIME_MANIFEST", manifestPath, 1);
        if (allow && *allow) setenv("EXTC_COMPTIME_ALLOW", allow, 1);
        else unsetenv("EXTC_COMPTIME_ALLOW");
        /* The parent may be writing C to stdout. A diagnostic produced by a
         * build-time program must never become part of that translation unit. */
        if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) _exit(127);
        int nullfd = open("/dev/null", O_RDONLY);
        if (nullfd >= 0) {
            dup2(nullfd, 0);
            if (nullfd != 0) close(nullfd);
        }
        execvp(argv[0], argv);
        fprintf(stderr, "extc: cannot exec `%s`: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    long mb = 1024;
    const char *ms = getenv("EXTC_COMPTIME_MEM");
    if (ms && *ms) {
        long v = strtol(ms, NULL, 10);
        if (v > 0) mb = v;
    }
    bool started = true;
#ifdef __linux__
    /* Until exec the child still reports the compiler's resident pages. */
    struct stat target;
    started = stat(argv[0], &target) != 0;
    char executable[64];
    snprintf(executable, sizeof executable, "/proc/%d/exe", (int)pid);
#endif
    int status = 0;
    bool overMemory = false;
    const struct timespec tick = {0, 10 * 1000 * 1000};
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
#ifdef __linux__
        if (!started) {
            struct stat image;
            started = !stat(executable, &image) && target.st_dev == image.st_dev && target.st_ino == image.st_ino;
        }
#endif
        if (started && !overMemory) {
            long kb = ctRssKb(pid);
            if (kb > 0 && (kb - 1) / 1024 >= mb) {
                overMemory = true;
                kill(pid, SIGKILL);
            }
        }
        nanosleep(&tick, NULL);
    }
#ifdef __linux__
    if (WIFEXITED(status) && WEXITSTATUS(status) == EXTC_CT_MEMORY_EXIT) return -3;
#endif
    if (overMemory) return -3;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        /* The budget guards and the alarm are expected ways to end a build; any other
         * signal is a crash of the evaluator and is reported as one. */
        if (sig == SIGKILL || sig == SIGXCPU || sig == SIGALRM) return -2;
        return -4;
    }
    return -2;
}


#endif
/* A build-time value larger than this goes to a side file and is linked in, instead of being
 * written as a C initializer: a big initializer costs the C compiler real time and makes the
 * generated C enormous, while a side file costs the linker one entry. */
#define EXTC_CT_SIDE_FILE_MIN (256u * 1024u)
/* The largest value one site may produce, and the largest total one build may produce: a
 * table bigger than this is a data set, and the C compiler and linker are the bottleneck
 * long before this compiler is. */
#define EXTC_CT_MAX_RESULT (64u * 1024u * 1024u)

#if defined(__GLIBC__)
#  define EXTC_CT_STR_(x) #x
#  define EXTC_CT_STR(x) EXTC_CT_STR_(x)
#  define EXTC_CT_LIBC "glibc-" EXTC_CT_STR(__GLIBC__) "." EXTC_CT_STR(__GLIBC_MINOR__)
#else
#  define EXTC_CT_LIBC "other-libc"
#endif

/**
 * @brief Identity of the host the build-time evaluator runs on.
 *
 * A cached value is only reused where the same program produces the same bytes. Integer
 * arithmetic and the bit patterns of data are reproducible across hosts, but transcendental
 * libm functions and the C library's own behaviour are not, so the key names the architecture,
 * the data model and the libc.
 *
 * @return A static string; never NULL.
 */
static const char *ctHostId(void) {
    static char id[96];
    static int  ready = 0;
    if (!ready) {
        snprintf(id, sizeof id, "%s/%s/%s/%s/%u/%u/%u/%s", runnerPlatform->os,
                 runnerPlatform->cpu, runnerPlatform->abi, runnerPlatform->endian,
                 runnerPlatform->pointerBytes, runnerPlatform->pointerAlign,
                 runnerPlatform->longBytes, EXTC_CT_LIBC);
        ready = 1;
    }
    return id;
}

/**
 * @brief Create a directory and every missing parent of it.
 *
 * @param dir  Directory path; an existing directory is success.
 * @return     true when the directory exists afterwards.
 */
static bool mkdirParents(const char *dir) {
    size_t n = strlen(dir);
    char  *buf = (char *)malloc(n + 1);
    if (!buf) return false;
    memcpy(buf, dir, n + 1);
    size_t start = 1;
#ifdef _WIN32
    hostSlashes(buf);
    if (n >= 3 && buf[1] == ':' && buf[2] == '/') start = 3;
#endif
    for (size_t i = start; i <= n; i++) {
        if (buf[i] != '/' && buf[i] != '\0') continue;
        char c = buf[i];
        buf[i] = '\0';
        if (hostMkdir(buf, 0777) != 0 && errno != EEXIST) {
            free(buf);
            return false;
        }
        buf[i] = c;
    }
    free(buf);
    return true;
}

/** @brief The cache directory the command line named, or NULL when it did not. */
static const char *ctCacheDirArg = NULL;

/** @brief True when --comptime-cache=clear asked for the cache to be deleted. */
static bool ctCacheClear = false;

/**
 * @brief The directory build-time values are cached in.
 *
 * The command line wins over the environment, and the environment wins over the
 * project-local default, so one build can point at a shared cache without exporting
 * anything.
 *
 * @return The cache directory; never empty.
 */
static const char *ctCacheDir(void) {
    if (ctCacheDirArg && *ctCacheDirArg) return ctCacheDirArg;
    const char *d = getenv("EXTC_COMPTIME_CACHE_DIR");
    return (d && *d) ? d : ".extc-cache/comptime";
}

/**
 * @brief The total size the cache may reach, in bytes.
 *
 * EXTC_COMPTIME_CACHE_MAX is in MiB and may carry a fraction. Unset means 256 MiB; 0 turns
 * eviction off, which is the explicit way to say the disk is not a concern.
 *
 * @return The byte budget, or 0 when entries are never evicted.
 */
static unsigned long long ctCacheMaxBytes(void) {
    const char *s = getenv("EXTC_COMPTIME_CACHE_MAX");
    if (!s || !*s) return 256ULL << 20;
    char  *end = NULL;
    double mib = strtod(s, &end);
    if (end == s || mib < 0) return 256ULL << 20;
    return (unsigned long long)(mib * 1048576.0);
}

/**
 * @brief Whether a directory entry has the shape of a cache file.
 *
 * The cache owns <64 hex>.bin entries and the half-written <64 hex>.bin.tmp.XXXXXX names a
 * crash can leave behind. Everything else belongs to whoever else shares the directory and
 * is never touched.
 *
 * @param name Directory entry name.
 * @return     True when the name is one of the cache's own.
 */
static bool ctCacheName(const char *name) {
    size_t n = strlen(name);
    if (n != 68 && n != 79) return false;
    if (strncmp(name + 64, ".bin", 4) != 0) return false;
    if (n == 79 && strncmp(name + 68, ".tmp.", 5) != 0) return false;
    for (size_t i = 0; i < 64; i++) {
        char ch = name[i];
        if ((ch < '0' || ch > '9') && (ch < 'a' || ch > 'f')) return false;
    }
    return true;
}

/**
 * @brief Mark one cache entry as used now.
 *
 * Eviction orders entries by last use, so a hit has to move that time forward or a hot entry
 * looks older than the cold one written after it. A failure is ignored: the entry is still
 * valid, it only becomes a candidate a little sooner.
 *
 * @param path Cache file that was just read.
 */
static void ctCacheTouch(const char *path) {
#ifdef _WIN32
    _utime(path, NULL);
#else
    struct timespec ts[2];
    ts[0].tv_sec = 0;
    ts[0].tv_nsec = UTIME_NOW;
    ts[1].tv_sec = 0;
    ts[1].tv_nsec = UTIME_NOW;
    (void)utimensat(AT_FDCWD, path, ts, 0);
#endif
}

/** @brief One cache file as eviction sees it: name, size, and last use. */
typedef struct {
    char               name[80];
    unsigned long long size;
    long long          used;
} CtCacheEntry;

/**
 * @brief Order cache entries oldest first, by last use.
 *
 * @param a Left entry.
 * @param b Right entry.
 * @return  Negative, zero or positive as the left entry is older, ties with, or is newer.
 */
static int ctCacheEntryCmp(const void *a, const void *b) {
    const CtCacheEntry *x = (const CtCacheEntry *)a;
    const CtCacheEntry *y = (const CtCacheEntry *)b;
    if (x->used != y->used) return x->used < y->used ? -1 : 1;
    return strcmp(x->name, y->name);
}

/**
 * @brief Bring the cache back under its byte budget by dropping the oldest entries.
 *
 * The entry just written is never a candidate: a build that cannot keep its own result would
 * pay the evaluation cost again on the next one. A directory that cannot be read is left
 * alone, because the cache is best effort and a failure here is not a build failure.
 *
 * @param dir  Cache directory.
 * @param keep Base name of the entry that was just stored, or NULL.
 */
static void ctCachePrune(const char *dir, const char *keep) {
    unsigned long long cap = ctCacheMaxBytes();
    if (cap == 0) return;
    DIR *d = opendir(dir);
    if (!d) return;
    CtCacheEntry      *v = NULL;
    size_t             n = 0, room = 0;
    unsigned long long total = 0;
    struct dirent     *e;
    while ((e = readdir(d)) != NULL) {
        if (!ctCacheName(e->d_name)) continue;
        char        path[4096];
        struct stat st;
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path) continue;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (n == room) {
            room = room ? room * 2 : 64;
            CtCacheEntry *nv = (CtCacheEntry *)realloc(v, room * sizeof *nv);
            if (!nv) break;
            v = nv;
        }
        snprintf(v[n].name, sizeof v[n].name, "%.79s", e->d_name);   /* ctCacheName caps this */
        v[n].size = (unsigned long long)st.st_size;
#if defined(__APPLE__)
        v[n].used = (long long)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
        v[n].used = (long long)st.st_mtime * 1000000000LL;
#else
        v[n].used = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#endif
        total += v[n].size;
        n++;
    }
    closedir(d);
    if (n == 0 || total <= cap) {
        free(v);
        return;
    }
    qsort(v, n, sizeof *v, ctCacheEntryCmp);
    for (size_t i = 0; i < n && total > cap; i++) {
        if (keep && strcmp(v[i].name, keep) == 0) continue;
        char path[4096];
        if (snprintf(path, sizeof path, "%s/%s", dir, v[i].name) >= (int)sizeof path) continue;
        if (unlink(path) == 0) total -= v[i].size;
    }
    free(v);
}

/**
 * @brief Delete the cache's own files and report how much went.
 *
 * A missing directory means an empty cache, not an error: the switch promises an empty cache,
 * and it already is one. Files that are not cache-shaped are left alone, so pointing
 * EXTC_COMPTIME_CACHE_DIR at a shared directory and clearing stays safe.
 *
 * @param dir Cache directory.
 * @return    The number of files removed.
 */
static long ctCacheClearDir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) {
        printf("extc: the build-time cache is empty\n");
        return 0;
    }
    long               n = 0;
    unsigned long long bytes = 0;
    struct dirent     *e;
    while ((e = readdir(d)) != NULL) {
        if (!ctCacheName(e->d_name)) continue;
        char        path[4096];
        struct stat st;
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path) continue;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (unlink(path) == 0) {
            n++;
            bytes += (unsigned long long)st.st_size;
        }
    }
    closedir(d);
    if (n == 0) {
        printf("extc: the build-time cache is empty\n");
    } else {
        char amount[32];
        if (bytes < (1ULL << 20)) snprintf(amount, sizeof amount, "%.1f KiB", (double)bytes / 1024.0);
        else snprintf(amount, sizeof amount, "%.1f MiB", (double)bytes / 1048576.0);
        printf("extc: cleared %ld build-time cache %s (%s)\n", n,
               n == 1 ? "entry" : "entries", amount);
    }
    (void)rmdir(dir);   /* only succeeds when nothing else lives there, which is the point */
    return n;
}

/** One file a build-time evaluation read, with the digest that proves a cache entry still matches it. */
typedef struct {
    char          *depPath;   /* the path the manifest recorded, made absolute */
    unsigned char  depDigest[32];
    unsigned long long depSize;
} CtDep;

/**
 * @brief Hash one file in fixed-size chunks.
 *
 * @param depPath  The file to hash.
 * @param out      Receives the SHA-256 digest.
 * @param outSize  Receives the byte count.
 * @return         false when the file cannot be opened or read.
 */
static bool ctHashFile(const char *depPath, unsigned char out[32], unsigned long long *outSize) {
    FILE *f = hostOpen(depPath, "rb");
    if (!f) return false;
    Sha256            sh;
    unsigned char     buf[65536];
    unsigned long long total = 0;
    sha256Init(&sh);
    for (;;) {
        size_t n = fread(buf, 1, sizeof buf, f);
        if (n > 0) {
            sha256Update(&sh, buf, n);
            total += n;
        }
        if (n < sizeof buf) {
            if (ferror(f)) {
                fclose(f);
                return false;
            }
            break;
        }
    }
    fclose(f);
    sha256Final(&sh, out);
    *outSize = total;
    return true;
}

/**
 * @brief Join a maybe-relative path onto the working directory.
 *
 * A cache file outlives the build that wrote it, so the dependency paths inside it have to
 * name the same file from any directory: the manifest records what the evaluation opened,
 * and the cache stores the absolute path.
 *
 * @param depPath  Path from the manifest.
 * @return         A string the caller frees, or NULL when memory or the working directory
 *                 is unavailable.
 */
static char *ctAbsolutePath(const char *depPath) {
    if (hostAbsolute(depPath)) {
        size_t n = strlen(depPath) + 1;
        char  *copy = (char *)malloc(n);
        if (copy) memcpy(copy, depPath, n);
        return copy;
    }
    char cwd[4096];
    if (!hostCwd(cwd, sizeof cwd)) return NULL;
    size_t n = strlen(cwd), m = strlen(depPath);
    char  *out = (char *)malloc(n + 1 + m + 1);
    if (!out) return NULL;
    memcpy(out, cwd, n);
    out[n] = '/';
    memcpy(out + n + 1, depPath, m + 1);
    return out;
}

/**
 * @brief Turn the manifest a build-time evaluation wrote into a cache entry's dependency list.
 *
 * A read file becomes a dependency, hashed now so that a later build can prove the entry still
 * matches it. A written file is a side effect a cache hit cannot replay, so the caller must
 * not cache at all when one was recorded.
 *
 * @param manifestPath  Manifest file, or NULL when the evaluation never wrote one.
 * @param arena         Allocator for the list itself.
 * @param out           Receives the dependencies; initialized here.
 * @param wrote         Set to true when the evaluation wrote a file.
 * @return              false when a read dependency could not be hashed, so the value must not
 *                      be cached.
 */
static bool ctDepsFromManifest(const char *manifestPath, Arena *arena, Vec *out, bool *wrote) {
    vecInit(out, arena, sizeof(CtDep *));
    *wrote = false;
    if (!manifestPath) return true;
    FILE *f = hostOpen(manifestPath, "r");
    if (!f) return true;
    char line[8192];
    bool ok = true;
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n < 3 || line[1] != '\t') continue;
        if (line[0] == 'W') {
            *wrote = true;
            continue;
        }
        if (line[0] != 'R') continue;
        char *abs = ctAbsolutePath(line + 2);
        if (!abs) {
            ok = false;
            break;
        }
        CtDep *d = (CtDep *)calloc(1, sizeof *d);
        if (!d) {
            free(abs);
            ok = false;
            break;
        }
        d->depPath = abs;
        if (!ctHashFile(abs, d->depDigest, &d->depSize)) {
            free(abs);
            free(d);
            ok = false;
            break;
        }
        *(CtDep **)vecPush(out) = d;
    }
    fclose(f);
    return ok;
}

/**
 * @brief Free a dependency list built by `ctDepsFromManifest`.
 *
 * @param deps  The list; entries are freed here and the vector is left empty.
 */
static void ctDepsFree(Vec *deps) {
    for (size_t i = 0; i < deps->len; i++) {
        CtDep *d = *(CtDep **)vecAt(deps, i);
        free(d->depPath);
        free(d);
    }
    deps->len = 0;
}

/**
 * @brief Write the provenance record for one build.
 *
 * A build that writes side files already owns a build directory, so the list of files the
 * evaluation read belongs next to them: it names each path with the digest that ties the
 * value to the bytes it came from. A cache hit reproduces the record from the entry it hit,
 * because the entry carries the same list.
 *
 * @param arena  Allocator for temporary strings.
 * @param dir    Build directory.
 * @param base   Base name of the generated C file.
 * @param deps   Verified dependencies.
 * @return       false when the record cannot be written.
 */
static bool ctWriteDepsFile(Arena *arena, const char *dir, const char *base, Vec *deps) {
    if (!mkdirParents(dir)) return false;
    Buf b;
    bufInit(&b, arena);
    for (size_t i = 0; i < deps->len; i++) {
        CtDep *d = *(CtDep **)vecAt(deps, i);
        char   hex[65];
        sha256Hex(d->depDigest, hex);
        bufPrintf(&b, "%s  %llu  %s\n", hex, d->depSize, d->depPath);
    }
    return writeFile(arenaPrintf(arena, "%s/%s.ct.deps", dir, base), bufCstr(&b), b.len);
}

/**
 * @brief Read a cache file and return its payload, if every dependency still matches.
 *
 * Format: the eight magic bytes, a payload length, a dependency count, then one record per
 * dependency (path length, path bytes, 32 digest bytes, size) and finally the payload, which
 * is the value file's own bytes. A dependency whose size or digest moved makes the entry a
 * miss: the value was computed from bytes this file cannot vouch for any more.
 *
 * @param path   Cache file path.
 * @param vn     Out-parameter: payload byte count.
 * @param arena  Allocator for the dependency list.
 * @param deps   Receives the verified dependencies; initialized here, freed by the caller.
 * @return       A malloc'd payload the caller frees, or NULL when the file is absent,
 *               unreadable, carries an older header, or has a stale dependency.
 */
static unsigned char *ctCacheLoad(const char *path, size_t *vn, Arena *arena, Vec *deps) {
    vecInit(deps, arena, sizeof(CtDep *));
    /* A foreign file in the cache directory can be arbitrarily large, and reading it whole
     * before noticing that it is not ours would let a stray file set the build's memory
     * footprint. The largest honest entry is one 64 MiB payload plus its dependency list. */
    struct stat cst;
    if (stat(path, &cst) != 0 || !S_ISREG(cst.st_mode) ||
        (unsigned long long)cst.st_size > (unsigned long long)EXTC_CT_MAX_RESULT + (32ULL << 20))
        return NULL;
    size_t         fn = 0;
    unsigned char *f = ctReadAll(path, &fn);
    if (!f) return NULL;
    if (fn < 48 || memcmp(f, "EXTCCAC3", 8) != 0) {
        free(f);
        return NULL;
    }
    unsigned int  payloadLen = 0, depCount = 0;
    unsigned char payloadDigest[32];
    memcpy(&payloadLen, f + 8, 4);
    memcpy(&depCount, f + 12, 4);
    memcpy(payloadDigest, f + 16, 32);
    size_t off = 48;
    for (unsigned int i = 0; i < depCount; i++) {
        if (off + 4 > fn) goto bad;
        unsigned int pl = 0;
        memcpy(&pl, f + off, 4);
        off += 4;
        if (pl == 0 || pl >= 4096 || off + pl + 32 + 8 > fn) goto bad;
        char depPath[4096];
        memcpy(depPath, f + off, pl);
        depPath[pl] = '\0';
        off += pl;
        unsigned char want[32];
        memcpy(want, f + off, 32);
        off += 32;
        unsigned long long wantSize = 0;
        memcpy(&wantSize, f + off, 8);
        off += 8;
        struct stat st;
        if (stat(depPath, &st) != 0 || (unsigned long long)st.st_size != wantSize) goto bad;
        unsigned char      got[32];
        unsigned long long gotSize = 0;
        if (!ctHashFile(depPath, got, &gotSize) || gotSize != wantSize ||
            memcmp(got, want, 32) != 0)
            goto bad;
        CtDep *d = (CtDep *)calloc(1, sizeof *d);
        char  *copy = (char *)malloc(pl + 1);
        if (!d || !copy) {
            free(d);
            free(copy);
            goto bad;
        }
        memcpy(copy, depPath, pl + 1);
        d->depPath = copy;
        memcpy(d->depDigest, want, 32);
        d->depSize = wantSize;
        *(CtDep **)vecPush(deps) = d;
    }
    if (off + payloadLen != fn) goto bad;
    {
        unsigned char gotPayload[32];
        Sha256        ps;
        sha256Init(&ps);
        sha256Update(&ps, f + off, payloadLen);
        sha256Final(&ps, gotPayload);
        if (memcmp(gotPayload, payloadDigest, 32) != 0) goto bad;
        unsigned char *vals = (unsigned char *)malloc(payloadLen ? payloadLen : 1);
        if (!vals) goto bad;
        memcpy(vals, f + off, payloadLen);
        free(f);
        *vn = payloadLen;
        return vals;
    }
bad:
    free(f);
    ctDepsFree(deps);
    return NULL;
}

/**
 * @brief Write a cache file, atomically and best effort.
 *
 * A failed write is not a failed build: the value is in hand, and the only loss is that the
 * next build evaluates again.
 *
 * @param dir   Cache directory; created when missing.
 * @param path  Cache file path.
 * @param vals  Value file bytes (the value file's own header included).
 * @param vn    Byte count.
 * @param deps  Files the value was computed from, already hashed.
 */
static void ctCacheStore(const char *dir, const char *path, const unsigned char *vals,
                         size_t vn, Vec *deps) {
    if (!mkdirParents(dir)) return;
    size_t depBytes = 0;
    for (size_t i = 0; i < deps->len; i++) {
        CtDep *d = *(CtDep **)vecAt(deps, i);
        depBytes += 4 + strlen(d->depPath) + 32 + 8;
    }
    size_t         total = 48 + depBytes + vn;
    unsigned char *buf = (unsigned char *)malloc(total);
    if (!buf) return;
    memcpy(buf, "EXTCCAC3", 8);
    unsigned int payloadLen = (unsigned int)vn;
    unsigned int depCount = (unsigned int)deps->len;
    memcpy(buf + 8, &payloadLen, 4);
    memcpy(buf + 12, &depCount, 4);
    {
        unsigned char pd[32];
        Sha256        ps;
        sha256Init(&ps);
        sha256Update(&ps, vals, vn);
        sha256Final(&ps, pd);
        memcpy(buf + 16, pd, 32);
    }
    size_t off = 48;
    for (size_t i = 0; i < deps->len; i++) {
        CtDep       *d = *(CtDep **)vecAt(deps, i);
        size_t       pl = strlen(d->depPath);
        unsigned int pl32 = (unsigned int)pl;
        memcpy(buf + off, &pl32, 4);
        off += 4;
        memcpy(buf + off, d->depPath, pl);
        off += pl;
        memcpy(buf + off, d->depDigest, 32);
        off += 32;
        memcpy(buf + off, &d->depSize, 8);
        off += 8;
    }
    memcpy(buf + off, vals, vn);
    size_t tlen = strlen(path) + 16;
    char  *tmp = (char *)malloc(tlen);
    if (!tmp) {
        free(buf);
        return;
    }
    snprintf(tmp, tlen, "%s.tmp.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) {
        free(buf);
        free(tmp);
        return;
    }
    bool                 ok = true;
    const unsigned char *p = buf;
    size_t               left = total;
    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        p += (size_t)w;
        left -= (size_t)w;
    }
    if (close(fd) != 0) ok = false;
    if (ok && rename(tmp, path) != 0) ok = false;
    if (!ok) unlink(tmp);
    free(buf);
    free(tmp);
    if (!ok) return;
    /* The entry just written is exempt: dropping it here would make every build over the
     * budget evaluate again, which is the cost the cache exists to avoid. */
    const char *base = hostLastSlash(path);
    ctCachePrune(dir, base ? base + 1 : path);
}

/** @brief Read a little-endian word without importing any host layout. */
static uint64_t ctWord(const unsigned char *bytes) {
    uint64_t value = 0;
    for (size_t j = 0; j < 8; j++) value |= (uint64_t)bytes[j] << (j * 8);
    return value;
}

/** @brief Only distinct visible ordinals may be yielded. Padding is required
 * to be zero, ruling out a second unchecked representation in unused entries. */
static bool ctFieldIndices(const unsigned char *bytes, size_t n, size_t width, Vec *out) {
    if (!bytes || !width || width > SIZE_MAX / 8 || n != 8 * width) return false;
    uint64_t count = ctWord(bytes);
    if (count >= width) return false;
    unsigned char *seen = calloc(width, 1);
    if (!seen) return false;
    bool ok = true;
    for (size_t j = 1; j < width; j++) {
        uint64_t ordinal = ctWord(bytes + 8 * j);
        if (j > count) {
            if (ordinal) { ok = false; break; }
        } else if (!ordinal || ordinal >= width || seen[ordinal]) {
            ok = false;
            break;
        } else {
            seen[ordinal] = 1;
            if (out) *(size_t *)vecPush(out) = (size_t)ordinal - 1;
        }
    }
    free(seen);
    return ok;
}

/** @brief A reply is an ordinal in a particular request, never a compiler pointer. */
static size_t ctSelected(const unsigned char *bytes, size_t len, size_t count) {
    if (!bytes || len != 8) return 0;
    uint64_t value = ctWord(bytes);
    return value && value <= count ? (size_t)value : 0;
}

/**
 * @brief Check that a value file carries exactly one well-formed record per site.
 *
 * This runs before the records are handed to the plan, so a cache file that was truncated or
 * written by an older format is rejected as a whole instead of half-used.
 *
 * @param v     Value file bytes.
 * @param vn    Byte count.
 * @param want  Number of sites the checker recorded.
 * @return      true when every site has one record that fits the file.
 */
static bool ctValuesValid(const unsigned char *v, size_t vn, int want, MirModule *host, const char **why, int *bad) {
    if (why) *why = "malformed";
    if (!v || want <= 0 || vn < 8 || memcmp(v, "EXTCCMP1", 8) != 0) return false;
    bool *seen = (bool *)calloc((size_t)want, sizeof *seen);
    if (!seen) return false;
    size_t off = 8;
    bool   ok = true;
    while (off + 8 <= vn) {
        unsigned int id = 0, n = 0;
        memcpy(&id, v + off, sizeof id);
        memcpy(&n, v + off + 4, sizeof n);
        off += 8;
        if (bad) *bad = id < (unsigned int)want ? (int)id : -1;
        if (n > EXTC_CT_MAX_RESULT) {
            if (why) *why = "too-big";
            ok = false;
            break;
        }
        if (n > vn - off || id >= (unsigned int)want || seen[id]) {
            ok = false;
            break;
        }
        MirTypeId type = 0;
        for (size_t k = 0; k < host->globals.len; k++) {
            const MirGlobal *g = vecAt(&host->globals, k);
            if (g->buildSlot == id + 1) { type = g->typeId; break; }
        }
        const CtSite *request = planCtAt((int)id);
        if (request->sequence && !ctFieldIndices(v + off, n, request->choices, NULL)) {
            if (why) *why = "invalid-field-selection";
            ok = false;
            break;
        }
        if (request->choices && !request->sequence && !ctSelected(v + off, n, request->choices)) {
            if (why) *why = "invalid-type-selection";
            ok = false;
            break;
        }
        if (!type || !mirPackedValid(host, type, v + off, n) || !planCtAccepts((int)id, v + off, n)) {
            if (why) *why = "invalid-value";
            ok = false;
            break;
        }
        seen[id] = true;
        if (bad) *bad = -1;
        off += n;
    }
    if (ok && off != vn) ok = false;
    for (int i = 0; i < want && ok; i++)
        if (!seen[i]) ok = false;
    free(seen);
    return ok;
}

/** @brief One value that lives in a side file rather than in a C initializer. */
typedef struct {
    Type                *constType;  /**< Layout the bytes belong to. */
    bool                 named;      /**< Distinct named slots can have observable addresses. */
    const unsigned char *b;          /**< The bytes, owned by the plan. */
    size_t               n;          /**< Byte count. */
    const char          *objName;    /**< The linker-visible symbol. */
    const char          *blobPath;   /**< The file the assembler includes. */
    size_t               word;       /**< Integer array element size. */
    const char          *incbin;     /**< How the assembly names it (relative in a bundle). */
} CtSidecar;

/** @brief Only nested fixed arrays of integer words have a portable
 * padding-free external representation. C handles every other shape. */
static size_t ctSideWord(Type *t) {
    if (t->kind != TY_ARRAY) return 0;
    while (t->kind == TY_ARRAY) t = t->inner;
    if (t->scalarBase) t = t->scalarBase;
    if (t->kind != TY_BUILTIN || !ttIsInteger(t) || !t->name) return 0;
    if (t->name[0] != 'i' && t->name[0] != 'u') return 0;
    if (!strcmp(t->name+1, "8")) return 1;
    if (!strcmp(t->name+1, "16")) return 2;
    if (!strcmp(t->name+1, "32")) return 4;
    if (!strcmp(t->name+1, "64")) return 8;
    return 0;
}

/** @brief Emit the other byte order in fixed memory. The target assembler
 * selects one image so a bundle can move between different targets. */
static bool ctBigEndianFile(const char *path, const CtSidecar *sc) {
    if (!sc->word || sc->n % sc->word) return false;
    FILE *out = hostOpen(path, "wb");
    if (!out) return false;
    unsigned char buf[8192];
    bool ok = true;
    for (size_t i = 0; i < sc->n && ok; i += sizeof buf) {
        size_t n = sc->n-i < sizeof buf ? sc->n-i : sizeof buf;
        for (size_t j = 0; j < n; ++j) buf[j] = sc->b[i+(j^(sc->word-1))];
        ok = fwrite(buf, 1, n, out) == n;
    }
    return fclose(out) == 0 && ok;
}

/** @brief Escape the operand for the target assembler, including spaces. */
static bool ctIncludeBlob(Ctx *ctx, Buf *t, const char *path) {
    bufPuts(t, "\t.incbin \"");
    for (const char *q = path; *q; ++q) {
        if (*q == '\n' || *q == '\r') {
            ctxError(ctx, 1, 1, NULL, "A side file path cannot contain a newline.");
            return false;
        }
        if (*q == '\\' || *q == '"') bufPutc(t, '\\');
        bufPutc(t, *q);
    }
    bufPuts(t, "\"\n");
    return true;
}

/**
 * @brief Turn the build directory into an absolute path for the assembler.
 *
 * The assembler resolves an include path against its own working directory, which is not
 * necessarily the compiler's; an absolute path keeps the two in step.
 *
 * @param arena  Arena for the new string.
 * @param dir    Directory path, possibly relative.
 * @return       An absolute path when the working directory can be read, else dir.
 */
static const char *ctAbsDir(Arena *arena, const char *dir) {
    if (hostAbsolute(dir)) return dir;
    char cwd[4096];
    if (!hostCwd(cwd, sizeof cwd)) return dir;
    return arenaPrintf(arena, "%s/%s", cwd, dir);
}

/**
 * @brief Write the values too large for an initializer into side files.
 *
 * Each distinct value gets one binary file and one symbol, and one assembly file includes
 * every blob into a read-only section. The symbol is declared by the generated C, so the
 * product never carries the bytes as C text. Distinct values share a symbol and a blob: the
 * driver compares type and bytes, the same rule the inline path uses.
 *
 * @param ctx         Compilation context; diagnostics are reported through it.
 * @param arena       Arena for every string this function builds.
 * @param dir         Directory for the side files (the build directory).
 * @param base        Base name for side files, taken from the source path.
 * @param keyHex      Cache key; its first bytes make the symbols unique per program.
 * @param linkExtra   Receives the path of the assembly file.
 * @param relIncbin   true when the assembly file must name its blobs relatively: a bundle
 *                    directory moves, so an absolute path made at emission time would
 *                    point at the old location.
 * @return            true when every side file was written.
 */
static bool ctEmitSidecars(Ctx *ctx, Arena *arena, const char *dir, const char *base,
                           const char *keyHex, Vec *linkExtra, bool relIncbin) {
    if (!mkdirParents(dir)) {
        ctxError(ctx, 1, 1, NULL, "The build-time evaluation needs a writable build directory.");
        return false;
    }
    const char *absDir = ctAbsDir(arena, dir);
    Vec         done;
    vecInit(&done, arena, sizeof(CtSidecar));
    int want = planCtCount();
    for (int id = 0; id < want; id++) {
        size_t               n = 0;
        const unsigned char *b = planCtResult(id, &n);
        const CtSite        *s = planCtAt(id);
        if (!b || !s || !s->siteType || n <= EXTC_CT_SIDE_FILE_MIN) continue;
        size_t word = ctSideWord(s->siteType);
        if (!word) continue;
        int at = -1;
        for (size_t k = 0; k < done.len; k++) {
            const CtSidecar *c = (const CtSidecar *)vecAt(&done, k);
            if (!c->named && !s->siteBinding &&
                c->constType == s->siteType && c->n == n && memcmp(c->b, b, n) == 0) {
                at = (int)k;
                break;
            }
        }
        if (at < 0) {
            at = (int)done.len;
            CtSidecar sc;
            sc.constType = s->siteType;
            sc.word = word;
            sc.named = s->siteBinding;
            sc.b = b;
            sc.n = n;
            sc.objName = arenaPrintf(arena, "__extc_ct_%.8s_%d", keyHex, at);
            sc.blobPath = arenaPrintf(arena, "%s/%s.ct%d.bin", absDir, base, at);
            /* The assembler resolves `.incbin` against its own working directory, which for
             * a bundle is the directory the build runs in. */
            sc.incbin = relIncbin ? arenaPrintf(arena, "%s.ct%d.bin", base, at) : sc.blobPath;
            *(CtSidecar *)vecPush(&done) = sc;
            if (!writeFile(sc.blobPath, (const char *)b, n) ||
                (word > 1 && !ctBigEndianFile(arenaPrintf(arena, "%s/%s.ct%d.be.bin", absDir, base, at), &sc))) {
                ctxError(ctx, 1, 1, NULL, "The build-time evaluation could not write %s.",
                         sc.blobPath);
                return false;
            }
        }
        planCtSetExternal(id, ((const CtSidecar *)vecAt(&done, (size_t)at))->objName);
    }
    if (done.len == 0) return true;
    const char *sp = arenaPrintf(arena, "%s/%s.ct.S", dir, base);
    Buf         t;
    bufInit(&t, arena);
    for (size_t k = 0; k < done.len; k++) {
        const CtSidecar *c = (const CtSidecar *)vecAt(&done, k);
        /* Let the target assembler choose section and symbol decoration,
         * including when a bundle moves between operating systems. */
        bufPrintf(&t, "#if defined(__APPLE__)\n\t.section __TEXT,__const\n"
                      "\t.balign 16\n\t.globl _%s\n_%s:\n"
                      "#else\n#ifdef _WIN32\n\t.section .rdata,\"dr\"\n"
                      "#else\n\t.section .rodata\n#endif\n"
                      "\t.balign 16\n\t.globl %s\n%s:\n#endif\n",
                  c->objName, c->objName, c->objName, c->objName);
        if (c->word > 1) {
            bufPuts(&t, "#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__\n");
            const char *be = relIncbin ? arenaPrintf(arena, "%s.ct%zu.be.bin", base, k)
                                       : arenaPrintf(arena, "%s/%s.ct%zu.be.bin", absDir, base, k);
            if (!ctIncludeBlob(ctx, &t, be)) return false;
            bufPuts(&t, "#elif (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(_WIN32)\n");
        }
        if (!ctIncludeBlob(ctx, &t, c->incbin)) return false;
        if (c->word > 1) bufPuts(&t, "#else\n#error Unsupported target byte order\n#endif\n");
    }
    bufPuts(&t, "#if defined(__ELF__)\n\t.section .note.GNU-stack,\"\",%progbits\n#endif\n");
    if (!writeFile(sp, t.data, t.len)) {
        ctxError(ctx, 1, 1, NULL, "The build-time evaluation could not write %s.", sp);
        return false;
    }
    *(char **)vecPush(linkExtra) = (char *)sp;
    return true;
}

#include "native_tools.inc"

#include "target_layout.inc"

/** @brief Identify the target object format used for linking. */
static const char *targetObject(Arena *arena, NativeTools *tools, bool local) {
    Vec query;
    vecInit(&query, arena, sizeof(char *));
    *(char **)vecPush(&query) = (char *)tools->target;
    appendArguments(&query, &tools->machineFlags);
    *(char **)vecPush(&query) = "-dumpmachine";
    *(char **)vecPush(&query) = NULL;
    Buf out;
    bufInit(&out, arena);
    if (runCapture((char **)query.data, &out) != 0) return NULL;
    const char *triple = bufCstr(&out);
    if (local && !strcmp(hostPlatform.cpu, "x86_64") &&
        strncmp(triple, "x86_64-", 7) && strncmp(triple, "amd64-", 6)) return NULL;
    if (local && !strcmp(hostPlatform.cpu, "aarch64") &&
        strncmp(triple, "aarch64-", 8) && strncmp(triple, "arm64-", 6)) return NULL;
    if (strstr(triple, "mingw") || strstr(triple, "windows")) return "coff";
    if (strstr(triple, "darwin") || strstr(triple, "apple") || strstr(triple, "macos")) return "mach-o";
    if (strstr(triple, "linux")) return "elf";
    return NULL;
}

/** @brief Append target libraries required by the MIR product. */
static void mirLinkLibs(Vec *args, const CProduct *product, const char *object) {
    if (strcmp(object, "coff") == 0) {
        *(char **)vecPush(args) = (char *)"-lshell32";
        if (product->winsock) *(char **)vecPush(args) = (char *)"-lws2_32";
    } else if (product->threads) {
        *(char **)vecPush(args) = (char *)"-pthread";
    }
}

/** @brief Detect target options that can introduce arbitrary C macros.
 * These share the same spelling constraint as a file-level native prologue.
 * Check the expanded module and command-line arguments, including response files.
 */
static bool nativePreprocessorInput(Vec *flags) {
    for (size_t i = 0; i < flags->len; ++i) {
        const char *arg = *(char **)vecAt(flags, i);
        if (arg[0] == '@' || !strncmp(arg, "-D", 2) || !strncmp(arg, "-include", 8) ||
            !strncmp(arg, "-imacros", 8) || !strncmp(arg, "-Wp,", 4) ||
            !strcmp(arg, "-Xpreprocessor") || !strcmp(arg, "-Xclang")) return true;
    }
    return false;
}

/* Preserve each flag as one shell argument through make's assignment
 * parser and dollar expansion. */
/** @brief Quote a compiler flag for a generated make recipe. */
static void bundleFlag(Buf *mk, const char *flag) {
    bufPuts(mk, " '");
    for (; *flag; ++flag) {
        if (*flag == '\'') bufPuts(mk, "'\\''");
        else if (*flag == '$') bufPuts(mk, "$$");
        else if (*flag == '#') bufPuts(mk, "\\#");
        else bufPutc(mk, *flag);
    }
    bufPutc(mk, '\'');
}

/**
 * @brief Write a portable publication directory: generated C, side files, Makefile.
 *
 * The directory is a delivery form, not a build directory. It holds `prog.c`, one assembly
 * file per group of large build-time values (with the `.bin` next to it) and a Makefile
 * that needs only a C compiler. The assembly names its blobs relatively, so the directory
 * can be moved; the generated C includes nothing but system headers.
 *
 * @param ctx    Compilation context; diagnostics are reported through it.
 * @param arena  Allocator for every string this function builds.
 * @param dir    Directory to write into; created when missing.
 * @param c      The generated C text.
 * @param ctLink Side assembly files this build produced (paths inside `dir`).
 * @param extra  Link and include flags to keep in the Makefile.
 * @param machine  Target selection arguments for the Makefile's object format query.
 * @return       true when every file was written.
 */
static bool writeBundle(Ctx *ctx, Arena *arena, const char *dir, Buf *c, Vec *ctLink,
                        Vec *extra, Vec *machine, const CProduct *product, McProject *project) {
    if (!mkdirParents(dir)) {
        ctxError(ctx, 1, 1, NULL, "The bundle directory `%s` cannot be created.", dir);
        return false;
    }
    if (product && product->constantData && product->constantData->len) {
        const char *inc = arenaPrintf(arena, "%s/prog.ct.inc", dir);
        if (!writeFile(inc, product->constantData->data, product->constantData->len)) {
            ctxError(ctx, 1, 1, NULL, "The bundle file `%s` cannot be written.", inc);
            return false;
        }
    }
    if (project) {
        for (size_t k = 0; k < project->files.len; ++k) {
            McFile *file = *(McFile **)vecAt(&project->files, k);
            const char *dest = arenaPrintf(arena, "%s/%s", dir, file->path);
            const char *parent = arenaStrndup(arena, dest, strrchr(dest, '/') - dest);
            if (!mkdirParents(parent) || !writeFile(dest, bufCstr(&file->content), file->content.len)) {
                ctxError(ctx, 1, 1, NULL, "The readable C file `%s` cannot be written.", dest);
                return false;
            }
        }
    }
    const char *progPath = arenaPrintf(arena, "%s/prog.c", dir);
    if (!writeFile(progPath, bufCstr(c), c->len)) {
        ctxError(ctx, 1, 1, NULL, "The bundle file `%s` cannot be written.", progPath);
        return false;
    }
    Buf mk;
    bufInit(&mk, arena);
    if (product) {
        bufPuts(&mk, project ? "# Generated by extc --backend=readable-c. Run make in this directory.\n"
                             : "# Generated by extc --backend=mir. Run make in this directory.\n");
        bufPuts(&mk,
                     "CC ?= cc\nCFLAGS ?= -std=c11 -O2 -fwrapv\n");
        if (machine->len) {
            bufPuts(&mk, "MACHINE :=");
            for (size_t i = 0; i < machine->len; ++i)
                bundleFlag(&mk, *(const char **)vecAt(machine, i));
            bufPuts(&mk, "\nTARGET := $(shell $(CC) $(MACHINE) -dumpmachine)\n");
        } else bufPuts(&mk, "TARGET := $(shell $(CC) -dumpmachine)\n");
        bufPuts(&mk,
                     "ifneq (,$(or $(findstring mingw,$(TARGET)),$(findstring windows,$(TARGET))))\n"
                     "PROG ?= prog.exe\nRUNTIME := -lshell32");
        if (product->winsock) bufPuts(&mk, " -lws2_32");
        bufPuts(&mk, "\nelse\nPROG ?= prog\nRUNTIME :=");
        if (product->threads) bufPuts(&mk, " -pthread");
        bufPuts(&mk, "\nendif\nEXTRAS ?=");
        for (size_t k = 0; k < vecLen(extra); ++k)
            bundleFlag(&mk, *(const char **)vecAt(extra, k));
        bufPuts(&mk, "\nASM :=");
        if (ctLink->len) bufPuts(&mk, " prog.ct.S");
        if (project) {
            if (!project->length)
                bufPuts(&mk, "\n# Native preprocessor input requires original C names and one translation unit.");
            bufPuts(&mk, "\n# Only separate sources go on the compiler command line.\nSOURCES := prog.c");
            for (size_t k = 0; k < project->files.len; ++k) {
                McFile *file = *(McFile **)vecAt(&project->files, k);
                if (file->separate) bufPrintf(&mk, " %s", file->path);
            }
            bufPuts(&mk, "\nINCLUDED :=");
            for (size_t k = 0; k < project->files.len; ++k) {
                McFile *file = *(McFile **)vecAt(&project->files, k);
                if (!file->separate) bufPrintf(&mk, " %s", file->path);
            }
            bufPuts(&mk, "\n.PHONY: all clean\nall: $(PROG)\n"
                         "$(PROG): Makefile $(SOURCES) $(INCLUDED) $(ASM) $(wildcard prog.ct*.bin prog.ct.inc)\n"
                         "\t$(CC) $(CFLAGS) -o \"$@\" $(SOURCES) $(ASM) $(EXTRAS) $(RUNTIME)\n"
                         "clean:\n\trm -f \"$(PROG)\"\n");
        } else bufPuts(&mk, "\n.PHONY: all clean\nall: $(PROG)\n"
                     "$(PROG): Makefile prog.c $(ASM) $(wildcard prog.ct*.bin prog.ct.inc)\n"
                     "\t$(CC) $(CFLAGS) -o \"$@\" prog.c $(ASM) $(EXTRAS) $(RUNTIME)\n"
                     "clean:\n\trm -f \"$(PROG)\"\n");
    } else {
        bufPuts(&mk,
                "# Generated by extc. `make` builds ./prog here; only a C compiler is needed.\n"
                "#\n"
                "# prog.c is the generated C. A *.ct.s file assembles the build-time values that\n"
                "# were too large for a C initializer; its bytes sit in the *.bin next to it and\n"
                "# are named relatively, so this directory can be moved.\n"
                "\n"
                "CC ?= cc\n"
                "CFLAGS ?= -std=c11 -O2 -fwrapv -pthread\n"
                "PROG ?= prog\n");
        /* The flags the source asked for (each module's `.link` and the command line's) keep
         * the bundle buildable: a program linking `-lz` must not need the user to retype it. */
        bufPuts(&mk, "EXTRAS ?=");
        for (size_t k = 0; k < vecLen(extra); k++)
            bundleFlag(&mk, *(const char **)vecAt(extra, k));
        bufPuts(&mk,
                "\n"
                "ASM = $(wildcard *.ct.s)\n"
                "BLOBS = $(wildcard *.bin)\n"
                "\n"
                "all: $(PROG)\n"
                "\n"
                "$(PROG): prog.c $(ASM) $(BLOBS)\n"
                "\t$(CC) $(CFLAGS) -o $(PROG) prog.c $(ASM) $(EXTRAS)\n"
                "\n"
                "clean:\n"
                "\trm -f $(PROG)\n");
    }
    const char *mkPath = arenaPrintf(arena, "%s/Makefile", dir);
    if (!writeFile(mkPath, bufCstr(&mk), mk.len)) {
        ctxError(ctx, 1, 1, NULL, "The bundle file `%s` cannot be written.", mkPath);
        return false;
    }
    fprintf(stderr, "extc: wrote %s and %s (%zu side file(s)); build it with make\n",
            progPath, mkPath, vecLen(ctLink) + (product && product->constantData && product->constantData->len));
    return true;
}

#include "forge_host.inc"
#include "forge_graph.inc"

/** @brief Attribute failed host work to its source expression, never to a line in
 * generated C. Do not guess the first site if several calls could have failed. */
static void ctFailure(Ctx *root, Vec *modules, int id, const char *message, const char *note) {
    const CtSite *site = planCtAt(id < 0 && planCtCount() == 1 ? 0 : id);
    Ctx *ctx = root;
    if (site && site->siteFile && strcmp(root->path, site->siteFile)) {
        for (size_t i = 0; modules && i < modules->len; i++) {
            Ctx *candidate = *(Ctx **)vecAt(modules, i);
            if (candidate && !strcmp(candidate->path, site->siteFile)) { ctx = candidate; break; }
        }
        if (ctx == root) site = NULL;
    }
    Diag d = {.category="comptime", .code="E0601", .msg=message, .note=note};
    if (site) {
        d.line = site->line;
        if (site->siteCall) d.span = site->siteCall->span;
    }
    ctxReport(ctx, d);
    if (ctx != root) ctxFlushErrors(ctx);
}

/** @brief Read only the bounded failure envelope of a failed evaluator. A signal
 * can prevent it from reaching its exit handler. Raw user output stays on stderr. */
static void ctChildFailure(Ctx *root, Vec *modules, const char *path, int status) {
    const char *message = status == -3 ? "build-time evaluation exceeded EXTC_COMPTIME_MEM" :
                          status == -2 ? "build-time evaluation was killed (EXTC_COMPTIME_TIMEOUT)" :
                          status == -4 ? "build-time evaluation crashed" :
                          status == -1 ? "cannot run the build-time evaluator" : "build-time evaluation failed";
    char header[8], reason[512] = {0};
    int id = -1;
    FILE *file = fopen(path, "rb");
    if (file) {
        uint32_t slot;
        if (fread(header, 1, 8, file) == 8 && !memcmp(header, "EXTCERR1", 8) &&
            fread(&slot, sizeof slot, 1, file) == 1 && slot && slot <= (uint32_t)planCtCount()) {
            id = (int)slot - 1;
            size_t n = fread(reason, 1, sizeof reason - 1, file);
            reason[n] = 0;
        }
        fclose(file);
    }
    ctFailure(root, modules, id, message, reason[0] ? reason : NULL);
}

/**
 * @brief Produce the value of every recorded comptime site.
 *
 * The plan holds the sites the checker recorded. This pass emits the same program again with
 * the reachable declarations lowered into a host MIR runner, compiles that second unit with the
 * host C compiler, runs it, and hands each record back to the plan. The product is generated
 * afterwards and reads the values out of the plan, so the bytes cross the boundary once and
 * no type layout enters the compiler.
 *
 * The digest of the runner's own C text is the cache key: the runner is the whole closed-over
 * program and its arguments already flattened, so the same text means the same records. The
 * key also names the compiler version and the host, because a value computed by libm on one
 * host need not be the value another host computes.
 *
 * The temporary directory holds a C file, an executable, and the value file; every path out
 * of this function removes all three, because a build that leaves them behind fills /tmp.
 *
 * @param ctx          Compilation context; diagnostics are reported through it.
 * @param arena        Arena for every string this pass builds.
 * @param tt           Type table, needed by the second emission.
 * @param m            Module, needed by the second emission.
 * @param ccExtra      Link and include flags from the command line.
 * @param modExtra     Link and include flags the loaded modules asked for.
 * @param useCache     false for --no-comptime-cache: neither read nor write the cache.
 * @param allow        comma-separated --comptime-allow list; non-empty disables the cache.
 * @param sidecarDir   Directory for side files, or NULL to keep every value inline.
 * @param sidecarBase  Base name for side files, taken from the source path.
 * @param linkExtra    Receives side assembly paths. NULL keeps all values inline in one object.
 * @param relIncbin    true when the assembly file must name its blobs relatively (bundle).
 * @return             true when every site has a value; false after reporting why not.
 */
static bool runComptimePass(Ctx *ctx, Arena *arena, TypeTable *tt, Module *m,
                            Vec *ccExtra, Vec *modExtra, bool useCache, const char *allow,
                            const char *sidecarDir, const char *sidecarBase,
                            Vec *linkExtra, bool relIncbin, Vec *modules) {
    int want = planCtCount();
    if (want == 0) return true;
    /* A permitted nondeterministic call (the clock, the environment) makes the result
     * depend on something the key cannot name, so a cached value would be handed back
     * under a matching key for a different answer. Permitting the call turns caching off. */
    if ((allow && *allow) || forgeHostOverrides()) useCache = false;
    /* An `extern!` call is the other thing the key cannot name: the external function may read
     * a file or a clock through code the compiler never sees. It is allowed, but never cached. */
    const char *impure = NULL;

    Buf runner;
    bufInit(&runner, arena);
    CProduct runnerProduct = {0};
    MirModule program;
    MirOrigins origins;
    MirModule *host = &program;
    if (!mirLowerRunner(arena, tt, m, ctx, host, &origins)) {
        if (!ctx->hasError) ctxError(ctx, 1, 1, NULL, "invalid MIR for the build-time program");
        return false;
    }
    /* Every declaration in the runner was reached from a build site.
     * This includes ordinary functions reached through a value block,
     * generated methods and other roots without a comptime modifier. */
    for (size_t k = 0; k < host->declarations.len && !impure; ++k) {
        const MirDecl *d = mirDecl(host, k);
        if (d->boundary && d->boundary->untrackedInput)
            impure = d->boundary->symbol ? d->boundary->symbol : d->name;
    }
    if (planCtAt(0)->choices) {
        /* A selector may compute over local scalars and aggregates. Any hidden
         * call (including a resource protocol) needs a purity proof as well. */
        bool closed = host->globals.len == host->runnerSlots && host->calls.len == host->runnerSlots;
        for (size_t k = 0; k < host->calls.len && closed; k++) {
            const MirCallSite *call = vecAt(&host->calls, k);
            const MirDecl *d = mirDecl(host, call->declId);
            closed = !call->caller && d && d->abi == MIR_ABI_NATIVE && d->bodyId != SIZE_MAX;
        }
        if (!closed) {
            ctxError(ctx, planCtAt(0)->line, 1, NULL,
                     "type procedures cannot depend on shared state or unverified effects");
            return false;
        }
    }
    /* A cache hit cannot replay writes to the build log. */
    for (size_t k = 0; k < host->calls.len; k++)
        if (((MirCallSite *)vecAt(&host->calls, k))->output) useCache = false;
    MirAnalyses *a = mirAnalyses(host, &origins);
    const char *incomplete = NULL;
    const char *error = mirCheckProtocols(a, NULL, &incomplete, NULL);
    if (!error && !incomplete) error = mirValidateProgram(a).diag.msg;
    if (!error) error = incomplete ? incomplete : mirEmitC(host, &origins, a, &runner, &runnerProduct);
    if (error) {
        ctxError(ctx, 1, 1, NULL, "build-time program: %s", error);
        return false;
    }

    if (!impure && runnerProduct.externalNative) impure = "an external native contract";
    if (impure) {
        useCache = false;
        fprintf(stderr, "extc: comptime code calls %s; result is not cached\n", impure);
    }
    char          keyHex[65];
    unsigned char digest[32];
    Sha256        sh;
    sha256Init(&sh);
    const char *format = planCtAt(0)->choices ? "mir-selector-v1" : "mir-value-v1";
    sha256Update(&sh, format, strlen(format) + 1);
    for (int id = 0; id < want; id++) {
        size_t limit = planCtAt(id)->choices;
        unsigned char selection = planCtAt(id)->sequence;
        sha256Update(&sh, &selection, 1);
        sha256Update(&sh, &limit, sizeof limit);
    }
    const char *runnerCC = tt->native->host;
    sha256Update(&sh, "mir-packed-v1", 13);
    sha256Update(&sh, runnerCC, strlen(runnerCC) + 1);
    sha256Update(&sh, "extc-comptime-cache-v2", 22);
    sha256Update(&sh, "\0", 1);
    sha256Update(&sh, EXTC_VERSION, strlen(EXTC_VERSION));
    sha256Update(&sh, "\0", 1);
    sha256Update(&sh, ctHostId(), strlen(ctHostId()));
    sha256Update(&sh, "\0", 1);
    /* A relative path inside the program is resolved against the directory the compiler
     * runs in, so one source file can read two different files from two directories. The
     * key names the directory for the same reason it names the host. */
    char cwd[4096];
    if (!hostCwd(cwd, sizeof cwd)) {
        useCache = false;
    } else {
        sha256Update(&sh, cwd, strlen(cwd));
        sha256Update(&sh, "\0", 1);
    }
    sha256Update(&sh, "\0", 1);
    /* Hash the flags passed to the native runner compiler. Target layout
     * constants actually read by the runner are present in its C text. */
    for (size_t k = 0; k < ccExtra->len; k++) {
        const char *f = *(const char **)vecAt(ccExtra, k);
        sha256Update(&sh, f, strlen(f));
        sha256Update(&sh, "\0", 1);
    }
    for (size_t k = 0; k < modExtra->len; k++) {
        const char *f = *(const char **)vecAt(modExtra, k);
        sha256Update(&sh, f, strlen(f));
        sha256Update(&sh, "\0", 1);
    }
    sha256Update(&sh, runner.data, runner.len);
    sha256Final(&sh, digest);
    sha256Hex(digest, keyHex);

    const char *cacheDir  = ctCacheDir();
    const char *cachePath = arenaPrintf(arena, "%s/%s.bin", cacheDir, keyHex);

    unsigned char *vals = NULL;
    size_t         vn = 0;
    bool           ok = true;
    Vec            deps;
    vecInit(&deps, arena, sizeof(CtDep *));
    if (useCache) {
        vals = ctCacheLoad(cachePath, &vn, arena, &deps);
        /* A cache file is a hint, not a fact: one truncated by a crash or written by an older
         * format is thrown away, and the pass evaluates again. */
        if (vals && !ctValuesValid(vals, vn, want, host, NULL, NULL)) {
            free(vals);
            vals = NULL;
            vn = 0;
        }
    }
    bool        fromCache = vals != NULL;
    /* A hit is a use even though it writes nothing: this is what keeps a hot entry from
     * being evicted by a cold one written later. */
    if (timeOn()) fprintf(stderr, "[ct-time] %s sites=%d\n",
                          fromCache ? "hit" : useCache ? "miss" : "volatile", want);
    if (fromCache) ctCacheTouch(cachePath);
    char        tmpl[4096];
    const char *cPath = NULL;
    const char *exePath = NULL;
    const char *valPath = NULL;
    const char *manifestPath = NULL;

    if (!fromCache) {
        if (!hostTemp(tmpl, sizeof tmpl, "comptime") || !hostTempDir(tmpl)) {
            ctxError(ctx, 1, 1, NULL, "The build-time evaluation needs a temporary directory.");
            return false;
        }
        cPath   = arenaPrintf(arena, "%s/ct.c", tmpl);
        exePath = arenaPrintf(arena, "%s/ct" HOST_EXE, tmpl);
        valPath = arenaPrintf(arena, "%s/values.bin", tmpl);
        manifestPath = arenaPrintf(arena, "%s/manifest.txt", tmpl);

        ok = writeFile(cPath, runner.data, runner.len);
        if (!ok)
            ctxError(ctx, 1, 1, NULL,
                     "The build-time evaluation needs a writable temporary directory.");
        if (ok) {
            const char *cc = runnerCC;
            Vec av;
            vecInit(&av, arena, sizeof(char *));
            *(char **)vecPush(&av) = (char *)cc;
            *(char **)vecPush(&av) = (char *)"-std=c11";
            *(char **)vecPush(&av) = (char *)"-O2";
            *(char **)vecPush(&av) = (char *)"-fwrapv";
            *(char **)vecPush(&av) = (char *)"-w";
#ifdef _WIN32
            *(char **)vecPush(&av) = (char *)"-Wl,--stack,536870912";
#endif
            *(char **)vecPush(&av) = (char *)"-o";
            *(char **)vecPush(&av) = (char *)exePath;
            *(char **)vecPush(&av) = (char *)cPath;
            appendArguments(&av, ccExtra);
            appendArguments(&av, modExtra);
            mirLinkLibs(&av, &runnerProduct, runnerPlatform->object);
            *(char **)vecPush(&av) = NULL;
            double start = stageTime();
            int result = !ccExtra->len && !modExtra->len
                ? forgeHostBuild(arena, (char **)av.data, manifestPath, &useCache)
                : runCmd((char **)av.data);
            stageElapsed("ct-build", start);
            if (result != 0) {
                ctFailure(ctx, modules, -1, "the build-time evaluation program does not compile", NULL);
                fprintf(stderr, "extc: the build-time evaluation program does not compile -- "
                                "this is an extc bug, not a mistake in your program\n");
                ok = false;
            }
        }

        if (ok) {
            char *rav[2];
            rav[0] = (char *)exePath;
            rav[1] = NULL;
            double start = stageTime();
            int st = ctRunChild((char *const *)rav, valPath, manifestPath, tmpl, allow);
            stageElapsed("ct-execute", start);
            if (st != 0) ctChildFailure(ctx, modules, valPath, st);
            if (st == -3) {
                const char *ms = getenv("EXTC_COMPTIME_MEM");
                fprintf(stderr, "extc: the build-time evaluation exceeded %s "
                                "MiB of resident memory (EXTC_COMPTIME_MEM). Raise that if the "
                                "data is honest.\n",
                        (ms && *ms) ? ms : "1024");
                ok = false;
            } else if (st == -2) {
                const char *ts = getenv("EXTC_COMPTIME_TIMEOUT");
                fprintf(stderr, "extc: the build-time evaluation was killed. It is allowed %s "
                                "seconds of CPU by default (EXTC_COMPTIME_TIMEOUT); raise that if "
                                "the work is honest.\n",
                        (ts && *ts) ? ts : "10");
                ok = false;
            } else if (st == -4) {
                fprintf(stderr, "extc: the build-time evaluation crashed. This is an extc bug, "
                                "not a mistake in your program; please report what the program "
                                "was computing.\n");
                ok = false;
            } else if (st != 0) {
                fprintf(stderr, "extc: the build-time evaluation failed; the message above comes "
                                "from the build-time evaluator, not from a run of your program\n");
                ok = false;
            }
        }
        if (ok) {
            vals = ctReadAll(valPath, &vn);
            if (!vals) {
                ctxError(ctx, 1, 1, NULL,
                         "The build-time evaluation did not write a value file.");
                ok = false;
            }
        }
        if (ok) {
            const char *vwhy = NULL;
            int bad = -1;
            if (!ctValuesValid(vals, vn, want, host, &vwhy, &bad)) {
                if (vwhy && strcmp(vwhy, "too-big") == 0)
                    ctFailure(ctx, modules, bad, arenaPrintf(arena,
                              "One build-time value is larger than %u MiB, the limit for a single value.",
                              (unsigned)(EXTC_CT_MAX_RESULT >> 20)), NULL);
                else if (vwhy && !strcmp(vwhy, "invalid-field-selection"))
                    ctFailure(ctx, modules, bad, "field sequence contains duplicate or invalid field indices", NULL);
                else if (vwhy && !strcmp(vwhy, "invalid-value"))
                    ctFailure(ctx, modules, bad, "invalid packed build-time result (non-finite number, invalid tag or size)", NULL);
                else
                    ctxError(ctx, 1, 1, NULL,
                             "The build-time evaluation did not write a usable value file.");
                ok = false;
            }
        }
        if (ok) {
            bool wrote = false;
            /* The manifest exists only on this path: a cache hit already carries the list.
             * A written file is an effect a cache hit would not replay, and a read file
             * that cannot be hashed now cannot be checked later: neither is cacheable. */
            if (!ctDepsFromManifest(manifestPath, arena, &deps, &wrote)) {
                useCache = false;
                ctDepsFree(&deps);
            } else if (useCache && wrote) {
                useCache = false;
                fprintf(stderr, "extc: the build-time evaluation wrote a file, so its "
                                "result is not cached\n");
                ctDepsFree(&deps);
            } else if (useCache) {
                ctCacheStore(cacheDir, cachePath, vals, vn, &deps);
            }
        }
    }

    if (ok) {
        int *seen = arenaAllocZero(arena, (size_t)want * sizeof *seen);
        size_t off = 8;
        unsigned long long total = 0;
        while (off + 8 <= vn) {
            unsigned int id = 0, n = 0;
            memcpy(&id, vals + off, sizeof id);
            memcpy(&n, vals + off + 4, sizeof n);
            off += 8;
            if (n > vn - off) break;
            total += n;
            if ((int)id < want) {
                planCtSetResult((int)id, vals + off, n);
                seen[id] = 1;
            }
            off += n;
        }
        if (total > EXTC_CT_MAX_RESULT) {
            ctxError(ctx, 1, 1, NULL,
                     "One build cannot produce more than %u MiB of build-time values.",
                     (unsigned)(EXTC_CT_MAX_RESULT >> 20));
            ok = false;
        }
        for (int i = 0; i < want && ok; i++) {
            if (seen[i]) continue;
            const CtSite *s = planCtAt(i);
            ctxError(ctx, s && s->line ? s->line : 1, 1, NULL,
                     "The build-time evaluation produced no value for the site at %s:%d.",
                     s && s->siteFile ? s->siteFile : "?", s && s->line ? s->line : 0);
            ok = false;
        }
    }

    if (ok && forgePlanning()) {
        if (getenv("EXTC_FORGE_GRAPH")) forgeTraceProgram(host, &origins, true);
        if (!useCache) forgeEvent("volatile", "comptime");
        forgeEvent(fromCache ? "ct-hit" : "ct-run", keyHex);
        for (size_t j = 0; j < deps.len; ++j) {
            CtDep *dep = *(CtDep **)vecAt(&deps, j);
            char hex[65];
            sha256Hex(dep->depDigest, hex);
            forgeEvent("sha256", hex);
            forgeEvent("resource", dep->depPath);
        }
    }
    if (ok && sidecarDir) {
        ok = ctWriteDepsFile(arena, sidecarDir, sidecarBase, &deps);
        if (ok && linkExtra)
            ok = ctEmitSidecars(ctx, arena, sidecarDir, sidecarBase, keyHex, linkExtra, relIncbin);
    }
    if (ok && !sidecarDir) {
        unsigned long long inlineBytes = 0;
        for (int i = 0; i < want; i++) {
            size_t n = 0;
            planCtResult(i, &n);
            inlineBytes += n;
        }
        if (inlineBytes > EXTC_CT_SIDE_FILE_MIN)
            fprintf(stderr, "extc: %llu KiB of build-time values are written inline into the "
                            "generated C; --build keeps values above %u KiB in side files instead\n",
                    inlineBytes / 1024, (unsigned)(EXTC_CT_SIDE_FILE_MIN / 1024));
    }

    ctDepsFree(&deps);
    if (vals) free(vals);
    if (cPath) {
        unlink(cPath);
        unlink(exePath);
        unlink(valPath);
        if (manifestPath) unlink(manifestPath);
        rmdir(tmpl);
    }
    return ok;
}

/** @brief Run a closed batch through the same host MIR, cache and child limits
 * as ordinary evaluation. No user-provided file or linker capabilities follow it. */
static bool runTypeBatch(TypeTable *tt, Ctx *ctx, Vec *batch) {
    forgeFactsUncached(ctx->editor);
    if (!batch->len) return true;
    CtGroup saved = planCtBeginGroup();
    bool ok = true;
    for (size_t k = 0; k < batch->len; k++) {
        TypeSelection *job = vecAt(batch, k);
        Expr *call = astSelectorCall(tt->arena, job->code);
        planSetCallee(call, job->code);
        if (!planCtSelect(job->code, call, job->optionCount)) {
            ctxError(ctx, job->code->line, 1, NULL, "cannot register type selection");
            ok = false;
            break;
        }
    }
    Vec flags = {0};
    Module isolated = {0};
    if (ok) ok = runComptimePass(ctx, tt->arena, tt, &isolated, &flags, &flags,
                                 tt->cacheTypes, NULL, NULL, NULL, NULL, false, NULL);
    for (size_t k = 0; ok && k < batch->len; k++) {
        TypeSelection *job = vecAt(batch, k);
        size_t n;
        const unsigned char *data = planCtResult((int)k, &n);
        if (job->sequence) {
            vecInit(&job->indices, tt->arena, sizeof(size_t));
            ok = ctFieldIndices(data, n, job->optionCount, &job->indices);
            if (!ok) ctxError(ctx, job->code->line, 1, NULL, "invalid reflected field sequence");
            continue;
        }
        job->selected = ctSelected(data, n, job->optionCount);
        if (!job->selected) {
            ctxError(ctx, job->code->line, 1, NULL, "invalid type selection");
            ok = false;
        }
    }
    planCtEndGroup(saved);
    return ok;
}

/* ---------------------------------------------------------------- prelude */

/**
 * @brief Tell whether the `slice` declared in a module has the shape the compiler expects.
 *
 * A view is recognised by protocol, not by type: a struct named `slice`, exactly one type
 * parameter, and first two fields `data: ref T` and `len` in that order. The language
 * knows this protocol; the methods come from the library.
 *
 * Checking the shape here makes an implicit contract explicit: otherwise renaming one
 * field in the prelude would surface only when the generated C fails to compile.
 *
 * @param m  Module to check.
 * @return   `true` when a conforming `slice` exists; `false` when it is missing or has
 *           the wrong shape.
 */
static bool viewContractOk(Module *m) {
    for (size_t i = 0; i < m->structs.len; i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        if (strcmp(sd->name, "slice") != 0) continue;
        if (sd->typeParams.len != 1 || sd->fields.len < 2) return false;
        FieldDef *f0 = *(FieldDef **)vecAt(&sd->fields, 0);
        FieldDef *f1 = *(FieldDef **)vecAt(&sd->fields, 1);
        if (strcmp(f0->name, "data") != 0 || f0->type->kind != TY_REF) return false;
        if (strcmp(f1->name, "len") != 0) return false;
        return true;
    }
    return false;
}

/**
 * @brief Parse and check the bundled prelude, then merge it into the main module.
 *
 * The prelude gets a Ctx of its own, whose path renders as <extc prelude>, so an
 * error inside it points at the right position. The prelude ships with the
 * compiler, so a failure here means the compiler is broken rather than the user's
 * program, and the driver reports an internal error.
 *
 * The prelude is checked twice, once here and once after being merged; it is small
 * enough for the cost to be irrelevant, and the separate Ctx is what keeps its error
 * positions correct.
 *
 * @param arena  arena for the prelude's tokens, tree, and diagnostics.
 * @param tt     the type table shared with the user file.
 * @param m      module the prelude declarations are merged into, ahead of the user's.
 * @param entry  Inherit the command-line protocol and warning mode.
 * @param source  Keep the prelude context for deferred diagnostics.
 * @return       false when the prelude failed to compile or does not satisfy the view
 *               contract, in which case the driver stops.
 */
static bool loadPrelude(Arena *arena, TypeTable *tt, Module *m, const Ctx *entry, Ctx **source) {
    size_t len = 0;
    const char *src = preludeSource(&len);
    const Buf *extra = &tt->providers->declarations;
    if (extra->len) {
        Buf joined;
        bufInit(&joined, arena);
        bufPutn(&joined, src, len);
        bufPutn(&joined, extra->data, extra->len);
        src = bufCstr(&joined);
        len = joined.len;
    }

    /* The prelude's `Ctx` lives in the arena, not on this frame: bodies of prelude functions
     * are checked **after** this function returns (the deferred pass), and they read the
     * `Ctx` they were parsed with. A stack object would leave those reads pointing at a dead
     * frame -- a use-after-scope that only a sanitized build reports. */
    Ctx *ctx = arenaAlloc(arena, sizeof(Ctx));
    ctxInit(ctx, arena, PRELUDE_PATH, src, len);
    ctx->noWarn = entry->noWarn;

    Module pm;
    memset(&pm, 0, sizeof pm);
    moduleInit(&pm, arena);

    Arena tokens;
    arenaInit(&tokens, 0);
    Vec toks;
    vecInit(&toks, &tokens, sizeof(Token));
    if (!forgeParsed(&ctx, &pm, &toks.len)) {
        lexAll(ctx, &toks);
        if (!ctx->hasError) parseModule(ctx, arena, &toks, &pm);
    }
    *source = ctx;
    arenaReset(&tokens);
    if (!ctx->hasError) {
        ttRegister(tt, &pm);        /* the same table the user file will use */
        ttBindLengths(tt, &pm);
        /* The prelude **is** the standard library: mark its declarations the way the loader
         * marks a `std/…` module. That is what lets a C body live in `stdlib/prelude.extc`
         * under the same review rule as the rest of the library, and what tells the build-time
         * cache that a prelude `extern!` is a library boundary. */
        for (size_t i = 0; i < pm.funcs.len; i++)
            planSetStdlib(*(FuncDef **)vecAt(&pm.funcs, i));
        for (size_t i = 0; i < pm.cprologues.len; i++)
            (*(CBodyDecl **)vecAt(&pm.cprologues, i))->fromStdlib = true;
        g_explainRoot = false;      /* a report about the prelude is noise */
        hostSet("EXTC_EXPLAIN_ROOT", "0", 1);
        checkModule(ctx, arena, tt, &pm);
    }

    if (ctx->hasError) {
        Buf diag;
        bufInit(&diag, arena);
        ctx->editor = entry->editor;
        ctxRenderDiag(ctx, &diag);
        fputs("extc: internal error -- the bundled prelude does not compile\n", stderr);
        fputs(bufCstr(&diag), stderr);
        return false;
    }

    /* Mark them as reserved, so the user cannot redefine them. A clash is an error
     * whose message explains why. */
    for (size_t i = 0; i < pm.structs.len; i++) {
        StructDef *psd = *(StructDef **)vecAt(&pm.structs, i);
        /* A builtin method holder (`impl i64 { ... }` in the prelude) is not a prelude type:
         * it has no fields and no name of its own in the type table, and the program is allowed
         * to add more methods to the same builtin. `reserved` means "the user may not redefine
         * this nor add methods to it", which would be the wrong thing to say here. */
        if (planBuiltinHolder(psd)) continue;
        psd->reserved = true;
    }
    for (size_t i = 0; i < pm.types.len; i++)
        (*(TypeDef **)vecAt(&pm.types, i))->reserved = true;
    for (size_t i = 0; i < pm.funcs.len; i++)
        (*(FuncDef **)vecAt(&pm.funcs, i))->reserved = true;

    /* `s[i]` is syntax applied to `slice`, so the prelude has to keep the shape the
     * compiler depends on. */
    if (!viewContractOk(&pm)) {
        fputs("extc: internal error -- the prelude's `slice` does not have the shape "
              "the compiler expects (`data: ref T` then `len`)\n", stderr);
        return false;
    }

    /* Merge into the main module: the prelude declarations come first, the user's
     * follow. */
    for (size_t i = 0; i < pm.structs.len; i++)
        *(StructDef **)vecPush(&m->structs) = *(StructDef **)vecAt(&pm.structs, i);
    for (size_t i = 0; i < pm.types.len; i++)
        *(TypeDef **)vecPush(&m->types) = *(TypeDef **)vecAt(&pm.types, i);
    for (size_t i = 0; i < pm.funcs.len; i++)
        *(FuncDef **)vecPush(&m->funcs) = *(FuncDef **)vecAt(&pm.funcs, i);
    return true;
}

/** @brief Check for path collisions before writing either output of a native build. */
static bool sameDestination(Arena *a, const char *x, const char *y) {
    if (!x || !y) return false;
    if (driverSamePath(a, x, y)) return true;
#ifndef _WIN32
    struct stat sx, sy;
    return stat(x, &sx) == 0 && stat(y, &sy) == 0 &&
           sx.st_dev == sy.st_dev && sx.st_ino == sy.st_ino;
#else
    return false;
#endif
}

/** @brief Protect every selected ABI input along with the primary source. */
static bool overlapsInput(Arena *a, const char *output, const char *source, Vec *contracts) {
    if (!output) return false;
    if (sameDestination(a, output, source)) return true;
    for (size_t k = 0; k < contracts->len; ++k)
        if (sameDestination(a, output, *(const char **)vecAt(contracts, k))) return true;
    return false;
}

/* ---------------------------------------------------------------- project discovery */

/**
 * @brief Does this path name an existing directory?
 *
 * @param p  Path to test.
 * @return   True when `p` is a directory.
 */
static bool pathIsDir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* ---------------------------------------------------------------- main */

#include "c_bodies.inc"

/** @brief Foreign declarations have no MIR body. Recover their exact identifier
 * and context only on a failed call, using the source identity and symbol
 * already recorded for C emission. */
static void labelForeignDeclaration(Module *module, MirDiagnostic *issue) {
    const MirBoundary *b = issue->boundary;
    if (!b || !b->sourceFile || !b->symbol) return;
    for (size_t k = 0; k < module->funcs.len; k++) {
        FuncDef *f = *(FuncDef **)vecAt(&module->funcs, k);
        if (!f->ctx || !f->nameSpan.end || (!f->isExtern && !f->cBody) ||
            (f->cBody ? f->cBodyLine : f->line) != b->line ||
            strcmp(f->ctx->path, b->sourceFile) || strcmp(cBodyBaseName(f), b->symbol)) continue;
        issue->diag.related = arenaAlloc(f->ctx->arena, sizeof(DiagLabel));
        *issue->diag.related = (DiagLabel){.source=f->ctx, .location={
            .span=f->nameSpan, .msg=b->body ? "inline C function declared here" : "external function declared here"}};
        return;
    }
}

/* Origins own file identities, contexts own the exact (possibly unsaved) text. */
/** @brief Resolve a MIR diagnostic against the originating module's source, using an empty
 * context if only a file name is available. */
static void reportMir(Ctx *root, Vec *modules, MirOrigins *origins, MirDiagnostic issue) {
    const char *file = *(const char **)vecAt(&origins->files, issue.body);
    Ctx *ctx = root;
    if (file && strcmp(file, root->path)) {
        for (size_t k = 0; k < modules->len; ++k) {
            Ctx *candidate = *(Ctx **)vecAt(modules, k);
            if (candidate && !strcmp(candidate->path, file)) { ctx = candidate; break; }
        }
        if (ctx == root) {
            ctx = arenaAlloc(root->arena, sizeof *ctx);
            ctxInit(ctx, root->arena, file, "", 0);
        }
    }
    if (issue.uid < origins->spans.len)
        issue.diag.span = *(SourceSpan *)vecAt(&origins->spans, issue.uid);
    else if (issue.body < origins->declarations.len)
        issue.diag.span = *(SourceSpan *)vecAt(&origins->declarations, issue.body);
    ctxReport(ctx, issue.diag);
    if (!issue.diag.warning) ctxFlushErrors(ctx);
}

/** @brief Only the final target product can publish a new analysis snapshot.
 * Native build-time evaluation, provisional lowering and editor requests do
 * not share mutable analysis tables with that product. */
static void finishMirSnapshot(Arena *arena, MirAnalyses *a, const char *path) {
    if (!path || !*path || !a) return;
    Buf stats;
    bufInit(&stats, arena);
    const Buf *data = mirReuseFinish(a, &stats);
    if (data && writeFile(path, data->len ? data->data : "", data->len))
        forgeEvent("mir_reuse", bufCstr(&stats));
}

/** @brief Process one command using caller-owned storage. Tokens can be
 * discarded after parsing, even when the source and its spans stay live. */
static int runDriver(int argc, char **argv, Arena *arena, Arena *tokens, const ExtcRequest *editor) {
    Vec contracts;
    vecInit(&contracts, arena, sizeof(const char *));
    const char *path = NULL;
    const char *outPath = NULL;
    const char *optLevel = NULL;     /* `-O0` .. `-O3`; the default is `-O2` */
    bool        warnOwnedView = false; /* `-Wowned-view`: stage one of the `slice` migration */
    bool        noNarrowArith = false; /* `-Wno-narrow-arith`: silence the widened-narrow warning */
    bool        noWarn = false;      /* `-w`: recorded here because the Ctx does not
                                      * exist yet */
    bool marchNative = false;        /* `-march=native`, off by default: it trades
                                      * portability for speed */
    bool dumpTokens = false;
    bool dumpPlan = false, dumpMir = false, emitMirC = false;
    bool freestanding = false, dumpHost = false;
    const char *backend = NULL;
    bool dumpCBodies = false;        /* `--dump-c-bodies`: print the C bodies and stop */
    bool allowC = false;             /* `-fallow-c`: let a test fixture write a C body */
    bool doRun = false;
    /* `--build`: compile and link, but do not execute. A package manager needs exactly
     * this -- the same flag handling as `--run` (including each module's `<module>.link`)
     * without running the program. */
    bool doBuild = false;
    /* `--bundle DIR`: write the generated C, its side files and a Makefile into DIR and
     * stop there. This is the delivery form for a program whose build-time values are too
     * large to sit inside one C file: the directory needs only a C compiler to build. */
    bool        doBundle = false;
    const char *bundleDir = NULL;
    /* `--check-c`: syntax-check the generated C before handing it out. Generated C that
     * does not compile is the worst class of compiler bug -- the compiler's promise is
     * that a program which type-checks can always be built. */
    bool doCheckC = false;
    CSourceOptions sourceOptions = {0};
    bool noFuse = false;       /* `--no-fuse`: turn off S1 element-chain fusion */
    /* --no-comptime-cache: run every build-time call again instead of reusing the
     * value the last build stored. The cache is best effort; this switch is how a
     * build that suspects the cache asks for the honest answer. */
    bool noComptimeCache = false;
    /* --comptime-allow=time,env: a build-time program may read the clock or the
     * environment, which makes the result uncacheable rather than wrong. */
    const char *comptimeAllow = NULL;
    /* Editor integration (`tools/extc-lsp.py`). `--diagnostics-json` makes every diagnostic
     * a JSON object on stdout (see `ctxSetDiagJson`); `--symbols-json` prints the declaration
     * table of the named file instead of generating C; `--check-only` stops after the
     * checker; `--source-stdin` reads the source from stdin while keeping `path` as the
     * file's identity, which is what lets an editor compile an unsaved buffer without
     * writing it to disk (the module name comes from the path, not from the buffer). */
    bool diagJson = false, reportJson = false;
    ctxDiagPhase(DIAG_CHECK);
    bool symbolsJson = false;
    bool checkOnly = false;
    bool astOnly = false, tapeOnly = false, indexOnly = false, moduleTokens = false, tableOnly = false;
    bool sourceStdin = false;
    bool workspaceStdin = false;
    /* Keep link arguments in source order, including repeated libraries and
     * pkg-config expansions. Only descriptive metadata is sorted later. */
    typedef struct { const char *option; char *value; } NativeArg;
    NativeTools tools = {0};
    vecInit(&tools.hostFlags, arena, sizeof(char *));
    vecInit(&tools.compileFlags, arena, sizeof(char *));
    vecInit(&tools.machineFlags, arena, sizeof(char *));
    Vec searchDirs, nativeArgs;
    vecInit(&searchDirs, arena, sizeof(const char *));
    vecInit(&nativeArgs, arena, sizeof(NativeArg));
    /* The remainder after -- is a contiguous suffix of the original argv. */
    char **progArgs = NULL;
    int nProgArgs = 0;
    const char  *discoverDir = NULL;
    /* `--version` is answered here, before the subcommands and before any file is looked
     * for: a version question must not depend on the working directory. */
    if (argc == 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        fputs("extc ", stdout);
        driverPrintVersion(stdout, argv[0]);
        fputc('\n', stdout);
        printf("host %s/%s (%s, %s), runner %s/%s, target selected by $CC (default `cc`)\n",
               hostPlatform.os, hostPlatform.cpu, hostPlatform.abi, hostPlatform.object, runnerPlatform->os, runnerPlatform->cpu);
        printf("stdlib: $EXTC_STD, else <directory of extc>/../stdlib\n");
        return 0;
    }
    int          argBegin = 1;
    if (argc > 1 && strcmp(argv[1], "run") == 0) { doRun = true; argBegin = 2; }
    else if (argc > 1 && strcmp(argv[1], "build") == 0) { doBuild = true; argBegin = 2; }

    for (int i = argBegin; i < argc; i++) {
        /* Optimisation switch: the default is `-O2`; `-march=native` trades portability
         * for speed, so it is enabled only when the user asks for it explicitly. */
        if (strncmp(argv[i], "-O", 2) == 0 && argv[i][2] >= '0' && argv[i][2] <= '3'
            && argv[i][3] == 0) {
            optLevel = argv[i];
            continue;          /* do not advance i here: the for loop already does,
                                * and a second increment swallows the next argument */
        }
        if (strcmp(argv[i], "-march=native") == 0) { marchNative = true; continue; }
        if (strcmp(argv[i], "-w") == 0) { noWarn = true; continue; }
        if (strcmp(argv[i], "-Wowned-view") == 0) { warnOwnedView = true; continue; }
        if (strcmp(argv[i], "-Wno-narrow-arith") == 0) { noNarrowArith = true; continue; }
        if (strcmp(argv[i], "--dump-tokens") == 0) {
            dumpTokens = true;
        } else if (strcmp(argv[i], "--dump-effects") == 0) {
            /* Debug switch: print each function's Addr/Cont effect summary. The
             * environment variable is set here, so the rest of the driver does not have
             * to know about this flag. */
            hostSet("EXTC_DUMP_EFFECTS", "1", 1);
        } else if (strcmp(argv[i], "--explain-memory") == 0) {
            /* One line per allocation site: which level it lands in, and whether each
             * iteration of the loop it sits in frees it. Printed after checking, when
             * every level is final. */
            hostSet("EXTC_EXPLAIN_MEMORY", "1", 1);
        } else if (strcmp(argv[i], "--check-c") == 0) {
            doCheckC = true;
        } else if (strcmp(argv[i], "--run") == 0) {
            doRun = true;
        } else if (strcmp(argv[i], "--build") == 0) {
            doBuild = true;
        } else if (strcmp(argv[i], "--bundle") == 0) {
            if (++i >= argc) { fprintf(stderr, "extc: `--bundle` needs a directory\n"); return 2; }
            bundleDir = argv[i];
            doBundle = true;
        } else if (strncmp(argv[i], "--bundle=", 9) == 0) {
            /* The empty value cannot mean here: a directory has to be named. */
            if (!argv[i][9]) { fprintf(stderr, "extc: `--bundle=` needs a directory\n"); return 2; }
            bundleDir = argv[i] + 9;
            doBundle = true;
        } else if (strcmp(argv[i], "--no-comptime-cache") == 0) {
            /* Kept as the old spelling of --comptime-cache=off. */
            noComptimeCache = true;
        } else if (strcmp(argv[i], "--comptime-cache") == 0) {
            fprintf(stderr, "extc: --comptime-cache needs a value: off, clear, or a directory\n");
            return 2;
        } else if (strncmp(argv[i], "--comptime-cache=", 17) == 0) {
            /* One option for the cache's whole life: off never reads or writes it, clear
             * deletes it and exits, and any other value is where it lives. A directory
             * literally named off or clear is the one spelling this steals; ./off is the
             * way out. */
            const char *v = argv[i] + 17;
            if (strcmp(v, "off") == 0) noComptimeCache = true;
            else if (strcmp(v, "clear") == 0) ctCacheClear = true;
            else if (*v) ctCacheDirArg = v;
            else {
                fprintf(stderr, "extc: --comptime-cache= needs a value: off, clear, or a directory\n");
                return 2;
            }
        } else if (strncmp(argv[i], "--comptime-allow=", 17) == 0) {
            comptimeAllow = argv[i] + 17;
        } else if (strcmp(argv[i], "--no-fuse") == 0) {
            /* Fusion (the level-2 S1 element chain) is on by default; this switch is for
             * differential testing and debugging: with it off, the same source takes the
             * unfused path. */
            noFuse = true;
        } else if (strcmp(argv[i], "--diagnostics-json") == 0) {
            diagJson = true;
        } else if (!strcmp(argv[i], "--diagnostics-report")) {
            reportJson = true;
        } else if (strcmp(argv[i], "--symbols-json") == 0) {
            symbolsJson = true;
        } else if (strcmp(argv[i], "--module-data") == 0) {
            tableOnly = indexOnly = checkOnly = true;
        } else if (strcmp(argv[i], "--module-ast") == 0) {
            astOnly = checkOnly = true;
        } else if (strcmp(argv[i], "--module-tape") == 0) {
            tapeOnly = checkOnly = true;
        } else if (strcmp(argv[i], "--module-lexemes") == 0) {
            moduleTokens = indexOnly = checkOnly = true;
        } else if (strcmp(argv[i], "--module-index") == 0) {
            indexOnly = checkOnly = true;
        } else if (strcmp(argv[i], "--check-only") == 0) {
            checkOnly = true;
        } else if (!strncmp(argv[i], "--native-contract=", 18)) {
            const char *file = argv[i] + 18;
            if (!*file) { fputs("extc: --native-contract= needs a file\n", stderr); return 2; }
            *(const char **)vecPush(&contracts) = file;
        } else if (strcmp(argv[i], "-fallow-c") == 0) {
            allowC = true;
        } else if (!strcmp(argv[i], "--backend") || !strncmp(argv[i], "--backend=", 10)) {
            const char *choice = strchr(argv[i], '=');
            choice = choice ? choice + 1 : (++i < argc ? argv[i] : NULL);
            if (choice && (!strcmp(choice, "legacy") || !strcmp(choice, "classic"))) {
                fprintf(stderr, "extc: requested backend or report unavailable in this build\n");
                return 2;
            }
            if (!choice || (strcmp(choice, "mir") && strcmp(choice, "readable-c"))) {
                fprintf(stderr, "extc: --backend requires mir or readable-c\n");
                return 2;
            }
            backend = choice;
        } else if (!strcmp(argv[i], "--freestanding")) {
            freestanding = true;
        } else if (!strcmp(argv[i], "--dump-mir-host") || !strcmp(argv[i], "--emit-mir-c")) {
            bool report = !strcmp(argv[i], "--dump-mir-host");
            if (emitMirC && report != dumpHost) {
                fprintf(stderr, "extc: choose either --dump-mir-host or --emit-mir-c\n");
                return 2;
            }
            dumpHost = report;
            emitMirC = true;
        } else if (!strcmp(argv[i], "--dump-mir-compare")) {
            fprintf(stderr, "extc: requested backend or report unavailable in this build\n");
            return 2;
        } else if (!strcmp(argv[i], "--dump-mir-gc-plan") || !strcmp(argv[i], "--dump-mir")) {
            bool plan = !strcmp(argv[i], "--dump-mir-gc-plan");
            if (dumpMir && plan != dumpPlan) {
                fprintf(stderr, "choose a single MIR report\n");
                return 2;
            }
            dumpPlan = plan;
            dumpMir = true;
        } else if (strcmp(argv[i], "--dump-c-bodies") == 0) {
            dumpCBodies = true;
        } else if (strcmp(argv[i], "--workspace-stdin") == 0) {
            workspaceStdin = true;
        } else if (strcmp(argv[i], "--source-stdin") == 0) {
            sourceStdin = true;
        } else if (strcmp(argv[i], "--no-line-map") == 0) {
            sourceOptions.omitLines = true;
        } else if (!strcmp(argv[i], "--remap-path-prefix") ||
                   !strncmp(argv[i], "--remap-path-prefix=", sizeof("--remap-path-prefix"))) {
            const char *pair = optValue(argv[i], "--remap-path-prefix", &i, argc, argv);
            const char *split = pair ? strchr(pair, '=') : NULL;
            if (!split || split == pair) {
                fprintf(stderr, "extc: `--remap-path-prefix` needs FROM=TO with a nonempty FROM\n");
                return 2;
            }
            CPathRule *rule = arenaAlloc(arena, sizeof *rule);
            *rule = (CPathRule){pair, split + 1, (size_t)(split - pair), sourceOptions.rules};
            sourceOptions.rules = rule;
        } else if (strcmp(argv[i], "-I") == 0) {
            if (++i >= argc) { fprintf(stderr, "extc: `-I` needs a directory\n"); return 2; }
            *(const char **)vecPush(&searchDirs) = argv[i];
        } else if (!strcmp(argv[i], "--target-cc") || !strncmp(argv[i], "--target-cc=", sizeof("--target-cc")) ||
                   !strcmp(argv[i], "--host-cc") || !strncmp(argv[i], "--host-cc=", sizeof("--host-cc"))) {
            bool target = argv[i][2] == 't';
            const char *key = target ? "--target-cc" : "--host-cc";
            const char *value = optValue(argv[i], key, &i, argc, argv);
            const char **slot = target ? &tools.target : &tools.host;
            if (!value || !*value || *slot) {
                fprintf(stderr, "extc: %s requires one compiler path and can be specified only once\n", key);
                return 2;
            }
            *slot = value;
        } else if (!strcmp(argv[i], "--ccflag") || !strncmp(argv[i], "--ccflag=", sizeof("--ccflag")) ||
                   !strcmp(argv[i], "--host-ccflag") || !strncmp(argv[i], "--host-ccflag=", sizeof("--host-ccflag"))) {
            bool host = argv[i][2] == 'h';
            const char *key = host ? "--host-ccflag" : "--ccflag";
            char *flag = (char *)optValue(argv[i], key, &i, argc, argv);
            if (!flag || !*flag) {
                fprintf(stderr, "extc: `%s` needs a flag\n", key);
                return 2;
            }
            if (host) *(char **)vecPush(&tools.hostFlags) = flag;
            else *(NativeArg *)vecPush(&nativeArgs) = (NativeArg){key, flag};
        } else if (!strcmp(argv[i], "-l") || !strcmp(argv[i], "-L") || !strcmp(argv[i], "--pkg-config")) {
            const char *option = argv[i];
            if (++i >= argc) {
                const char *what = !strcmp(option, "-l") ? "library name" :
                                   !strcmp(option, "-L") ? "directory" : "package name";
                fprintf(stderr, "extc: `%s` needs a %s\n", option, what);
                return 2;
            }
            *(NativeArg *)vecPush(&nativeArgs) = (NativeArg){option, argv[i]};
        } else if (strcmp(argv[i], "-o") == 0) {
            if (++i >= argc) { fprintf(stderr, "extc: `-o` needs a file name\n"); return 2; }
            outPath = argv[i];
        } else if (strcmp(argv[i], "--") == 0) {
            /* Everything after the separator belongs to the compiled program, not to
             * `extc`: `extc run -- -m demo x` runs the binary's `demo` entry. */
            progArgs = argv + i + 1;
            nProgArgs = argc - i - 1;
            break;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "extc: unknown option `%s`\n", argv[i]);
            return 2;
        } else if (!path) {
            path = argv[i];
        } else {
            fprintf(stderr, "extc: only one input file is supported\n");
            return 2;
        }
    }

    if (indexOnly && (doRun || doBuild || symbolsJson || dumpTokens || dumpCBodies || outPath || diagJson || workspaceStdin || reportJson || freestanding || doBundle)) return 2;
    if (reportJson && (diagJson || doRun || dumpMir || emitMirC || symbolsJson || dumpCBodies ||
                       dumpTokens || workspaceStdin || (!checkOnly && !doBuild && !outPath))) {
        fprintf(stderr, "extc: --diagnostics-report requires --check-only, --build or -o and exclusive stdout\n");
        return 2;
    }
    if (reportJson || (forgePlanning() && getenv("EXTC_FORGE_DIAGNOSTICS")))
        ctxBeginReport(arena, reportJson);
    if ((dumpMir || emitMirC) && ((dumpMir && emitMirC) || doBundle || dumpCBodies || symbolsJson || dumpTokens || checkOnly || doRun || doBuild || outPath)) {
        fprintf(stderr, "--dump-mir and --emit-mir-c each require a standalone invocation\n");
        return 1;
    }
    if (workspaceStdin && (sourceStdin || checkOnly == symbolsJson || dumpTokens ||
                           doRun || doBuild || doBundle || dumpCBodies || outPath || (symbolsJson && diagJson))) {
        fprintf(stderr, "extc: --workspace-stdin requires --check-only or --symbols-json"
                        " without --source-stdin or a build mode\n");
        return 2;
    }
    /* Select once before checking the prelude. A failed MIR compilation is final.
     * Standalone MIR diagnostics explicitly select their own analysis mode. */
    if (!backend && !dumpMir && !emitMirC) {
        const char *env = getenv("EXTC_BACKEND");
        if (env && *env) {
            if (!strcmp(env, "legacy") || !strcmp(env, "classic")) {
                fprintf(stderr, "extc: requested backend or report unavailable in this build\n");
                return 2;
            }
            if (strcmp(env, "mir")) {
                fprintf(stderr, "extc: EXTC_BACKEND requires mir\n");
                return 2;
            }
        }
    }
    bool readable = backend && !strcmp(backend, "readable-c");
    if (backend && dumpMir) {
        fprintf(stderr, "extc: --backend conflicts with the selected MIR output mode\n");
        return 2;
    }
    if (freestanding && (dumpMir || dumpCBodies || symbolsJson || dumpTokens ||
                         doRun || doBundle || checkOnly)) {
        fprintf(stderr, "extc: --freestanding requires MIR C output, --build or --dump-mir-host\n");
        return 2;
    }
    selectCompilers(&tools, freestanding);

    if (doRun && doBuild) {
        fprintf(stderr, "extc: choose either --run or --build\n");
        return 2;
    }
    if (nProgArgs && !doRun) {
        fprintf(stderr, "extc: program arguments after -- require run or --run\n");
        return 2;
    }

    /* A directory and a single file are different deliveries: one of them has to give. */
    if (doBundle && (doRun || doBuild || outPath)) {
        fprintf(stderr, "extc: `--bundle` writes a directory; it cannot be combined with "
                        "`--run`, `--build`, or `-o`\n");
        return 2;
    }

    /* The cache's maintenance switch answers before the source is looked for: clearing the
     * cache does not need a program, and a missing entry file is not a reason to refuse. */
    if (ctCacheClear) {
        ctCacheClearDir(ctCacheDir());
        return 0;
    }

    if (path && pathIsDir(path)) {
        /* `extc run src/` and `extc build .`: the argument names the project, not the
         * file. */
        discoverDir = path;
        path = NULL;
    }
    if (!path) {
        /* Only a mode that produces a binary can imply an entry file: plain `extc` with
         * no input still has nothing to do, and printing the usage is the honest answer. */
        if (!doRun && !doBuild && !doBundle) {
            usage(argv[0]);
            return 2;
        }
        if (!discoverDir) discoverDir = ".";
    }

    if (!path) {
        path = findProjectEntry(arena, discoverDir);
        if (!path) return 2;
    }

    /* Defer running pkg-config until after option and project validation. */
    Vec ccExtra;
    vecInit(&ccExtra, arena, sizeof(char *));
    for (size_t k = 0; k < nativeArgs.len; ++k) {
        NativeArg *arg = vecAt(&nativeArgs, k);
        if (!strcmp(arg->option, "--pkg-config")) {
            if (!appendPkgConfig(arena, &ccExtra, arg->value)) return 2;
        } else if (!strcmp(arg->option, "--ccflag")) {
            *(char **)vecPush(&ccExtra) = arg->value;
        } else {
            *(char **)vecPush(&ccExtra) = arenaPrintf(arena, "%s%s", arg->option, arg->value);
        }
    }

    size_t srcLen = 0;
    char *src;
    EditorInputs *inputs = NULL;
    if (workspaceStdin) {
        inputs = editor ? editorBuffers(arena, editor) : editorRead(arena);
        if (!inputs) {
            fprintf(stderr, "extc: expected distinct NUL-terminated path/source pairs on stdin\n");
            return 2;
        }
        src = editorSource(inputs, path, &srcLen);
        if (!src) {
            fprintf(stderr, "extc: --workspace-stdin has no buffer for `%s`\n", path);
            return 2;
        }
    } else if (sourceStdin) {
        /* Read the whole of stdin into the arena: an editor sends an unsaved buffer, and the
         * compiler must see it under the path it would otherwise open (module identity and
         * diagnostic positions both come from that path, not from the stream). */
        size_t cap = 1 << 16, len = 0;
        char *buf = (char *)arenaAlloc(arena, cap);
        size_t n;
        while ((n = fread(buf + len, 1, cap - len - 1, stdin)) > 0) {
            len += n;
            if (len + 1 >= cap) {
                size_t ncap = cap * 2;
                char *nb = (char *)arenaAlloc(arena, ncap);
                memcpy(nb, buf, len);
                buf = nb;
                cap = ncap;
            }
        }
        buf[len] = 0;
        src = buf;
        srcLen = len;
    } else {
        src = readWholeFile(arena, path, &srcLen);
    }
    if (!src) {
        fprintf(stderr, "extc: cannot read `%s`\n", path);
        return 1;
    }
    ctxSetDiagJson(diagJson);

    Ctx ctx;
    const ExtcRequest *observer = editor;
    if (!contracts.len && !observer && forgePlanning() && !freestanding && !noWarn &&
        !noNarrowArith && !warnOwnedView && !noFuse && !inputs && !memchr(src, 0, srcLen)) {
        observer = forgeCollect(arena, path, src, &searchDirs);
        if (observer) inputs = editorBuffers(arena, observer);
    }
    forgeSource(path, src, srcLen);
    ctxInit(&ctx, arena, path, src, srcLen);
    ctx.editor = observer;
    ctx.noWarn = noWarn;
    ctx.warnOwnedView = warnOwnedView;
    ctx.noNarrowArith = noNarrowArith;
    ctx.allowC = allowC;

    /* Token text and source spans survive parsing in the main context. */
    Vec toks;
    vecInit(&toks, tokens, sizeof(Token));
    PHASE("lex", lexAll(&ctx, &toks));
    if (tapeOnly && !ctx.hasError) return tapeWrite(&ctx, &toks);

    if (!ctx.hasError && dumpTokens) {
        Buf out;
        bufInit(&out, arena);
        for (size_t i = 0; i < vecLen(&toks); i++) {
            tokenDescribe((Token *)vecAt(&toks, i), &out);
            bufPutc(&out, '\n');
        }
        fputs(bufCstr(&out), stdout);
        return 0;
    }

    /* One module, initialised once: the prelude and the user file both append to it. */
    Module m;
    memset(&m, 0, sizeof m);
    moduleInit(&m, arena);

    /* One type table for the whole run. Types are interned and compared by pointer,
     * so a second table would turn the same `bool` into two different pointers. */
    TypeTable *tt = ttNew(arena, NULL);
    tt->providers = providerNew(arena);
    if (!tt->providers) return 1;
    for (size_t k = 0; k < contracts.len; ++k) {
        const char *file = *(const char **)vecAt(&contracts, k);
        size_t bytes = 0;
        const char *abi = readWholeFile(arena, file, &bytes);
        if (!providerLoad(tt->providers, file, abi, bytes)) return 1;
        forgeSource(file, abi, bytes);
    }
    tt->native = &tools;
    tt->queryCapability = mirQueryCapability;
    tt->measure = measureTarget;
    tt->selectTypes = runTypeBatch;
    tt->cacheTypes = !noComptimeCache;

    /* 1. the prelude */
    checkSetNoFuse(noFuse);
    Ctx *preludeCtx = NULL;
    if (!ctx.hasError && !loadPrelude(arena, tt, &m, &ctx, &preludeCtx)) return 1;

    /* 2. the root file is parsed into a module of its own first, because which
     *    modules to load is known only from its `use` declarations */
    Module rootm;
    memset(&rootm, 0, sizeof rootm);
    moduleInit(&rootm, arena);
    if (!ctx.hasError) PHASE("parse", parseModule(&ctx, arena, &toks, &rootm));
    if (astOnly && !ctx.hasError) return sdkWrite(&ctx, &rootm);

    /* 3. load the imported modules recursively, in topological order, merging them
     *    into the main module, so that the checker still sees one flat table: the
     *    loader has already resolved every qualified name */
    Vec moduleCtxs;
    vecInit(&moduleCtxs, arena, sizeof(Ctx *));
    bool modsOk = true;
    if (!ctx.hasError) {
        /* The loader (and the AST rewrites it drives) sits between parse and check; it
         * is timed separately here. */
        double t_ld = nowSec();
        modsOk = loadModules(arena, &m, &rootm, &ctx, path, &searchDirs, &moduleCtxs, inputs);
        phase("load", t_ld);
    }
    arenaReset(tokens);
    if (inputs && (diagJson || observer)) editorReport(inputs, &rootm, &ctx);

    /* Auto-link: every loaded module's own requirements (`<module>.link`). They are kept
     * apart from the command line's flags so the link order stays predictable -- the
     * program's dependencies in load order first, then whatever the user asked for. */
    Vec modExtra;
    vecInit(&modExtra, arena, sizeof(char *));
    Vec modLibs;
    vecInit(&modLibs, arena, sizeof(const char *));
    Vec modPkgs;
    vecInit(&modPkgs, arena, sizeof(const char *));
    if (modsOk && !loadModuleLinks(arena, &moduleCtxs, &modExtra, &modLibs, &modPkgs,
                                   freestanding || strcmp(tools.target, tools.host) ? NULL : moduleHost(arena)))
        return editor ? 1 : 2;
    *(char **)vecPush(&tools.compileFlags) = "-std=c11";
    *(char **)vecPush(&tools.compileFlags) = (char *)(optLevel ? optLevel : "-O2");
    *(char **)vecPush(&tools.compileFlags) = "-fwrapv";
    if (marchNative) *(char **)vecPush(&tools.compileFlags) = "-march=native";
    if (freestanding) *(char **)vecPush(&tools.compileFlags) = "-ffreestanding";
    if (!targetFlags(&tools, &ccExtra) || !targetFlags(&tools, &modExtra)) return 2;

    /* Hand the bare-name mappings the loader collected to the type table. The loader
     * does not know TypeTable and ttResolve knows nothing else, so the two are joined
     * here. Dropping this loop leaves `aliases` empty, and a bare name such as `pair`
     * then fails to resolve -- with a message that only says "unknown type pair",
     * which hides the real cause. */
    for (size_t i = 0; i < m.aliases.len; i++)
        *(Alias *)vecPush(&tt->aliases) = *(Alias *)vecAt(&m.aliases, i);
    /* `EXTC_DBG_M=1` prints those bare-name mappings. After mangling, the generated C
     * only mentions `liba$pair`, so a wrong mapping shows up as "unknown type pair",
     * which does not say whether the mapping or the lookup is at fault. Seeing the
     * table settles it. */
    if (dbgOn("EXTC_DBG_M")) {
        fprintf(stderr, "[mangle] bare-name return tickets: %zu", tt->aliases.len);
        for (size_t i = 0; i < tt->aliases.len; i++) {
            Alias *al = (Alias *)vecAt(&tt->aliases, i);
            fprintf(stderr, " %s.%s=>%s", al->importer ? al->importer : "<main>", al->from, al->to);
        }
        fprintf(stderr, "\n");
    }

    /* An error inside a module file was recorded in that file's own Ctx, so it has to be
     * rendered from there to name the right file and quote the right source line. */
    bool modDiag = false;
    for (size_t i = 0; i < moduleCtxs.len; i++) {
        Ctx *mc = *(Ctx **)vecAt(&moduleCtxs, i);
        if (mc && mc->hasError) {
            Buf d;
            bufInit(&d, arena);
            ctxRenderDiag(mc, &d);
            fputs(bufCstr(&d), stderr);
            modDiag = true;
        }
    }
    if (editor && (modDiag || !modsOk || ctx.hasError)) editorPartialImports(&rootm,&ctx);
    if (modDiag || !modsOk) {
        if (ctx.hasError) ctxFlushErrors(&ctx);
        return 1;
    }

    /* Type checking is a pass of its own that writes its results back into the tree.
     * Code generation then performs no type inference at all. */
    planCtReset();
    const char *lowerSnapshot = NULL;
    if (!ctx.hasError) {
        if (!ttPrepareDerived(tt, &ctx, &m)) {
            if (ctx.hasError) ctxFlushErrors(&ctx);
            for (size_t k = 0; k < m.types.len; ++k) {
                Ctx *source = (*(TypeDef **)vecAt(&m.types, k))->ctx;
                if (source && source != &ctx && source->hasError) {
                    ctxFlushErrors(source);
                    break;
                }
            }
            return 1;
        }
        ttRegister(tt, &m);
        ttBindLengths(tt, &m);
        g_explainRoot = true;       /* this is the file the user named */
        hostSet("EXTC_EXPLAIN_ROOT", "1", 1);
        /* Keep published SDK records immutable. A target may have a private
         * Forge snapshot as well. Editor requests always observe the walk. */
        Buf published;
        bufInit(&published, arena);
        bool capture = false;
        for (size_t k = 0; !observer && k < moduleCtxs.len; ++k) {
            Ctx *dep = *(Ctx **)vecAt(&moduleCtxs,k);
            if (!dep || !dep->sdkId) continue;
            if (moduleTokens) {
                dep->sdkLowered = arenaAlloc(arena,sizeof(Buf));
                bufInit(dep->sdkLowered,arena);
            }
            if (moduleTokens && !dep->sdkSize) {
                dep->sdkCapture = arenaAlloc(arena,sizeof(Buf));
                bufInit(dep->sdkCapture,arena);
                capture = true;
            } else if (dep->sdkSize && !dep->warnOwnedView) {
                bufPutn(&published, dep->sdkFacts, dep->sdkSize);
            }
        }
        const char *procedures = forgePlanning() && !observer
                               ? getenv("EXTC_FORGE_PROCEDURES") : NULL;
        if (procedures && *procedures) {
            size_t length = 0;
            const char *prior = noComptimeCache ? NULL : readWholeFile(arena, procedures, &length);
            lowerSnapshot = freestanding ? NULL : getenv("EXTC_FORGE_LOWER");
            if (lowerSnapshot && *lowerSnapshot) {
                size_t n = 0;
                const char *data = noComptimeCache ? NULL : readWholeFile(arena, lowerSnapshot, &n);
                mirLowerCacheBegin(tt, data, n);
            }
            if (published.len && length) bufPutn(&published,prior,length);
            if (!published.len) checkProceduresBegin(tt,prior,length,false);
        }
        if (published.len || capture) {
            checkProceduresBegin(tt,published.data,published.len,!procedures || !*procedures);
        }
        PHASE("check", checkModule(&ctx, arena, tt, &m));
        if (tt->procedures) {
            Buf stats;
            bufInit(&stats, arena);
            const Buf *next = checkProceduresEnd(tt, &stats);
            if (published.len && getenv("EXTC_DBG_TIME"))
                fprintf(stderr,"[sdk] facts=%zu procedures=%s\n",published.len,bufCstr(&stats));
            if (procedures && *procedures && writeFile(procedures, next->len ? next->data : "", next->len))
                forgeEvent("procedures", bufCstr(&stats));
        }
        if (observer) editorDeclarations(&ctx,&m);
    }

    /* A body that lives in a module is checked under **that file's** context, so a mistake
     * found there is recorded in that file's Ctx, not the entry file's. Rendering only
     * `ctx` would drop it: the compiler would carry on and generate C for a program it
     * just rejected -- a wrong position is bad, silence is worse. Render every context
     * that failed, and do not reach code generation when any of them did. */
    /* Deferred generic checks may diagnose a body in the embedded prelude. */
    if (preludeCtx) *(Ctx **)vecPush(&moduleCtxs) = preludeCtx;
    bool bodyDiag = false;
    for (size_t i = 0; i < moduleCtxs.len; i++) {
        Ctx *mc = *(Ctx **)vecAt(&moduleCtxs, i);
        if (!mc || !mc->hasError) continue;
        /* The prelude can share a parsed tree and has no editor observer
         * during loading. Its deferred diagnostics still belong to this
         * request. Writing raw JSON here would corrupt the worker stream. */
        if (mc == preludeCtx) mc->editor = observer;
        Buf d;
        bufInit(&d, arena);
        ctxRenderDiag(mc, &d);
        fputs(bufCstr(&d), stderr);
        bodyDiag = true;
    }

    /* Editor integration: the declaration table, or a checker-only run, both stop here.
     * `--symbols-json` implies "do not generate C": the caller wants the outline, not a
     * translation, and keeping the two apart is what makes the LSP response small. */
    const char *ctBase = path ? baseName(arena, path) : "stdin";
    ctBase = doBundle ? "prog" : arenaPrintf(arena, "%s.mir", ctBase);
    const char *ctRunDir = getenv("EXTC_RUN_DIR");
    if (!ctRunDir || !*ctRunDir) ctRunDir = "build";
    Vec ctLink;
    vecInit(&ctLink, arena, sizeof(char *));
    bool materialized = false;
    Buf hostReport;
    bufInit(&hostReport, arena);
    McProject *project = readable && doBundle ? arenaAllocZero(arena, sizeof *project) : NULL;
    size_t productPrefix = 0;
    CProduct product = {.hostReport = dumpHost ? &hostReport : NULL,
                        .partitioned = !readable && forgePlanning() && getenv("EXTC_FORGE_PARTITIONED"),
                        .allowNoEntry = !freestanding && !emitMirC && !doRun && !doBuild && !doBundle,
                        .source = sourceOptions};
    MirModule unit;
    MirOrigins origins;
    MirAnalyses *analyses = NULL;
    const char *mirSnapshot = forgePlanning() && !editor ? getenv("EXTC_FORGE_MIR") : NULL;
    bool rootsOnly = false;
    const char *mirMode = dumpHost ? "--dump-mir-host" : emitMirC ? "--emit-mir-c" :
                          readable ? "--backend=readable-c" : "--backend=mir";
validateProduct:
    if (!ctx.hasError && !bodyDiag && !dumpCBodies && !symbolsJson) {
        mirCheckpoint(arena, "frontend");
        if (!mirLowerProduct(arena, tt, &m, path, &unit, &origins, rootsOnly)) {
            fprintf(stderr, "invalid MIR for %s\n", path);
            return 1;
        }
        if (lowerSnapshot && *lowerSnapshot) {
            Buf stats;
            bufInit(&stats, arena);
            const Buf *record = mirLowerCacheFinish(tt, &stats);
            if (record && writeFile(lowerSnapshot, record->len ? record->data : "", record->len))
                forgeEvent("lower_reuse", bufCstr(&stats));
            lowerSnapshot = NULL;
        }
        unit.freestanding = rootsOnly;
        mirCheckpoint(arena, "lower");
        if (timeOn()) fprintf(stderr, "[mir-size] bodies=%zu instructions=%zu type-instances=%zu\n",
                              unit.bodies.len, unit.instructionCount, tt->instances.len);
        analyses = mirAnalyses(&unit, &origins);
        if (mirSnapshot && *mirSnapshot && (!freestanding || rootsOnly) &&
            (checkOnly || materialized || !tt->patterns || !planCtCount())) {
            size_t length = 0;
            const char *prior = noComptimeCache ? NULL : readWholeFile(arena, mirSnapshot, &length);
            mirReuseBegin(analyses, prior, length);
        }
        for (size_t j = 0; j < unit.bodies.len; j++) {
            MirBody *body = vecAt(&unit.bodies, j);
            const MirType *ret = mirType(&unit, body->decl->returnType);
            if (!ret || ret->kind != MT_NEVER) continue;
            const MirControl *control = mirControl(analyses, j);
            if (!control->neverReturns) {
                reportMir(&ctx, &moduleCtxs, &origins, (MirDiagnostic){j, SIZE_MAX,
                    .diag={.line=control->normalLine, .category="control", .code="E0302",
                     .msg=arenaPrintf(arena, "function %s declared never can return normally", body->decl->name)}});
                return 1;
            }
        }
        const char *incomplete = NULL;
        Vec warnings;
        vecInit(&warnings, arena, sizeof(MirDiagnostic));
        MirBodyId failed = SIZE_MAX;
        const char *violation = mirCheckProtocols(analyses, (noWarn || rootsOnly) ? NULL : &warnings, &incomplete, &failed);
        for (size_t k = 0; k < warnings.len; ++k)
            reportMir(&ctx, &moduleCtxs, &origins, *(MirDiagnostic *)vecAt(&warnings, k));
        mirCheckpoint(arena, "protocol");
        if (violation || (incomplete && !dumpMir && !dumpPlan)) {
            MirBody *body = vecAt(&unit.bodies, failed);
            reportMir(&ctx, &moduleCtxs, &origins, (MirDiagnostic){failed, SIZE_MAX,
                .diag={.line=body->declarationLine, .category="protocol", .code="E0401",
                 .msg=violation ? violation : incomplete}});
            return 1;
        }
        if (dumpMir && !dumpPlan) {
            mirPrintReport(stdout, analyses);
            if (incomplete) fprintf(stdout, "protocol blocked: %s\n", incomplete);
            return ferror(stdout) ? 1 : 0;
        }
        const char *error = mirOptimize(analyses);
        if (error) {
            fprintf(stderr, "%s: %s\n", dumpPlan ? "--dump-mir-gc-plan" : mirMode, error);
            return 1;
        }
        if (dumpPlan) return mirPrintGcPlan(stdout, analyses, incomplete) ? 0 : 1;
        mirCheckpoint(arena, "fold");
        MirDiagnostic issue = checkOnly && mirSnapshot && !observer && !freestanding && !noComptimeCache
                             ? mirValidateCheck(analyses) : mirValidateProgram(analyses);
        mirCheckpoint(arena, "validate");
        if (issue.diag.msg) {
            labelForeignDeclaration(&m, &issue);
            reportMir(&ctx, &moduleCtxs, &origins, issue);
            return 1;
        }
        /* Keep diagnostics for unused source functions. Only the second,
         * exported closure determines the independent target's services. */
        if (freestanding && !rootsOnly) {
            rootsOnly = true;
            goto validateProduct;
        }
        if (tableOnly) {
            if (!moduleTables(arena, &rootm, &unit)) return 0;
            fprintf(stderr, "expected a module of closed integer array constants\n");
            return 1;
        }
        if (moduleTokens) {
            sealScalarSummaries(&unit,&origins,analyses,&moduleCtxs);
            return moduleLexemes(arena, &moduleCtxs);
        }
        if (indexOnly) return moduleIndex(arena, &m, &ctx, &unit, analyses);
        if (checkOnly) {
            finishMirSnapshot(arena, analyses, mirSnapshot);
            if (forgePlanning() && !editor && getenv("EXTC_FORGE_GRAPH"))
                forgeTraceProgram(&unit, &origins, false);
        }
        if (observer) {
            mirEditorReport(&ctx, &unit, &origins, analyses);
            forgeEditorComplete();
        }
    }
    if (!ctx.hasError && !bodyDiag && dumpCBodies) return emitCBodiesDump(stdout, arena, &m);
    if (!ctx.hasError && !bodyDiag && symbolsJson) { editorOutline(&m, &ctx); return 0; }
    if (!ctx.hasError && !bodyDiag) {
        ctxDiagPhase(DIAG_COMPTIME);
        if (checkOnly) return 0;
    }

    /* Value-level comptime: the checker recorded one site per call made from run-time
     * code, and each of them needs a value before the product can be written. The pass
     * runs the program's own runner, so a site's value is produced by the same code that
     * would have produced it at run time. */
    /* Side files land in the run directory, which the product build chooses later; choose
     * the same values here, with the same default, so both halves agree. */
    if (!materialized && !ctx.hasError && !bodyDiag && planCtCount() > 0) {
        /* The bundle directory is where its side files live: the generated C there only
         * names them. Every other mode either links them into the build directory or keeps
         * the values inline in one self-contained file. */
        const char *ctSidecarDir = doBundle ? bundleDir
                                 : ((doRun || doBuild) ? ctRunDir : NULL);
        Vec empty = {0};
        if (!runComptimePass(&ctx, arena, tt, &m, tools.split ? &tools.hostFlags : &ccExtra,
                             tools.split ? &empty : &modExtra, !noComptimeCache, comptimeAllow,
                             ctSidecarDir, ctBase, freestanding || forgePlanning() ? NULL : &ctLink, doBundle, &moduleCtxs)) {
            Buf rd;
            bufInit(&rd, arena);
            ctxRenderDiag(&ctx, &rd);
            fputs(bufCstr(&rd), stderr);
            return 1;
        }
        /* Rebuild only when compile-time keys change the CFG. This keeps
         * the first pass conservative and check-only non-executing, and
         * never invokes the user's runner twice. */
        if (tt->patterns) {
            Ctx *err = checkFrozenPatterns(tt);
            if (err) { ctxFlushErrors(err); return 1; }
            materialized = true;
            rootsOnly = false;
            goto validateProduct;
        }
    }

    Buf c;
    bufInit(&c, arena);
    double t_cg0 = nowSec();
    if (!ctx.hasError && !bodyDiag) {
        ctxDiagPhase(DIAG_EMIT);
        if (planCtCount()) {
            product.symbolCount = (size_t)planCtCount();
            product.symbols = arenaAllocZero(arena, product.symbolCount * sizeof *product.symbols);
            for (size_t k = 0; k < unit.globals.len; k++) {
                MirGlobal *g = vecAt(&unit.globals, k);
                if (!g->buildSlot) continue;
                size_t index = g->buildSlot - 1;
                if (index >= product.symbolCount) {
                    fprintf(stderr, "%s: missing build-time slot %zu\n", mirMode, index);
                    return 1;
                }
                g->packedBytes = planCtResult((int)index, &g->byteCount);
                product.symbols[index] = planCtExternal((int)index);
            }
            if (!mirVerify(&unit)) {
                fprintf(stderr, "%s: invalid frozen value\n", mirMode);
                return 1;
            }
        }
        if (getenv("EXTC_EXPLAIN_MEMORY")) mirPrintMemory(stderr, analyses);
        mirCheckpoint(arena, "before-emit");
        if (doBundle) {
            product.constantData = arenaAllocZero(arena, sizeof(Buf));
            bufInit(product.constantData, arena);
            product.constantThreshold = EXTC_CT_SIDE_FILE_MIN;
        }
        if (project) project->nativeLink = ccExtra.len || modExtra.len || nativeArgs.len;
        bool canRename = readable && !nativePreprocessorInput(&ccExtra) && !nativePreprocessorInput(&modExtra);
        const char *error = canRename ? mirEmitReadableC(&unit, &origins, analyses, &c, &product, project)
                                   : mirEmitC(&unit, &origins, analyses, &c, &product);
        mirCheckpoint(arena, "emit");
        if (error) {
            ctxReport(&ctx, (Diag){.category="backend", .code="E0902",
                                  .msg=arenaPrintf(arena, "%s: %s", mirMode, error)});
            ctxFlushErrors(&ctx);
            return 1;
        }
        finishMirSnapshot(arena, analyses, mirSnapshot);
        if (forgePlanning() && getenv("EXTC_FORGE_GRAPH")) forgeTraceProgram(&unit, &origins, false);
        appendLayoutChecks(&c, tt);
        ctxDiagPhase(DIAG_DONE);
        if (emitMirC) {
            fputs(bufCstr(dumpHost ? &hostReport : &c), stdout);
            return ferror(stdout) ? 1 : 0;
        }
    }
    phase("codegen", t_cg0);

    if (ctx.hasError) {
        Buf diag;
        bufInit(&diag, arena);
        ctxRenderDiag(&ctx, &diag);
        fputs(bufCstr(&diag), stderr);
        return 1;
    }
    if (bodyDiag) return 1;      /* the module files' errors are already rendered above */

    /* Record the link requirements in the artifact: generated C that needs `-lz` without
     * saying so is a build trap -- compiled by hand it fails with a wall of undefined
     * references, far from the extC declaration that caused it. The comment is
     * deliberately machine-readable (`extc-libs:`), so a build system can read the
     * requirements back out of the artifact.
     *
     * Both sources count: each loaded module's `<module>.link` and the command line's
     * flags. The names in the comment are sorted and de-duplicated -- it describes a set,
     * and two builds that need the same libraries in a different order must produce the
     * same bytes; the **link line** keeps declaration order: a static library resolves
     * symbols left to right, so reordering is not the compiler driver's business. The
     * line is not emitted when there is nothing to say, so a program that links nothing
     * stays byte-identical. */
    Vec allLibs;
    vecInit(&allLibs, arena, sizeof(const char *));
    for (size_t k = 0; k < vecLen(&modLibs); k++)
        *(const char **)vecPush(&allLibs) = *(const char **)vecAt(&modLibs, k);
    Vec allPkgs;
    vecInit(&allPkgs, arena, sizeof(const char *));
    for (size_t k = 0; k < vecLen(&modPkgs); k++)
        *(const char **)vecPush(&allPkgs) = *(const char **)vecAt(&modPkgs, k);
    for (size_t k = 0; k < nativeArgs.len; ++k) {
        NativeArg *arg = vecAt(&nativeArgs, k);
        if (!strcmp(arg->option, "-l")) *(const char **)vecPush(&allLibs) = arg->value;
        if (!strcmp(arg->option, "--pkg-config")) *(const char **)vecPush(&allPkgs) = arg->value;
    }

    if (vecLen(&allLibs) > 0 || vecLen(&allPkgs) > 0) {
        Buf head;
        bufInit(&head, arena);
        if (vecLen(&allLibs) > 0) {
            const char **items = (const char **)vecAt(&allLibs, 0);
            size_t n = vecLen(&allLibs);
            for (size_t k = 1; k < n; k++) {          /* insertion sort: n is tiny */
                const char *key = items[k];
                size_t j = k;
                while (j > 0 && strcmp(items[j - 1], key) > 0) { items[j] = items[j - 1]; j--; }
                items[j] = key;
            }
            bufPuts(&head, "/* extc-libs:");
            for (size_t k = 0; k < n; k++) {
                if (k > 0 && strcmp(items[k], items[k - 1]) == 0) continue;
                bufPrintf(&head, " %s", items[k]);
            }
            bufPuts(&head, " */\n");
        }
        if (vecLen(&allPkgs) > 0) {
            const char **items = (const char **)vecAt(&allPkgs, 0);
            size_t n = vecLen(&allPkgs);
            for (size_t k = 1; k < n; k++) {
                const char *key = items[k];
                size_t j = k;
                while (j > 0 && strcmp(items[j - 1], key) > 0) { items[j] = items[j - 1]; j--; }
                items[j] = key;
            }
            bufPuts(&head, "/* extc-pkg-config:");
            for (size_t k = 0; k < n; k++) {
                if (k > 0 && strcmp(items[k], items[k - 1]) == 0) continue;
                bufPrintf(&head, " %s", items[k]);
            }
            bufPuts(&head, " */\n");
        }
        productPrefix = head.len;
        bufPutn(&head, bufCstr(&c), c.len);
        c = head;
    }

    /* `--check-c`: syntax-check the generated C. This has to run before the
     * `if (!doRun)` block below, which prints the C and returns, or the check would
     * only ever happen under `--run`. */
    if (doCheckC && !doRun) {
        const char *ccx = tools.target;
        char tmp[4096];
        if (!hostTemp(tmp, sizeof tmp, "syntaxcheck")) return 1;
        int fd = mkstemp(tmp);
        if (fd < 0) {
            fprintf(stderr, "extc: cannot write the syntax-check file\n");
            return 1;
        }
        FILE *f = fdopen(fd, "wb");
        if (!f) {
            close(fd);
            unlink(tmp);
            fprintf(stderr, "extc: cannot write the syntax-check file\n");
            return 1;
        }
        size_t written = fwrite(bufCstr(&c), 1, c.len, f);
        int closed = fclose(f);
        if (written != c.len || closed != 0) {
            unlink(tmp);
            fprintf(stderr, "extc: cannot write the syntax-check file\n");
            return 1;
        }
        Vec checkArgv;
        vecInit(&checkArgv, arena, sizeof(char *));
        *(char **)vecPush(&checkArgv) = (char *)ccx;
        appendArguments(&checkArgv, &tools.compileFlags);
        *(char **)vecPush(&checkArgv) = (char *)"-fsyntax-only";
        *(char **)vecPush(&checkArgv) = (char *)"-w";
        *(char **)vecPush(&checkArgv) = (char *)"-x";
        *(char **)vecPush(&checkArgv) = (char *)"c";
        *(char **)vecPush(&checkArgv) = tmp;
        *(char **)vecPush(&checkArgv) = NULL;
        int checkRc = runCmd((char *const *)vecAt(&checkArgv, 0));
        unlink(tmp);
        if (checkRc != 0) {
            fprintf(stderr, "extc: **the generated C does not compile** -- this is an extc"
                            " bug, not a mistake in your program\n");
            return 1;
        }
    }

    if (doBundle) {
        Vec bundleExtra;
        vecInit(&bundleExtra, arena, sizeof(char *));
        for (size_t k = 0; k < vecLen(&ccExtra); k++)
            *(char **)vecPush(&bundleExtra) = *(char **)vecAt(&ccExtra, k);
        for (size_t k = 0; k < vecLen(&modExtra); k++)
            *(char **)vecPush(&bundleExtra) = *(char **)vecAt(&modExtra, k);
        if (project && project->length) {
            Buf driver;
            bufInit(&driver, arena);
            bufPutn(&driver, c.data, productPrefix);
            bufPutn(&driver, project->driver.data, project->driver.len);
            size_t end = productPrefix + project->length;
            bufPutn(&driver, c.data + end, c.len - end);
            c = driver;
        }
        if (!writeBundle(&ctx, arena, bundleDir, &c, &ctLink, &bundleExtra,
                         &tools.machineFlags, &product, project)) {
            Buf diag;
            bufInit(&diag, arena);
            ctxRenderDiag(&ctx, &diag);
            fputs(bufCstr(&diag), stderr);
            return 1;
        }
        return 0;
    }

    if (overlapsInput(arena, outPath, path, &contracts)) {
        fprintf(stderr, "extc: output '%s' would overwrite the input file\n", outPath);
        return 2;
    }

    if (!doRun && !doBuild) {
        if (outPath) {
            char *text = bufCstr(&c);
            if (!writeFile(outPath, text, c.len)) {
                fprintf(stderr, "extc: cannot write `%s`\n", outPath);
                return 1;
            }
        } else if (!doCheckC) {      /* under `--check-c` with no `-o`, dumping the C to
                                      * stdout again would only add noise */
            fputs(bufCstr(&c), stdout);
        }
        return 0;
    }

    /* `--run`: write <run dir>/<base>.c, compile it, then run the result.
     *
     * The run directory is `build` unless `EXTC_RUN_DIR` says otherwise. Two `extc --run`
     * invocations that happen to share a source basename (`a/generic.extc` and
     * `b/generic.extc`, say) write the same two paths, so running them at the same
     * time truncates the generated C and replaces the binary under a running program -- the
     * caller gets a spurious failure. A caller that runs several programs at once gives each
     * one its own directory. Unset (the default, and what every existing caller gets) the
     * paths are exactly `build/<base>.c` and `build/<base>`. */
    const char *base = baseName(arena, path);
    const char *runDir = getenv("EXTC_RUN_DIR");
    if (!runDir || !*runDir) runDir = "build";
    if (hostMkdir(runDir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "extc: cannot create `%s/`: %s\n", runDir, strerror(errno));
        return 1;
    }

    const char *cPath = arenaPrintf(arena, "%s/%s.c", runDir, base);
    /* With `--build`, `-o` names the **binary** (with `--run` it still names the generated
     * C, because there is no other output to name). Without `-o`, both modes use
     * `build/<name>` the way `--run` always has. */
    const char *cc = tools.target;
    const char *object = hostPlatform.object;
    if (!freestanding && tools.split) {
        object = targetObject(arena, &tools, doRun);
        if (doRun && (!object || strcmp(object, hostPlatform.object))) {
            fprintf(stderr, "extc: --run requires a native target; use --build for cross-compilation\n");
            return 2;
        }
        if (!object) {
            fprintf(stderr, "extc: cannot identify the target from %s -dumpmachine\n", cc);
            return 1;
        }
    }
    const char *suffix = freestanding ? ".o" : !strcmp(object, "coff") ? ".exe" : "";
    const char *binPath = (doBuild && outPath) ? outPath : arenaPrintf(arena, "%s/%s%s", runDir, base, suffix);
    if (overlapsInput(arena, cPath, path, &contracts) || overlapsInput(arena, binPath, path, &contracts) ||
        sameDestination(arena, cPath, binPath) || (doRun && sameDestination(arena, outPath, binPath))) {
        fprintf(stderr, "extc: source, generated C and executable must use distinct paths\n");
        return 2;
    }
    char *text = bufCstr(&c);
    if (!writeFile(cPath, text, c.len)) {
        fprintf(stderr, "extc: cannot write `%s`\n", cPath);
        return 1;
    }
    /* Keep the .c path for the C compiler even if -o names a file without
     * an extension. This also preserves the location of generated side files. */
    if (doRun && outPath && !sameDestination(arena, outPath, cPath) && !writeFile(outPath, text, c.len)) {
        fprintf(stderr, "extc: cannot write '%s'\n", outPath);
        return 1;
    }

    /* `-fwrapv` makes signed overflow wrap, and makes that wrap defined behaviour.
     *
     * Without it, the maximum i32 plus 1 is signed overflow, which is undefined
     * behaviour: under `-O1` it happens to wrap, but the C standard does not promise
     * that, and `-O2`'s strict-overflow assumptions can delete a test such as
     * `if (x + 1 > x)` entirely. extC promises not to hand undefined behaviour to the
     * programmer, so the generated code may not contain any. This flag turns that class
     * of case into defined wrap: the smallest step, matching what gcc actually does,
     * turning "happens to" into "is guaranteed to". */
    Vec ccArgv;
    vecInit(&ccArgv, arena, sizeof(char *));
    *(char **)vecPush(&ccArgv) = (char *)cc;
    if (freestanding) {
        /* Leave startup, target helpers and any device providers to the
         * consuming linker. Do not add hosted libraries or a second input. */
        appendArguments(&ccArgv, &tools.compileFlags);
        *(char **)vecPush(&ccArgv) = "-ffunction-sections";
        *(char **)vecPush(&ccArgv) = "-fdata-sections";
        *(char **)vecPush(&ccArgv) = "-c";
        *(char **)vecPush(&ccArgv) = (char *)cPath;
        *(char **)vecPush(&ccArgv) = "-o";
        *(char **)vecPush(&ccArgv) = (char *)binPath;
        *(char **)vecPush(&ccArgv) = NULL;
        if (forgePlanning()) return forgeNative((char **)ccArgv.data, cPath, binPath);
        if (!runCmd((char **)ccArgv.data)) return 0;
        fprintf(stderr, "extc: target object compilation failed for `%s`\n", cPath);
        return 1;
    }
    *(char **)vecPush(&ccArgv) = (char *)"-std=c11";
    *(char **)vecPush(&ccArgv) = (char *)(optLevel ? optLevel : "-O2");
    *(char **)vecPush(&ccArgv) = (char *)"-fwrapv";
    if (marchNative) *(char **)vecPush(&ccArgv) = (char *)"-march=native";
                       /* The compiler derives helpers such as `_debug`, `_eq`, and
                        * `_find` for every type the program uses; the ones nobody calls
                        * would otherwise stay in the binary. Letting the linker drop
                        * unreferenced sections does not change semantics. */
    *(char **)vecPush(&ccArgv) = (char *)"-ffunction-sections";
    *(char **)vecPush(&ccArgv) = (char *)"-fdata-sections";
    *(char **)vecPush(&ccArgv) = !strcmp(object, "mach-o")
                               ? (char *)"-Wl,-dead_strip" : (char *)"-Wl,--gc-sections";
    *(char **)vecPush(&ccArgv) = (char *)"-o";
    *(char **)vecPush(&ccArgv) = (char *)binPath;
    *(char **)vecPush(&ccArgv) = (char *)cPath;
    /* Side files hold build-time values too large for a C initializer; the assembler
     * already made them objects, and they sit with the product's own object. */
    for (size_t k = 0; k < vecLen(&ctLink); k++)
        *(char **)vecPush(&ccArgv) = *(char **)vecAt(&ctLink, k);
    /* Order on the link line: **what the user wrote, then what the modules need**.
     * The linker resolves left to right with `--as-needed`, so a library placed before
     * the object that needs it is dropped: `app.c --ccflag shim.c` (a source the user
     * passed) must come before a module's `-l`, or the shim's undefined symbols survive
     * the library. This is the classic "objects before libraries" rule, and module flags
     * keep load order among themselves (the loader loads dependencies first). */
    for (size_t k = 0; k < vecLen(&ccExtra); k++)
        *(char **)vecPush(&ccArgv) = *(char **)vecAt(&ccExtra, k);
    for (size_t k = 0; k < vecLen(&modExtra); k++)
        *(char **)vecPush(&ccArgv) = *(char **)vecAt(&modExtra, k);
    mirLinkLibs(&ccArgv, &product, object);
    *(char **)vecPush(&ccArgv) = NULL;
    if (forgePlanning()) return forgeNative((char **)ccArgv.data, cPath, binPath);
    double start = stageTime();
    int rc = runCmd((char *const *)vecAt(&ccArgv, 0));
    stageElapsed("target-build", start);
    if (rc != 0) {
        fprintf(stderr, "extc: C compiler failed (exit %d) on `%s`\n", rc, cPath);
        return 1;
    }

    if (doBuild) return 0;              /* the binary is the output; do not run it */

    /* The program's own arguments follow its path, exactly as if it had been started by
     * the shell: `extc run -- a b` is `./build/main a b`. */
    char **runArgv = (char **)arenaAlloc(arena, sizeof(char *) * ((size_t)nProgArgs + 2));
    runArgv[0] = (char *)binPath;
    if (nProgArgs) memcpy(runArgv + 1, progArgs, sizeof(char *) * (size_t)nProgArgs);
    runArgv[nProgArgs + 1] = NULL;
    return runCmd(runArgv);
}

#include "forge_cli.inc"

/**
 * @brief Run one compilation: parse the command line, load, check, generate, and compile
 *        and run the result as requested.
 *
 * @param argc  Argument count.
 * @param argv  Argument vector; argv[0] is the program name.
 * @return      0 on success; 1 when the program does not compile; 2 when the command
 *              line itself is wrong. Under `--run` it is the compiled program's own
 *              exit code.
 */
int extcDriver(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--forge-protocol")) {
        puts("{\"protocol\":1,\"tool\":\"extc\",\"capabilities\":[\"plan\",\"facts\"]}");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--forge-protocol=1")) return 0;
    if (forgeCommand(argc, argv)) return forgeCommandRun(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--forge-plan")) {
        if (argc < 5 || (strcmp(argv[3], "--build") && strcmp(argv[3], "--check-only")) ||
            !forgeBegin(argv[2])) {
            fprintf(stderr, "extc: cannot start build plan\n");
            return 2;
        }
        argv[2] = argv[0];
        argv += 2;
        argc -= 2;
    }
    Arena arena, tokens;
    arenaInit(&arena, 64 * 1024);
    arenaInit(&tokens, 0);
    int status = runDriver(argc, argv, &arena, &tokens, NULL);
    forgeCollectFinish(status == 0);
    const char *report = ctxFinishReport(status == 0);
    if (report) {
        if (forgePlanning()) forgeEvent("analysis", report);
        else if (puts(report) < 0) status = 1;
    }
    /* Early exits such as --dump-tokens still own their token blocks. */
    arenaReset(&tokens);
    arenaReset(&arena);
    if (!forgeEnd(status == 0)) return 1;
    return status;
}

/** @brief Enter the normal driver without passing editor buffers through stdin. */
int extcAnalyzeNative(const ExtcRequest *r, int count, char **contracts) {
    if (!r || r->abi != EXTC_EDITOR_ABI || !r->emit || !r->entry || !*r->entry ||
        !r->files || !r->count || r->includeCount > 4096 || (r->includeCount && !r->includes))
        return 2;
    for (size_t i = 0; i < r->includeCount; ++i)
        if (!r->includes[i] || !*r->includes[i]) return 2;
    Arena arena, tokens;
    arenaInit(&arena, 64 * 1024);
    arenaInit(&tokens, 0);
    char **args = arenaAlloc(&arena, (7 + (size_t)count + r->includeCount * 2) * sizeof(char *));
    int n = 0;
    args[n++] = "extc";
    args[n++] = "--backend=mir";
    for (int j = 0; j < count; ++j) args[n++] = contracts[j];
    args[n++] = "--workspace-stdin";
    args[n++] = "--diagnostics-json";
    args[n++] = "--check-only";
    for (size_t i = 0; i < r->includeCount; ++i) {
        args[n++] = "-I";
        args[n++] = (char *)r->includes[i];
    }
    args[n++] = (char *)r->entry;
    args[n] = NULL;
    int status = runDriver(n, args, &arena, &tokens, r);
    arenaReset(&tokens);
    arenaReset(&arena);
    return status;
}

/** @brief Editor sessions never grant permission to load a native package. */
int extcAnalyzeCurrent(const ExtcRequest *r) {
    return extcAnalyzeNative(r, 0, NULL);
}
