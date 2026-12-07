/**
 * @file main.c
 * @brief The extC compiler driver: command line, pipeline, and the `--run` shortcut.
 *
 *   extc --dump-tokens foo.extc        lex only
 *   extc foo.extc                      print the generated C to stdout
 *   extc -o foo.c foo.extc             write it to a file
 *   extc --run foo.extc                generate C, compile it, run it
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "version.h"

/* `extc --version` says what it is running on, because a bug report without the target is
 * half a bug report and the cheapest thing to add. */
#if defined(__linux__)
#define EXTC_TARGET_OS "linux"
#elif defined(__APPLE__)
#define EXTC_TARGET_OS "macos"
#elif defined(_WIN32)
#define EXTC_TARGET_OS "windows"
#else
#define EXTC_TARGET_OS "unknown"
#endif
#if defined(__x86_64__) || defined(_M_X64)
#define EXTC_TARGET_ARCH "x86_64"
#elif defined(__aarch64__)
#define EXTC_TARGET_ARCH "aarch64"
#else
#define EXTC_TARGET_ARCH "unknown"
#endif
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/resource.h>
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
#include "codegen.h"
#include "plan.h"      /* planBuiltinHolder: a builtin-name struct needs no C definition */
#include "lexer.h"
#include "parser.h"
#include "modules.h"
#include "prelude.h"
#include <time.h>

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

/**
 * @brief Print one line of stage timing; does nothing while the switch is off.
 *
 * @param name  Stage name.
 * @param t0    CPU seconds when the stage started.
 */
static void phase(const char *name, double t0) { if (timeOn()) fprintf(stderr, "[time] %-9s %.3f s\n", name, nowSec() - t0); }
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
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t n = fwrite(data, 1, len, f);
    fclose(f);
    return n == len;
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
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t n = dot ? (size_t)(dot - base) : strlen(base);
    return arenaStrndup(a, base, n);
}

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

/**
 * @brief Read a whole file into memory.
 *
 * @param path Path of the file to read.
 * @param len  Receives the byte count.
 * @return     A `malloc`-owned buffer, or NULL when the file cannot be read.
 */
static unsigned char *ctReadAll(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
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
static long ctRssKb(pid_t pid) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    FILE *f = fopen(path, "r");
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
 *                child was killed by a signal (the CPU budget does this); -3 when this process
 *                killed it for exceeding the memory budget.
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
    long memKb = mb * 1024;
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
        if (!overMemory) {
            long kb = ctRssKb(pid);
            if (kb > memKb) {
                overMemory = true;
                kill(pid, SIGKILL);
            }
        }
        nanosleep(&tick, NULL);
    }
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


/* A build-time value larger than this goes to a side file and is linked in, instead of being
 * written as a C initializer: a big initializer costs the C compiler real time and makes the
 * generated C enormous, while a side file costs the linker one entry. */
#define EXTC_CT_SIDE_FILE_MIN (256u * 1024u)
/* The largest value one site may produce, and the largest total one build may produce: a
 * table bigger than this is a data set, and the C compiler and linker are the bottleneck
 * long before this compiler is. */
#define EXTC_CT_MAX_RESULT (64u * 1024u * 1024u)

#if defined(__x86_64__)
#  define EXTC_CT_ARCH "x86_64"
#elif defined(__aarch64__)
#  define EXTC_CT_ARCH "aarch64"
#elif defined(__i386__)
#  define EXTC_CT_ARCH "i386"
#else
#  define EXTC_CT_ARCH "unknown-arch"
#endif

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
        snprintf(id, sizeof id, "%s/%u/%s", EXTC_CT_ARCH,
                 (unsigned)(sizeof(void *) * 8), EXTC_CT_LIBC);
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
    for (size_t i = 1; i <= n; i++) {
        if (buf[i] != '/' && buf[i] != '\0') continue;
        char c = buf[i];
        buf[i] = '\0';
        if (mkdir(buf, 0777) != 0 && errno != EEXIST) {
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
    struct timespec ts[2];
    ts[0].tv_sec = 0;
    ts[0].tv_nsec = UTIME_NOW;
    ts[1].tv_sec = 0;
    ts[1].tv_nsec = UTIME_NOW;
    (void)utimensat(AT_FDCWD, path, ts, 0);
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
        v[n].used = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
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
    FILE *f = fopen(depPath, "rb");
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
    if (depPath[0] == '/') {
        size_t n = strlen(depPath) + 1;
        char  *copy = (char *)malloc(n);
        if (copy) memcpy(copy, depPath, n);
        return copy;
    }
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd)) return NULL;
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
    FILE *f = fopen(manifestPath, "r");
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
    const char *base = strrchr(path, '/');
    ctCachePrune(dir, base ? base + 1 : path);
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
static bool ctValuesValid(const unsigned char *v, size_t vn, int want, const char **why) {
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
        if (n > EXTC_CT_MAX_RESULT) {
            if (why) *why = "too-big";
            ok = false;
            break;
        }
        if (off + n > vn || (int)id >= want || seen[id]) {
            ok = false;
            break;
        }
        seen[id] = true;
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
    const unsigned char *b;          /**< The bytes, owned by the plan. */
    size_t               n;          /**< Byte count. */
    const char          *objName;    /**< The linker-visible symbol. */
    const char          *blobPath;   /**< The file the assembler includes. */
    const char          *incbin;     /**< How the assembly names it (relative in a bundle). */
} CtSidecar;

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
    if (dir[0] == '/') return dir;
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd)) return dir;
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
        int at = -1;
        for (size_t k = 0; k < done.len; k++) {
            const CtSidecar *c = (const CtSidecar *)vecAt(&done, k);
            if (c->constType == s->siteType && c->n == n && memcmp(c->b, b, n) == 0) {
                at = (int)k;
                break;
            }
        }
        if (at < 0) {
            at = (int)done.len;
            CtSidecar sc;
            sc.constType = s->siteType;
            sc.b = b;
            sc.n = n;
            sc.objName = arenaPrintf(arena, "__extc_ct_%.8s_%d", keyHex, at);
            sc.blobPath = arenaPrintf(arena, "%s/%s.ct%d.bin", absDir, base, at);
            /* The assembler resolves `.incbin` against its own working directory, which for
             * a bundle is the directory the build runs in. */
            sc.incbin = relIncbin ? arenaPrintf(arena, "%s.ct%d.bin", base, at) : sc.blobPath;
            *(CtSidecar *)vecPush(&done) = sc;
            if (!writeFile(sc.blobPath, (const char *)b, n)) {
                ctxError(ctx, 1, 1, NULL, "The build-time evaluation could not write %s.",
                         sc.blobPath);
                return false;
            }
        }
        planCtSetExternal(id, ((const CtSidecar *)vecAt(&done, (size_t)at))->objName);
    }
    if (done.len == 0) return true;
    const char *sp = arenaPrintf(arena, "%s/%s.ct.s", dir, base);
    Buf         t;
    bufInit(&t, arena);
    for (size_t k = 0; k < done.len; k++) {
        const CtSidecar *c = (const CtSidecar *)vecAt(&done, k);
        bufPrintf(&t,
                  "\t.section .rodata\n\t.balign 16\n\t.globl %s\n%s:\n\t.incbin \"%s\"\n"
                  "\t.size %s, %lu\n",
                  c->objName, c->objName, c->incbin, c->objName, (unsigned long)c->n);
    }
    if (!writeFile(sp, t.data, t.len)) {
        ctxError(ctx, 1, 1, NULL, "The build-time evaluation could not write %s.", sp);
        return false;
    }
    *(char **)vecPush(linkExtra) = (char *)sp;
    return true;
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
 * @return       true when every file was written.
 */
static bool writeBundle(Ctx *ctx, Arena *arena, const char *dir, Buf *c, Vec *ctLink,
                        Vec *extra) {
    if (!mkdirParents(dir)) {
        ctxError(ctx, 1, 1, NULL, "The bundle directory `%s` cannot be created.", dir);
        return false;
    }
    const char *progPath = arenaPrintf(arena, "%s/prog.c", dir);
    if (!writeFile(progPath, bufCstr(c), c->len)) {
        ctxError(ctx, 1, 1, NULL, "The bundle file `%s` cannot be written.", progPath);
        return false;
    }
    Buf mk;
    bufInit(&mk, arena);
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
        bufPrintf(&mk, " %s", *(const char **)vecAt(extra, k));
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
    const char *mkPath = arenaPrintf(arena, "%s/Makefile", dir);
    if (!writeFile(mkPath, bufCstr(&mk), mk.len)) {
        ctxError(ctx, 1, 1, NULL, "The bundle file `%s` cannot be written.", mkPath);
        return false;
    }
    fprintf(stderr, "extc: wrote %s and %s (%zu side file(s)); build it with make\n",
            progPath, mkPath, vecLen(ctLink));
    return true;
}

/**
 * @brief Find an `extern!` function the build-time code can reach.
 *
 * An external function can touch anything -- a file, the clock, another process -- and the
 * compiler cannot record what it touched, so a value computed through one is never cached.
 *
 * @param m      The module whose `@comptime` functions are searched.
 * @param arena  Allocator for the search stacks.
 * @return       The name of the first external function found, or NULL when the build-time
 *               code stays inside extC.
 */
static const char *ctExternCallee(Module *m, Arena *arena) {
    Vec seen, stack;
    vecInit(&seen, arena, sizeof(FuncDef *));
    vecInit(&stack, arena, sizeof(FuncDef *));
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (f->isComptime) *(FuncDef **)vecPush(&stack) = f;
    }
    const char *hit = NULL;
    while (stack.len > 0 && !hit) {
        FuncDef *f = *(FuncDef **)vecAt(&stack, stack.len - 1);
        stack.len--;
        bool dup = false;
        for (size_t i = 0; i < seen.len; i++)
            if (*(FuncDef **)vecAt(&seen, i) == f) {
                dup = true;
                break;
            }
        if (dup) continue;
        *(FuncDef **)vecPush(&seen) = f;
        for (size_t i = 0; i < f->callees.len && !hit; i++) {
            FuncDef *g = *(FuncDef **)vecAt(&f->callees, i);
            /* The library's own extern calls are the instrumented boundary: the runtime layer
             * records every file it opens, so those stay cacheable. An extern call written in
             * the file being compiled is a C function the compiler never sees, and it counts. */
            if (g->isExtern && !planIsStdlib(g)) hit = g->name;
            else *(FuncDef **)vecPush(&stack) = g;
        }
    }
    return hit;
}

/**
 * @brief Produce the value of every recorded comptime site.
 *
 * The plan holds the sites the checker recorded. This pass emits the same program again with
 * the entry body replaced by the runner (Ctx.ctRunner), compiles that second unit with the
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
 * @param linkExtra    Receives the path of an assembly file the product must link.
 * @param relIncbin    true when the assembly file must name its blobs relatively (bundle).
 * @return             true when every site has a value; false after reporting why not.
 */
static bool runComptimePass(Ctx *ctx, Arena *arena, TypeTable *tt, Module *m,
                            Vec *ccExtra, Vec *modExtra, bool useCache, const char *allow,
                            const char *sidecarDir, const char *sidecarBase,
                            Vec *linkExtra, bool relIncbin) {
    int want = planCtCount();
    if (want == 0) return true;
    /* A permitted nondeterministic call (the clock, the environment) makes the result
     * depend on something the key cannot name, so a cached value would be handed back
     * under a matching key for a different answer. Permitting the call turns caching off. */
    if (allow && *allow) useCache = false;
    /* An `extern!` call is the other thing the key cannot name: the external function may read
     * a file or a clock through code the compiler never sees. It is allowed, but never cached. */
    const char *impure = ctExternCallee(m, arena);
    if (impure) {
        useCache = false;
        fprintf(stderr, "extc: comptime code calls %s; result is not cached\n", impure);
    }

    Buf runner;
    bufInit(&runner, arena);
    /* The evaluator is a program, so it needs an entry point; a library unit that only uses
     * comptime has none. Add one for the length of this generation and take it back out
     * afterwards, so the product never sees a main the source did not write. */
    FuncDef *synthMain = astModuleAddRunnerMain(m, arena);
    ctx->ctRunner = true;
    bool emitted = generateC(ctx, arena, tt, m, false, &runner);
    ctx->ctRunner = false;
    if (synthMain) m->funcs.len--;
    if (!emitted) return false;

    char          keyHex[65];
    unsigned char digest[32];
    Sha256        sh;
    sha256Init(&sh);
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
    if (!getcwd(cwd, sizeof cwd)) {
        useCache = false;
    } else {
        sha256Update(&sh, cwd, strlen(cwd));
        sha256Update(&sh, "\0", 1);
    }
    sha256Update(&sh, "\0", 1);
    /* The runner is compiled with the command line's and the modules' own C flags, so a flag
     * that changes arithmetic changes the bytes and belongs in the key. */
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
        if (vals && !ctValuesValid(vals, vn, want, NULL)) {
            free(vals);
            vals = NULL;
            vn = 0;
        }
    }
    bool        fromCache = vals != NULL;
    /* A hit is a use even though it writes nothing: this is what keeps a hot entry from
     * being evicted by a cold one written later. */
    if (fromCache) ctCacheTouch(cachePath);
    char        tmpl[32];
    const char *cPath = NULL;
    const char *exePath = NULL;
    const char *valPath = NULL;
    const char *manifestPath = NULL;

    if (!fromCache) {
        snprintf(tmpl, sizeof tmpl, "/tmp/extc-comptime-XXXXXX");
        if (!mkdtemp(tmpl)) {
            ctxError(ctx, 1, 1, NULL, "The build-time evaluation needs a temporary directory.");
            return false;
        }
        cPath   = arenaPrintf(arena, "%s/ct.c", tmpl);
        exePath = arenaPrintf(arena, "%s/ct", tmpl);
        valPath = arenaPrintf(arena, "%s/values.bin", tmpl);
        manifestPath = arenaPrintf(arena, "%s/manifest.txt", tmpl);

        ok = writeFile(cPath, runner.data, runner.len);
        if (!ok)
            ctxError(ctx, 1, 1, NULL,
                     "The build-time evaluation needs a writable temporary directory.");
        if (ok) {
            const char *cc = getenv("CC");
            if (!cc || !*cc) cc = "cc";
            Vec av;
            vecInit(&av, arena, sizeof(char *));
            *(char **)vecPush(&av) = (char *)cc;
            *(char **)vecPush(&av) = (char *)"-std=c11";
            *(char **)vecPush(&av) = (char *)"-O2";
            *(char **)vecPush(&av) = (char *)"-fwrapv";
            *(char **)vecPush(&av) = (char *)"-w";
            *(char **)vecPush(&av) = (char *)"-pthread";
            *(char **)vecPush(&av) = (char *)"-o";
            *(char **)vecPush(&av) = (char *)exePath;
            *(char **)vecPush(&av) = (char *)cPath;
            for (size_t k = 0; k < ccExtra->len; k++)
                *(char **)vecPush(&av) = *(char **)vecAt(ccExtra, k);
            for (size_t k = 0; k < modExtra->len; k++)
                *(char **)vecPush(&av) = *(char **)vecAt(modExtra, k);
            *(char **)vecPush(&av) = NULL;
            if (runCmd((char **)av.data) != 0) {
                fprintf(stderr, "extc: the build-time evaluation program does not compile -- "
                                "this is an extc bug, not a mistake in your program\n");
                ok = false;
            }
        }

        if (ok) {
            char *rav[2];
            rav[0] = (char *)exePath;
            rav[1] = NULL;
            int st = ctRunChild((char *const *)rav, valPath, manifestPath, tmpl, allow);
            if (st == -3) {
                const char *ms = getenv("EXTC_COMPTIME_MEM");
                fprintf(stderr, "extc: the build-time evaluation was killed: it used more than %s "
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
            if (!ctValuesValid(vals, vn, want, &vwhy)) {
                if (vwhy && strcmp(vwhy, "too-big") == 0)
                    ctxError(ctx, 1, 1, NULL,
                             "One build-time value is larger than %u MiB, the limit for a "
                             "single value.",
                             (unsigned)(EXTC_CT_MAX_RESULT >> 20));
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
                ctDepsFree(&deps);
            } else if (useCache && wrote) {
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
            if (off + n > vn) break;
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

    if (ok && sidecarDir) {
        ok = ctWriteDepsFile(arena, sidecarDir, sidecarBase, &deps);
        if (ok) ok = ctEmitSidecars(ctx, arena, sidecarDir, sidecarBase, keyHex, linkExtra,
                                    relIncbin);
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

/**
 * @brief Ask pkg-config for one package's flags and append the tokens to a cc argument list.
 *
 * @param a     arena for the split tokens.
 * @param args  the argument list the flags are appended to.
 * @param name  the pkg-config package name.
 * @return      false after reporting the failure; both callers treat it as fatal, because
 *              linking without the flags surfaces much later as a wall of undefined
 *              references that points at the wrong thing.
 */
static bool appendPkgConfig(Arena *a, Vec *args, const char *name) {
    char *argv[] = { (char *)"pkg-config", (char *)"--cflags", (char *)"--libs",
                     (char *)name, NULL };
    Buf out;
    bufInit(&out, a);
    int rc = runCapture(argv, &out);
    if (rc != 0) {
        fprintf(stderr, "extc: `pkg-config --cflags --libs %s` failed (exit %d)\n", name, rc);
        return false;
    }
    char *text = bufCstr(&out);
    for (char *tok = strtok(text, " \t\r\n"); tok; tok = strtok(NULL, " \t\r\n"))
        *(char **)vecPush(args) = tok;
    return true;
}

/**
 * @brief Read each loaded module's own link requirements (`<module>.link`).
 *
 * A module that wraps a C library knows which library it needs, and a program using it
 * should not have to repeat that on the command line. The requirements live in
 * `<module>.link` next to `<module>.extc`, and are read **only** for modules the program
 * loaded (directly or through a transitive `use`): nothing is linked by mistake, and
 * nothing is downloaded -- a library that is not installed is reported by the C compiler
 * itself at link time.
 *
 * Syntax (one directive per line; blank lines and `#` comments are ignored):
 *   lib <name>        append `-l<name>`; `lib :libsqlite3.so.0` may spell a soname
 *   pkgconfig <name>  append the tokens of `pkg-config --cflags --libs <name>`
 *   ccflag <flag>     append one raw flag (an escape hatch; the package author owns it)
 * An unknown directive is an error: a requirement silently ignored is exactly the failure
 * this function exists to prevent.
 *
 * @param a         Arena holding paths, tokens, and file contents.
 * @param ctxs      Each loaded module's Ctx, the vector `loadModules` filled in.
 * @param args      cc argument list; flags are appended to its end.
 * @param libNames  Receives `lib` names, for the artifact's `extc-libs:` line.
 * @param pkgNames  Receives `pkgconfig` names, for the artifact's `extc-pkg-config:` line.
 * @return          `true` on success; on error (bad directive, empty argument, pkg-config
 *                  failure) the problem has been reported and `false` is returned.
 */
static bool loadModuleLinks(Arena *a, Vec *ctxs, Vec *args, Vec *libNames, Vec *pkgNames) {
    for (size_t i = 0; i < vecLen(ctxs); i++) {
        Ctx *mc = *(Ctx **)vecAt(ctxs, i);
        if (!mc || !mc->path) continue;
        size_t len = strlen(mc->path);
        if (len > 5 && strcmp(mc->path + len - 5, ".extc") == 0) len -= 5;
        const char *linkPath = arenaPrintf(a, "%.*s.link", (int)len, mc->path);
        if (access(linkPath, R_OK) != 0) continue;      /* no requirements: the common case */

        size_t n = 0;
        char *text = readWholeFile(a, linkPath, &n);
        if (!text) {
            fprintf(stderr, "extc: cannot read `%s`\n", linkPath);
            return false;
        }
        int lineNo = 0;
        char *p = text;
        while (*p) {
            char *line = p;
            while (*p && *p != '\n') p++;
            if (*p == '\n') *p++ = 0;
            lineNo++;
            while (*line == ' ' || *line == '\t') line++;
            char *end = line + strlen(line);
            while (end > line && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = 0;
            if (*line == 0 || *line == '#') continue;
            /* Split the directive from its argument; the argument keeps its inner spaces
             * (a `ccflag` may need them), so only the first run of blanks is cut. */
            char *arg = line;
            while (*arg && *arg != ' ' && *arg != '\t') arg++;
            if (*arg) *arg++ = 0;
            while (*arg == ' ' || *arg == '\t') arg++;
            if (strcmp(line, "lib") == 0) {
                if (!*arg) {
                    fprintf(stderr, "extc: %s:%d: `lib` needs a name\n", linkPath, lineNo);
                    return false;
                }
                for (const char *c = arg; *c; c++) {
                    if (isalnum((unsigned char)*c) || *c == '_' || *c == '.' || *c == '+'
                        || *c == '-' || *c == ':') continue;
                    fprintf(stderr, "extc: %s:%d: bad library name `%s`"
                                    " (letters, digits, `_ . + - :` only)\n",
                            linkPath, lineNo, arg);
                    return false;
                }
                *(char **)vecPush(args) = arenaPrintf(a, "-l%s", arg);
                *(const char **)vecPush(libNames) = arg;
            } else if (strcmp(line, "pkgconfig") == 0) {
                if (!*arg) {
                    fprintf(stderr, "extc: %s:%d: `pkgconfig` needs a package name\n",
                            linkPath, lineNo);
                    return false;
                }
                if (!appendPkgConfig(a, args, arg)) return false;
                *(const char **)vecPush(pkgNames) = arg;
            } else if (strcmp(line, "ccflag") == 0) {
                if (!*arg) {
                    fprintf(stderr, "extc: %s:%d: `ccflag` needs a flag\n", linkPath, lineNo);
                    return false;
                }
                *(char **)vecPush(args) = arg;
            } else {
                fprintf(stderr, "extc: %s:%d: unknown directive `%s`"
                                " (expected `lib`, `pkgconfig` or `ccflag`)\n",
                        linkPath, lineNo, line);
                return false;
            }
        }
    }
    return true;
}

/**
 * @brief Print the declarations of one file as a JSON object (`--symbols-json`).
 *
 * The editor's outline and its "jump to declaration" both need the file's own declaration
 * table; both are cheap to derive from the module the checker already built, so no second
 * parser exists on the tool side. Only declarations that came from `ctx`'s file are printed
 * (the module also holds the prelude and every imported module), and the order is source
 * order, which is what an outline shows.
 *
 * @param out  Stream to write to.
 * @param m    Module that holds every declaration of the program.
 * @param ctx  Context of the file the user named; its `path` is the file being described.
 */
static void emitSymbolsJson(FILE *out, Module *m, Ctx *ctx) {
    bool first = true;
    fputs("{\"symbols\":[", out);
    for (size_t i = 0; i < vecLen(&m->funcs); i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f || f->ctx != ctx || funcIsMethod(f)) continue;
        fprintf(out, "%s{\"kind\":\"fn\",\"name\":\"%s\",\"line\":%d,\"params\":%zu}",
                first ? "" : ",", f->name, f->line, f->params.len);
        first = false;
    }
    for (size_t i = 0; i < vecLen(&m->structs); i++) {
        StructDef *sd = *(StructDef **)vecAt(&m->structs, i);
        if (!sd || sd->ctx != ctx) continue;
        fprintf(out, "%s{\"kind\":\"struct\",\"name\":\"%s\",\"line\":%d,\"fields\":%zu}",
                first ? "" : ",", sd->name, sd->line, sd->fields.len);
        first = false;
        for (size_t k = 0; k < vecLen(&sd->methods); k++) {
            FuncDef *md = *(FuncDef **)vecAt(&sd->methods, k);
            if (!md || md->ctx != ctx) continue;
            fprintf(out, "%s{\"kind\":\"method\",\"name\":\"%s\",\"line\":%d,\"container\":\"%s\"}",
                    first ? "" : ",", md->name, md->line, sd->name);
            first = false;
        }
    }
    for (size_t i = 0; i < vecLen(&m->types); i++) {
        TypeDef *td = *(TypeDef **)vecAt(&m->types, i);
        if (!td || td->ctx != ctx) continue;
        fprintf(out, "%s{\"kind\":\"type\",\"name\":\"%s\",\"line\":%d,\"variants\":%zu}",
                first ? "" : ",", td->srcName ? td->srcName : td->name, td->line, td->variants.len);
        first = false;
    }
    for (size_t i = 0; i < vecLen(&m->globals); i++) {
        GlobalDef *gd = *(GlobalDef **)vecAt(&m->globals, i);
        if (!gd || gd->ctx != ctx) continue;
        fprintf(out, "%s{\"kind\":\"global\",\"name\":\"%s\",\"line\":%d}", first ? "" : ",",
                gd->name, gd->line);
        first = false;
    }
    for (size_t i = 0; i < vecLen(&m->traits); i++) {
        TraitDef *tr = *(TraitDef **)vecAt(&m->traits, i);
        if (!tr || tr->modName) continue;
        fprintf(out, "%s{\"kind\":\"trait\",\"name\":\"%s\",\"line\":%d,\"methods\":%zu}",
                first ? "" : ",", tr->name, tr->line, tr->methods.len);
        first = false;
    }
    fputs("]}\n", out);
}

/**
 * @brief Print a summary of the command line to stderr.
 *
 * This text lists every accepted switch and every debug environment variable, because it
 * is the compiler driver's only documentation. It goes to stderr so that stdout stays
 * reserved for the generated C -- which is exactly what `extc foo.extc` prints.
 *
 * @param argv0  The name the compiler was invoked under, echoed as the program name.
 */
static void usage(const char *argv0) {
    fprintf(stderr,
        "extC compiler " EXTC_VERSION "\n"
        "\n"
        "usage: %s [options] <file.extc>\n"
        "       %s run [<file.extc> | <dir>] [-- <program arguments>]\n"
        "       %s build [<file.extc> | <dir>] [options]\n"
        "\n"
        "`run` and `build` are the `--run` and `--build` modes without the flags: with no\n"
        "file they take the entry of the project in the current directory. The entry is the\n"
        "first of src/main.extc, main.extc that exists, else the path named by\n"
        "`[build] entry` in packages.toml. Everything after `--` goes to the\n"
        "program, so `extc run -- -m demo x` runs the `@module` entry `demo`.\n"
        "\n"
        "options:\n"
        "  --version, -V    print the compiler version, target and how it finds the library\n"
        "  -o <file>        write the generated C to this file (default: stdout)\n"
        "  --run            write generated C to build/<name>.c, compile it, run it\n"
        "                   (`extc run` is the same mode; it also discovers the entry file\n"
        "                   and passes arguments after `--` to the program)\n"
        "                   (uses $CC, default `cc`; creates ./build/ in the CWD)\n"
        "  --build          same, but stop before running: the binary is `-o <file>` if\n"
        "                   given, otherwise build/<name> (this is what a package's build\n"
        "                   step wants: link flags from <module>.link, no execution)\n"
        "                   (`extc build` is the same mode, with entry discovery)\n"
        "  --bundle <dir>   write the generated C to <dir>/prog.c plus a Makefile, then\n"
        "                   stop; build-time values too large for an initializer become\n"
        "                   side files next to it, so the directory moves and needs only\n"
        "                   a C compiler to build (`make` in the directory works)\n"
        "  --check-c        syntax-check the generated C with `$CC -fsyntax-only`\n"
        "  --comptime-cache=off|clear|DIR\n"
        "                   off: evaluate every build-time call again instead of reusing\n"
        "                   the value the last build stored; clear: delete the cache and\n"
        "                   exit; DIR: keep the cache under this directory\n"
        "  --no-comptime-cache  same as --comptime-cache=off\n"
        "  --comptime-allow=WHAT\n"
        "                   let build-time code read WHAT (`time`, `env`); the result is\n"
        "                   then not cached, because the cache key cannot name it\n"
        "  -w               suppress warnings\n"
        "  -Wno-narrow-arith  do not warn when narrow i8/i16 arithmetic is widened\n"
        "  -I <dir>         add a module search directory (for `use a::b`)\n"
        "  -l <name>        link with `-l<name>` (repeatable; e.g. `-l z`)\n"
        "  -L <dir>         add a library search directory (repeatable)\n"
        "  --ccflag <flag>  append one raw flag to the C compiler command (repeatable);\n"
        "                   e.g. `--ccflag -l:libsqlite3.so.0` or `--ccflag -I/x`\n"
        "  --pkg-config <name>  add `pkg-config --cflags --libs <name>` (repeatable)\n"
        "  -O0 .. -O3       optimisation level for the generated C (default: -O2)\n"
        "  -march=native    allow host-specific instructions (faster, less portable)\n"
        "  --dump-tokens    lex only; print the token table\n"
        "  --dump-effects   print each function's effect summary (Addr/Cont, arena rule)\n"
        "  -fallow-c        allow `inline_c { }` outside the standard library (for fixtures)\n"
        "  --rc-group=N     emit the group-certificate prototype (N=0 baseline, 1 metadata,\n"
        "                   2 skipping, 3 container, 4 container plus a per-group round number)\n"
        "  --dump-c-bodies  print every C body and file-level C block, for the inline C gate\n"
        "  --no-line-map    do not emit `#line` directives (default: emit them)\n"
        "  --no-fuse        keep adjacent element loops separate\n"
        /* Editor integration: these four exist for `tools/extc-lsp.py` and for build
         * systems that want a check without a translation. They never change what the
         * compiler accepts, only what it prints and how far it goes. */
        "  --diagnostics-json  print diagnostics as one JSON object per line (for editors)\n"
        "  --symbols-json   print this file's declarations as JSON; does not generate C\n"
        "  --check-only     stop after type checking; does not generate C, except that a\n"
        "                   unit starting a task also runs the code-generation task gates\n"
        "  --source-stdin   read the source from stdin, keeping the named path as its identity\n"
        "\n",
        /* The two switches named below change the output, so this text cannot claim that
         * they are all diagnostics only: `EXTC_SELFCHECK` can turn a good build red, and
         * `EXTC_NO_LEVELPASS` changes the generated program. Claiming something the code
         * contradicts is worse than claiming nothing, so both exceptions are named here. */
        argv0, argv0, argv0);
    /* Split here, not for style: one concatenated literal over 4095 bytes is longer than
     * ISO C99 requires a compiler to support, and gcc says so with -Woverlength-strings.
     * The second half has no `%s`, so it is a plain one-argument fprintf. */
    fprintf(stderr,
        "debug switches -- diagnostics only, **except the marked below**:\n"
        "  EXTC_DBG_ARENA=1     check the arena level the checker computed vs codegen\n"
        "  EXTC_DBG_QN=1        trace how a qualified name (a::b::c) is parsed/resolved\n"
        "  EXTC_DBG_M=1         print the per-module renamed-declaration counts\n"
        "  EXTC_DBG_IMPL=1      print each `impl` block and the type it attaches to\n"
        "  EXTC_DBG_HOME=1      print each function's home/zone flags and its arena sites\n"
        "  EXTC_DBG_OWNER=1     report each result slot first reached from another body\n"
        "  EXTC_DBG_RCCOST=1    print each region's rc site census (reference stores / allocations /\n"
        "                       max root-table slots, split by \"inside a loop\")\n"
        "  EXTC_DBG_IDLEMEM=1   print the units the idle proof clears on references alone whose\n"
        "                       garbage is a frame-level array a loop replaces (criterion (d) keeps\n"
        "                       the runtime: the block survives the round)\n"
        "  EXTC_DUMP_EFFECTS=1  print each function's effect summary\n"
        "  EXTC_NO_LEVELPASS=1  skip the arena level pass -- **CHANGES THE OUTPUT**: it moves arena\n"
        "                       placement in 2 of the 414 golden programs\n"
        "  EXTC_SELFCHECK=1     run the checker's self-check -- **CAN FAIL THE BUILD** (exit 1)\n"
        "  EXTC_RECLAIM=0       turn reclamation off; it is **on by default** -- **CHANGES THE OUTPUT**.\n"
        "                       A program with a governed allocation point (`new T` / `alloc<T>(n)` /\n"
        "                       `@overwrite`) gets the slab allocator / holder-count / region-sweep\n"
        "                       block; `=1` **allows** it (side-by-side runs) but does not force it: a\n"
        "                       unit proved to have no reclaim work emits no reclamation runtime at all\n"
        "  EXTC_RC_SHARDS=N     reclamation's shard count, the pause knob -- **CHANGES THE OUTPUT**.\n"
        "                       Default 1 = one runtime region per logical one; N > 1 splits each\n"
        "                       logical region into N runtime regions that sweep one at a time\n"
        "\n");

    /* The build-time switches are their own table: one fprintf kept out of the table above, so
     * that neither literal has to cross the 4095-character floor every C compiler must support. */
    fprintf(stderr,
        "  EXTC_COMPTIME_TIMEOUT=S  build-time evaluation budget: CPU seconds, default 10. Raising it\n"
        "                       only matters for an honest `@comptime` that does real work\n"
        "  EXTC_COMPTIME_MEM=M  build-time evaluation budget: resident memory in MiB, default 1024.\n"
        "                       The runtime reserves address space up front and touches it page by page,\n"
        "                       so the limit is on memory it actually touches\n"
        "  EXTC_COMPTIME_CACHE_DIR=DIR  where build-time values are cached; default\n"
        "                       .extc-cache/comptime under the working directory\n"
        "  EXTC_COMPTIME_CACHE_MAX=M  total cache budget in MiB, default 256; 0 keeps every\n"
        "                       entry. Going over it drops the least recently used entries\n"
        "                       (a cache hit counts as a use)\n"
        "  EXTC_COMPTIME_OUT=F  internal: where the build-time evaluator writes its values. The compiler\n"
        "                       sets it for the child process; do not set it yourself\n"
        "  EXTC_COMPTIME_ALLOW=W  internal: the --comptime-allow list, exported to the evaluator so\n"
        "                       the runtime guards answer without the compiler parsing options again\n"
        "  EXTC_COMPTIME_BUILD_DIR=D  internal: the one directory a build-time evaluation may write\n"
        "                       under; the runtime guards enforce it\n"
        "  EXTC_COMPTIME_MANIFEST=F   internal: where a build-time evaluation records the files it\n"
        "                       read, so the result can be tied to them\n"
        "  EXTC_ARENA_FILL=NN   diagnostic only: fill every **non-zeroed** arena allocation with the\n"
        "                       byte NN (0-255), so \"read of never-written arena memory\" becomes\n"
        "                       deterministic instead of load-dependent -- the arena's own\n"
        "                       `MALLOC_PERTURB_`. Unset (default) writes nothing: byte-identical output\n"
        "  EXTC_RUN_DIR=DIR     `--run`/`--build` write `<DIR>/<name>.c` and `<DIR>/<name>` instead of\n"
        "                       `build/<name>.c` and `build/<name>`. **Does not change the program's\n"
        "                       output** -- it only picks where the artifacts land, so two runs that\n"
        "                       share a source basename (`a/generic.extc` and `b/generic.extc`) do not\n"
        "                       overwrite each other. Default `build`, the path every caller gets\n"

        "\n"
        "  -h, --help       show this help\n");
    /* These further diagnostic switches are printed **separately** from the big table
     * above: one independent fprintf keeps them out of that table's layout. */
    fprintf(stderr,
        "  EXTC_RC_NOCOUNT=0    force holder counting on: the budget regime is chosen per unit by\n"
        "                       the compile-time RcPlan (no-count / count / event), so counting is\n"
        "                       off by default; \x60=0\x60 bypasses the plan and counts holders\n"
        "                       everywhere -- **CHANGES THE OUTPUT**.\n"
        "  EXTC_RC_DBG_LEVEL=1  diagnostic only: print, for every reference store site, whether the\n"
        "                       value and its host object sit in the same arena level.\n"
        "  EXTC_RC_LOCALSTORE=0 kill switch: turn OFF the local/parameter slot store entry\n"
        "                       `extc_rc_storeRefLocal` (write-only: it skips the two `ownSlab`\n"
        "                       probes the generic entry performs and discards, because the host\n"
        "                       is a slot, not an object). **On by default**; no-count regime\n"
        "                       only; `=0` restores the pre-flip output byte for byte.\n"
        "  EXTC_TASK_ROOTS=0   kill switch: turn OFF task-root registration -- the emitter registers\n"
        "                       the task id slots it proves alive for the whole task with the runtime's\n"
        "                       task table (`extc_task_rootPush`/`extc_task_rootPop`), so\n"
        "                       `extc_task_collect` can tell a live task-owned place from a dead one.\n"
        "                       **On by default**; `=0` emits no registration line and restores the\n"
        "                       pre-P0-6 product byte for byte.\n"
        "  EXTC_RC_TIME=1       diagnostic only: the generated program counts how often each\n"
        "                       reclamation component is called and prints the tally to stderr.\n"
        "  EXTC_RC_SWEEPFREE=1  diagnostic only: event regime -- turn holder counting on and stop\n"
        "                       sweeping entirely (reclaim only when a holder count hits zero).\n"
        "  EXTC_DBG_ACYCLIC=1   diagnostic only: at compile time print one line per used function,\n"
        "                       `[acyclic] <name> fn=<0|1> reason=<...>`, plus a summary.\n"
        "  EXTC_DBG_RCIDLE=1    diagnostic only: at compile time print one line per used function,\n"
        "                       `[rcidle] <name> idle=<0|1> reason=<...>` -- the `(a)(b)(c)` proof\n"
        "                       that its region has no reclaim work to do.\n"
        "  EXTC_RC_PAUSE=1      diagnostic only: the generated program times every real sweep (one\n"
        "                       clock read before and after) and prints max/total/collects at exit.\n"
        "                       Uses a monotonic clock when the platform exposes one, else ISO C\n"
        "                       clock() (CPU time). See prototype/reclaim/sim.c for the method.\n");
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
 * @return       false when the prelude failed to compile or does not satisfy the view
 *               contract, in which case the driver stops.
 */
static bool loadPrelude(Arena *arena, TypeTable *tt, Module *m) {
    size_t len = 0;
    const char *src = preludeSource(&len);

    /* The prelude's `Ctx` lives in the arena, not on this frame: bodies of prelude functions
     * are checked **after** this function returns (the deferred pass), and they read the
     * `Ctx` they were parsed with. A stack object would leave those reads pointing at a dead
     * frame -- a use-after-scope that only a sanitized build reports. */
    Ctx *ctx = arenaAlloc(arena, sizeof(Ctx));
    ctxInit(ctx, arena, PRELUDE_PATH, src, len);

    Module pm;
    memset(&pm, 0, sizeof pm);
    moduleInit(&pm, arena);

    Vec toks;
    vecInit(&toks, arena, sizeof(Token));
    lexAll(ctx, &toks);
    if (!ctx->hasError) parseModule(ctx, arena, &toks, &pm);
    if (!ctx->hasError) {
        ttRegister(tt, &pm);        /* the same table the user file will use */
        g_explainRoot = false;      /* a report about the prelude is noise */
        setenv("EXTC_EXPLAIN_ROOT", "0", 1);
        checkModule(ctx, arena, tt, &pm);
    }

    if (ctx->hasError) {
        Buf diag;
        bufInit(&diag, arena);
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

/* ---------------------------------------------------------------- project discovery */

/**
 * @brief Does this path name an existing regular file?
 *
 * @param p  Path to test.
 * @return   True when `p` can be opened as a regular file.
 */
static bool pathIsFile(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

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

/**
 * @brief Read the entry file a project manifest names, if it names one.
 *
 * Only one shape is understood, deliberately: a `[build]` table with a single
 * `entry = "<path>"` key. A project that wants more than this is asking for a build
 * description, not a build convention, and `tools/extpkg.py` is where that lives. The
 * path is taken relative to the manifest's directory.
 *
 * @param a    Arena the returned string is allocated from.
 * @param dir  Directory holding `packages.toml`.
 * @return     The entry path, or NULL when there is no manifest or no `entry` key.
 */
static const char *manifestEntry(Arena *a, const char *dir) {
    const char *manPath = arenaPrintf(a, "%s/packages.toml", dir);
    FILE *f = fopen(manPath, "rb");
    if (!f) return NULL;
    bool inBuild = false;
    const char *found = NULL;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '[') {
            /* Section header: leave the table when the `[build]` table ends. */
            inBuild = strncmp(s, "[build]", 7) == 0;
            continue;
        }
        if (!inBuild) continue;
        if (strncmp(s, "entry", 5) != 0) continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        char quote = *v;
        if (quote != '"' && quote != '\'') continue;
        v++;
        char *end = strchr(v, quote);
        if (!end) continue;
        *end = 0;
        found = arenaPrintf(a, "%s/%s", dir, v);
        break;
    }
    fclose(f);
    return found;
}

/**
 * @brief Name the `.extc` files directly inside a directory, at most `cap` of them.
 *
 * Only the top level: `src/main.extc` is already a rule, and descending would make
 * "which file?" depend on a tree walk nobody can predict. Used for two things: when a
 * directory has exactly one source file it *is* the program (`extc run` in a fresh
 * directory then does what the user means), and when there are several the error can
 * list them instead of only saying that nothing was found.
 *
 * @param a    Arena that owns the returned strings (and the vector).
 * @param dir  Directory to scan.
 * @param cap  Stop after this many names.
 * @return     A vector of `const char *`, full paths, in directory order.
 */
static Vec extcFilesIn(Arena *a, const char *dir, size_t cap) {
    Vec out;
    vecInit(&out, a, sizeof(const char *));
    DIR *d = opendir(dir);
    if (!d) return out;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && out.len < cap) {
        size_t n = strlen(e->d_name);
        if (n < 6 || strcmp(e->d_name + n - 5, ".extc") != 0) continue;
        const char *full = arenaPrintf(a, "%s/%s", dir, e->d_name);
        if (!pathIsFile(full)) continue;
        *(const char **)vecPush(&out) = full;
    }
    closedir(d);
    return out;
}

/**
 * @brief Find the entry file of a project directory.
 *
 * The order is the convention, and it is short on purpose: `src/main.extc`, then
 * `main.extc`, then whatever `packages.toml` names. A project that wants another spelling
 * writes it in the manifest rather than expecting the driver to guess.
 *
 * @param a    Arena the returned string is allocated from.
 * @param dir  Directory to search.
 * @return     Path to the entry file, or NULL when the directory has none.
 */
static const char *findProjectEntry(Arena *a, const char *dir) {
    static const char *const candidates[] = { "src/main.extc", "main.extc" };
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        const char *p = arenaPrintf(a, "%s/%s", dir, candidates[i]);
        if (pathIsFile(p)) return p;
    }
    const char *fromManifest = manifestEntry(a, dir);
    if (fromManifest && pathIsFile(fromManifest)) return fromManifest;
    /* A directory with exactly one source file has an obvious entry. This is the
     * "write a file, run it" case (`extc run` in a fresh directory), and refusing it
     * teaches a rule that exists only to make the compiler's life easier. Two or more
     * files is ambiguous and stays an error -- see the message below. */
    Vec only = extcFilesIn(a, dir, 2);
    if (only.len == 1) return *(const char **)vecAt(&only, 0);
    return NULL;
}

/* ---------------------------------------------------------------- main */

/**
 * @brief Tell whether any function body in the unit holds a `spawn`.
 *
 * `--check-only` stops after the checker, but two of the rules about tasks are decided in code
 * generation: the reclamation runtime and the task runtime would share process-wide state in this
 * milestone, so a unit that starts a task and also needs reclamation is refused there. The checker
 * cannot restate that decision: it needs the unit's pruned function set and its generic instances,
 * which code generation assembles. So a unit that starts a task runs code generation into a buffer
 * that is thrown away, and the same code decides -- by construction, not by agreement.
 *
 * @param m  The module whose functions are scanned.
 * @return   true when at least one function body holds a `spawn` call.
 */
static bool unitSpawnsTasks(Module *m) {
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (f && planFuncSpawns(f)) return true;
    }
    return false;
}

/**
 * @brief Print every C body in the unit in the form the inline C gate reads.
 *
 * The gate compares the standard library against a manifest and needs the exact text, so each entry
 * is a header line naming the source position and the byte count, then exactly that many bytes.
 * The byte count is what makes the format unambiguous: C text contains newlines and braces, so no
 * delimiter alone would survive it.
 *
 * @param out  Stream to write to, usually stdout.
 * @param m    The unit; its C bodies and file-level C blocks are printed in declaration order.
 */
static void emitCBodiesDump(FILE *out, Ctx *ctx, Arena *arena, TypeTable *tt, Module *m) {
    Buf d;
    bufInit(&d, arena);
    dumpCBodies(ctx, arena, tt, m, &d);
    if (d.len > 0) fwrite(d.data, 1, d.len, out);
}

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

int main(int argc, char **argv) {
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
    bool dumpCBodies = false;        /* `--dump-c-bodies`: print the C bodies and stop */
    bool allowC = false;             /* `-fallow-c`: let a test fixture write a C body */
    int rcGroup = -1;                /* `--rc-group=N`: emit the group-certificate prototype */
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
    bool lineMap = true;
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
    bool diagJson = false;
    bool symbolsJson = false;
    bool checkOnly = false;
    bool sourceStdin = false;
    /* `-I <dir>` module search directories. The command line is parsed before
     * `arenaInit` runs, so the names are collected in a fixed-size array here and
     * copied into a Vec afterwards; pushing into a Vec that has never been
     * initialised would dereference a garbage pointer. */
    const char *stdDirArgs[16];
    int         nStdDirArgs = 0;
    /* Link and include flags for the C compiler, collected with the same fixed-size
     * trick as `-I` and for the same reason (the arena does not exist yet). They are
     * turned into `cc` arguments after `arenaInit`, because `--pkg-config` has to run
     * a program and keep its output somewhere. */
    const char *linkArgs[16];        /* `-l <name>` */
    int         nLinkArgs = 0;
    const char *libDirArgs[16];      /* `-L <dir>` */
    int         nLibDirArgs = 0;
    const char *ccFlagArgs[32];      /* `--ccflag <flag>`: passed through verbatim */
    int         nCcFlagArgs = 0;
    const char *pkgConfigArgs[8];    /* `--pkg-config <name>` */
    int         nPkgConfigArgs = 0;
    /* `extc run` / `extc build`: the same two modes as `--run` / `--build`, spelled the
     * way every other toolchain spells them. `run` also lets the program see its own
     * arguments, which `--run` cannot express: everything after a bare `--` is handed to
     * the program unchanged, so a project whose binary dispatches subcommands with
     * `@module` is driven with `extc run -- -m demo x y`. */
    const char  *progArgs[64];
    int          nProgArgs = 0;
    /* A project directory, or "." -- resolved to an entry file once the arena exists. */
    const char  *discoverDir = NULL;
    /* `--version` is answered here, before the subcommands and before any file is looked
     * for: a version question must not depend on the working directory. */
    if (argc == 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0)) {
        printf("extc %s\n", EXTC_VERSION);
        printf("target %s/%s; C backend: $CC (default `cc`)\n", EXTC_TARGET_OS, EXTC_TARGET_ARCH);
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
            setenv("EXTC_DUMP_EFFECTS", "1", 1);
        } else if (strcmp(argv[i], "--explain-memory") == 0) {
            /* One line per allocation site: which level it lands in, and whether each
             * iteration of the loop it sits in frees it. Printed after checking, when
             * every level is final. */
            setenv("EXTC_EXPLAIN_MEMORY", "1", 1);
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
        } else if (strcmp(argv[i], "--symbols-json") == 0) {
            symbolsJson = true;
        } else if (strcmp(argv[i], "--check-only") == 0) {
            checkOnly = true;
        } else if (strncmp(argv[i], "--rc-group=", 11) == 0) {
            const char *v = argv[i] + 11;
            if (!(v[0] >= '0' && v[0] <= '4' && v[1] == '\0')) {
                fprintf(stderr, "extc: `--rc-group` takes 0, 1, 2, 3 or 4\n");
                return 2;
            }
            rcGroup = v[0] - '0';
        } else if (strcmp(argv[i], "-fallow-c") == 0) {
            allowC = true;
        } else if (strcmp(argv[i], "--dump-c-bodies") == 0) {
            dumpCBodies = true;
        } else if (strcmp(argv[i], "--source-stdin") == 0) {
            sourceStdin = true;
        } else if (strcmp(argv[i], "--no-line-map") == 0) {
            lineMap = false;
        } else if (strcmp(argv[i], "-I") == 0) {
            if (++i >= argc) { fprintf(stderr, "extc: `-I` needs a directory\n"); return 2; }
            if (nStdDirArgs < 16) stdDirArgs[nStdDirArgs++] = argv[i];
            else { fprintf(stderr, "extc: too many `-I` directories (max 16)\n"); return 2; }
        } else if (strcmp(argv[i], "-l") == 0) {
            /* A library to link, named the way `cc` names it: `-l z` becomes `-lz`.
             * The name is also recorded in the generated C, in an `extc-libs:` line, so
             * a build system can read the link requirements back out of the artifact
             * instead of keeping a second copy of them. */
            if (++i >= argc) { fprintf(stderr, "extc: `-l` needs a library name\n"); return 2; }
            if (nLinkArgs < 16) linkArgs[nLinkArgs++] = argv[i];
            else { fprintf(stderr, "extc: too many `-l` libraries (max 16)\n"); return 2; }
        } else if (strcmp(argv[i], "-L") == 0) {
            if (++i >= argc) { fprintf(stderr, "extc: `-L` needs a directory\n"); return 2; }
            if (nLibDirArgs < 16) libDirArgs[nLibDirArgs++] = argv[i];
            else { fprintf(stderr, "extc: too many `-L` directories (max 16)\n"); return 2; }
        } else if (strcmp(argv[i], "--ccflag") == 0) {
            /* The escape hatch: anything `cc` understands, including the shapes the two
             * switches above cannot spell (`-l:libsqlite3.so.0`, `-I/usr/include/cairo`,
             * `-Wl,-rpath,...`). Passed through verbatim, one argv entry per flag. */
            if (++i >= argc) { fprintf(stderr, "extc: `--ccflag` needs a flag\n"); return 2; }
            if (nCcFlagArgs < 32) ccFlagArgs[nCcFlagArgs++] = argv[i];
            else { fprintf(stderr, "extc: too many `--ccflag` flags (max 32)\n"); return 2; }
        } else if (strcmp(argv[i], "--pkg-config") == 0) {
            /* `--pkg-config openssl` asks pkg-config for that library's cflags and libs.
             * Resolved after `arenaInit` (it runs a program); see the collection below. */
            if (++i >= argc) { fprintf(stderr, "extc: `--pkg-config` needs a package name\n"); return 2; }
            if (nPkgConfigArgs < 8) pkgConfigArgs[nPkgConfigArgs++] = argv[i];
            else { fprintf(stderr, "extc: too many `--pkg-config` packages (max 8)\n"); return 2; }
        } else if (strcmp(argv[i], "-o") == 0) {
            if (++i >= argc) { fprintf(stderr, "extc: `-o` needs a file name\n"); return 2; }
            outPath = argv[i];
        } else if (strcmp(argv[i], "--") == 0) {
            /* Everything after the separator belongs to the compiled program, not to
             * `extc`: `extc run -- -m demo x` runs the binary's `demo` entry. */
            for (int k = i + 1; k < argc; k++) {
                if (nProgArgs < (int)(sizeof progArgs / sizeof progArgs[0])) progArgs[nProgArgs] = argv[k];
                nProgArgs++;
            }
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
        if (!doRun && !doBuild) {
            usage(argv[0]);
            return 2;
        }
        if (!discoverDir) discoverDir = ".";
    }

    Arena arena;
    arenaInit(&arena, 64 * 1024);

    if (!path) {
        path = findProjectEntry(&arena, discoverDir);
        if (!path) {
            fprintf(stderr, "extc: no entry file below `%s`\n", discoverDir);
            fprintf(stderr, "  looked for %s/src/main.extc, %s/main.extc, `[build] entry`"
                            " in %s/packages.toml, and a single .extc file\n",
                    discoverDir, discoverDir, discoverDir);
            /* Naming the files that *are* there is the difference between "your project
             * layout is wrong" and "you typed one word too many": with several sources
             * the entry is a real choice, and the user is the only one who knows it. */
            Vec found = extcFilesIn(&arena, discoverDir, 8);
            if (found.len > 1) {
                /* Show names relative to the directory the user typed (`hello.extc`,
                 * not `./hello.extc`) -- the e.g. line is meant to be pasted. */
                bool inCwd = strcmp(discoverDir, ".") == 0;
                fprintf(stderr, "  several sources; say which one:");
                for (size_t i = 0; i < found.len; i++) {
                    const char *f = *(const char **)vecAt(&found, i);
                    fprintf(stderr, " %s", inCwd ? (strrchr(f, '/') + 1) : f);
                }
                const char *first = *(const char **)vecAt(&found, 0);
                fprintf(stderr, "\n  e.g. `extc run %s`\n",
                        inCwd ? (strrchr(first, '/') + 1) : first);
            }
            return 2;
        }
    }

    /* Turn the link switches into `cc` arguments. The order is fixed: pkg-config
     * output first (its cflags are `-I`/`-D` and its libs are `-l`), then the explicit
     * `-l`, `-L` and raw flags in the order the user wrote them -- the compiler driver
     * is not entitled to reorder a link line, because order decides which symbol a
     * static library resolves. A failing pkg-config is a hard error rather than a
     * warning: silently linking without the flags would surface later as dozens of
     * undefined references, pointing at the wrong thing. */
    Vec ccExtra;
    vecInit(&ccExtra, &arena, sizeof(char *));
    for (int k = 0; k < nPkgConfigArgs; k++)
        if (!appendPkgConfig(&arena, &ccExtra, pkgConfigArgs[k])) return 2;
    for (int k = 0; k < nLinkArgs; k++)
        *(char **)vecPush(&ccExtra) = arenaPrintf(&arena, "-l%s", linkArgs[k]);
    for (int k = 0; k < nLibDirArgs; k++)
        *(char **)vecPush(&ccExtra) = arenaPrintf(&arena, "-L%s", libDirArgs[k]);
    for (int k = 0; k < nCcFlagArgs; k++)
        *(char **)vecPush(&ccExtra) = (char *)ccFlagArgs[k];

    size_t srcLen = 0;
    char *src;
    if (sourceStdin) {
        /* Read the whole of stdin into the arena: an editor sends an unsaved buffer, and the
         * compiler must see it under the path it would otherwise open (module identity and
         * diagnostic positions both come from that path, not from the stream). */
        size_t cap = 1 << 16, len = 0;
        char *buf = (char *)arenaAlloc(&arena, cap);
        size_t n;
        while ((n = fread(buf + len, 1, cap - len - 1, stdin)) > 0) {
            len += n;
            if (len + 1 >= cap) {
                size_t ncap = cap * 2;
                char *nb = (char *)arenaAlloc(&arena, ncap);
                memcpy(nb, buf, len);
                buf = nb;
                cap = ncap;
            }
        }
        buf[len] = 0;
        src = buf;
        srcLen = len;
    } else {
        src = readWholeFile(&arena, path, &srcLen);
    }
    if (!src) {
        fprintf(stderr, "extc: cannot read `%s`\n", path);
        return 1;
    }
    ctxSetDiagJson(diagJson);

    Vec searchDirs;
    vecInit(&searchDirs, &arena, sizeof(const char *));
    for (int k = 0; k < nStdDirArgs; k++)
        *(const char **)vecPush(&searchDirs) = stdDirArgs[k];

    Ctx ctx;
    ctxInit(&ctx, &arena, path, src, srcLen);
    ctx.noWarn = noWarn;
    ctx.warnOwnedView = warnOwnedView;
    ctx.noNarrowArith = noNarrowArith;
    ctx.allowC = allowC;
    ctx.rcGroup = rcGroup;

    Vec toks;
    vecInit(&toks, &arena, sizeof(Token));
    PHASE("lex", lexAll(&ctx, &toks));

    if (!ctx.hasError && dumpTokens) {
        Buf out;
        bufInit(&out, &arena);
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
    moduleInit(&m, &arena);

    /* One type table for the whole run. Types are interned and compared by pointer,
     * so a second table would turn the same `bool` into two different pointers. */
    TypeTable *tt = ttNew(&arena, NULL);

    /* 1. the prelude */
    checkSetNoFuse(noFuse);
    if (!ctx.hasError && !loadPrelude(&arena, tt, &m)) return 1;

    /* 2. the root file is parsed into a module of its own first, because which
     *    modules to load is known only from its `use` declarations */
    Module rootm;
    memset(&rootm, 0, sizeof rootm);
    moduleInit(&rootm, &arena);
    if (!ctx.hasError) PHASE("parse", parseModule(&ctx, &arena, &toks, &rootm));

    /* 3. load the imported modules recursively, in topological order, merging them
     *    into the main module, so that the checker still sees one flat table: the
     *    loader has already resolved every qualified name */
    Vec moduleCtxs;
    vecInit(&moduleCtxs, &arena, sizeof(Ctx *));
    bool modsOk = true;
    if (!ctx.hasError) {
        /* The loader (and the AST rewrites it drives) sits between parse and check; it
         * is timed separately here. */
        double t_ld = nowSec();
        modsOk = loadModules(&arena, &m, &rootm, &ctx, path, &searchDirs, &moduleCtxs, tt);
        phase("load", t_ld);
    }

    /* Auto-link: every loaded module's own requirements (`<module>.link`). They are kept
     * apart from the command line's flags so the link order stays predictable -- the
     * program's dependencies in load order first, then whatever the user asked for. */
    Vec modExtra;
    vecInit(&modExtra, &arena, sizeof(char *));
    Vec modLibs;
    vecInit(&modLibs, &arena, sizeof(const char *));
    Vec modPkgs;
    vecInit(&modPkgs, &arena, sizeof(const char *));
    if (modsOk && !loadModuleLinks(&arena, &moduleCtxs, &modExtra, &modLibs, &modPkgs))
        return 2;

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
            fprintf(stderr, " %s=>%s", al->from, al->to);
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
            bufInit(&d, &arena);
            ctxRenderDiag(mc, &d);
            fputs(bufCstr(&d), stderr);
            modDiag = true;
        }
    }
    if (modDiag || (!modsOk && !ctx.hasError)) {
        /* A failure at this stage ends the run: there is no point checking a
         * half-loaded program. An error in the root file is rendered by the common path
         * below, so it falls through instead of returning here. */
        if (!modDiag && ctx.hasError) { /* the root file's error is rendered below */ }
        else return 1;
    }

    /* Type checking is a pass of its own that writes its results back into the tree.
     * Code generation then performs no type inference at all. */
    planCtReset();
    if (!ctx.hasError) {
        ttRegister(tt, &m);
        g_explainRoot = true;       /* this is the file the user named */
        setenv("EXTC_EXPLAIN_ROOT", "1", 1);
        PHASE("check", checkModule(&ctx, &arena, tt, &m));
    }

    /* A body that lives in a module is checked under **that file's** context, so a mistake
     * found there is recorded in that file's Ctx, not the entry file's. Rendering only
     * `ctx` would drop it: the compiler would carry on and generate C for a program it
     * just rejected -- a wrong position is bad, silence is worse. Render every context
     * that failed, and do not reach code generation when any of them did. */
    bool bodyDiag = false;
    for (size_t i = 0; i < moduleCtxs.len; i++) {
        Ctx *mc = *(Ctx **)vecAt(&moduleCtxs, i);
        if (!mc || !mc->hasError) continue;
        Buf d;
        bufInit(&d, &arena);
        ctxRenderDiag(mc, &d);
        fputs(bufCstr(&d), stderr);
        bodyDiag = true;
    }

    /* Editor integration: the declaration table, or a checker-only run, both stop here.
     * `--symbols-json` implies "do not generate C": the caller wants the outline, not a
     * translation, and keeping the two apart is what makes the LSP response small. */
    if (!ctx.hasError && !bodyDiag && dumpCBodies) { emitCBodiesDump(stdout, &ctx, &arena, tt, &m); return 0; }
    if (!ctx.hasError && !bodyDiag && symbolsJson) { emitSymbolsJson(stdout, &m, &ctx); return 0; }
    /* `--check-only` stops after the checker, but the task gates are decided during code
     * generation (see `unitSpawnsTasks`). For a unit that starts a task, run the generator and
     * throw its output away: the diagnostics then come from the same code path a real build uses,
     * and nothing is written. A unit with build-time calls is left alone -- its values are not
     * evaluated on this path, so the generator would have nothing to emit for the sites. */
    if (!ctx.hasError && !bodyDiag && checkOnly) {
        if (planCtCount() == 0 && unitSpawnsTasks(&m)) {
            Buf dry;
            bufInit(&dry, &arena);
            generateC(&ctx, &arena, tt, &m, lineMap, &dry);
            if (ctx.hasError) {
                Buf diag;
                bufInit(&diag, &arena);
                ctxRenderDiag(&ctx, &diag);
                fputs(bufCstr(&diag), stderr);
                return 1;
            }
        }
        return 0;
    }

    /* Value-level comptime: the checker recorded one site per call made from run-time
     * code, and each of them needs a value before the product can be written. The pass
     * runs the program's own runner, so a site's value is produced by the same code that
     * would have produced it at run time. */
    /* Side files land in the run directory, which the product build chooses later; choose
     * the same values here, with the same default, so both halves agree. */
    const char *ctBase = path ? baseName(&arena, path) : "stdin";
    const char *ctRunDir = getenv("EXTC_RUN_DIR");
    if (!ctRunDir || !*ctRunDir) ctRunDir = "build";
    Vec ctLink;
    vecInit(&ctLink, &arena, sizeof(char *));
    if (!ctx.hasError && !bodyDiag && planCtCount() > 0) {
        /* The bundle directory is where its side files live: the generated C there only
         * names them. Every other mode either links them into the build directory or keeps
         * the values inline in one self-contained file. */
        const char *ctSidecarDir = doBundle ? bundleDir
                                 : ((doRun || doBuild) ? ctRunDir : NULL);
        if (!runComptimePass(&ctx, &arena, tt, &m, &ccExtra, &modExtra, !noComptimeCache,
                             comptimeAllow, ctSidecarDir, ctBase, &ctLink, doBundle)) {
            Buf rd;
            bufInit(&rd, &arena);
            ctxRenderDiag(&ctx, &rd);
            fputs(bufCstr(&rd), stderr);
            return 1;
        }
    }

    Buf c;
    bufInit(&c, &arena);
    double t_cg0 = nowSec();
    if (!ctx.hasError && !bodyDiag) generateC(&ctx, &arena, tt, &m, lineMap, &c);
    phase("codegen", t_cg0);

    if (ctx.hasError) {
        Buf diag;
        bufInit(&diag, &arena);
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
    vecInit(&allLibs, &arena, sizeof(const char *));
    for (size_t k = 0; k < vecLen(&modLibs); k++)
        *(const char **)vecPush(&allLibs) = *(const char **)vecAt(&modLibs, k);
    for (int k = 0; k < nLinkArgs; k++)
        *(const char **)vecPush(&allLibs) = linkArgs[k];
    Vec allPkgs;
    vecInit(&allPkgs, &arena, sizeof(const char *));
    for (size_t k = 0; k < vecLen(&modPkgs); k++)
        *(const char **)vecPush(&allPkgs) = *(const char **)vecAt(&modPkgs, k);
    for (int k = 0; k < nPkgConfigArgs; k++)
        *(const char **)vecPush(&allPkgs) = pkgConfigArgs[k];

    if (vecLen(&allLibs) > 0 || vecLen(&allPkgs) > 0) {
        Buf head;
        bufInit(&head, &arena);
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
        bufPutn(&head, bufCstr(&c), c.len);
        c = head;
    }

    /* `--check-c`: syntax-check the generated C. This has to run before the
     * `if (!doRun)` block below, which prints the C and returns, or the check would
     * only ever happen under `--run`. */
    if (doCheckC && !doRun) {
        const char *ccx = getenv("CC") ? getenv("CC") : "cc";
        char tmp[] = "/tmp/extc-syntaxcheck-XXXXXX";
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
        vecInit(&checkArgv, &arena, sizeof(char *));
        *(char **)vecPush(&checkArgv) = (char *)ccx;
        *(char **)vecPush(&checkArgv) = (char *)"-std=c11";
        *(char **)vecPush(&checkArgv) = (char *)"-fsyntax-only";
        *(char **)vecPush(&checkArgv) = (char *)"-w";
        /* The link/include flags go in here too: a header the program needs must be
         * findable at syntax-check time, or the check would fail on code that compiles
         * perfectly well under `--run`. */
        for (size_t k = 0; k < vecLen(&ccExtra); k++)
            *(char **)vecPush(&checkArgv) = *(char **)vecAt(&ccExtra, k);
        for (size_t k = 0; k < vecLen(&modExtra); k++)
            *(char **)vecPush(&checkArgv) = *(char **)vecAt(&modExtra, k);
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
        vecInit(&bundleExtra, &arena, sizeof(char *));
        for (size_t k = 0; k < vecLen(&ccExtra); k++)
            *(char **)vecPush(&bundleExtra) = *(char **)vecAt(&ccExtra, k);
        for (size_t k = 0; k < vecLen(&modExtra); k++)
            *(char **)vecPush(&bundleExtra) = *(char **)vecAt(&modExtra, k);
        if (!writeBundle(&ctx, &arena, bundleDir, &c, &ctLink, &bundleExtra)) return 1;
        return 0;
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
     * invocations that happen to share a source basename (`tests/ops/generic.extc` and
     * `tests/ctor/generic.extc`, say) write the same two paths, so running them at the same
     * time truncates the generated C and replaces the binary under a running program -- the
     * caller gets a spurious failure. A caller that runs several programs at once gives each
     * one its own directory. Unset (the default, and what every existing caller gets) the
     * paths are exactly `build/<base>.c` and `build/<base>`. */
    const char *base = baseName(&arena, path);
    const char *runDir = getenv("EXTC_RUN_DIR");
    if (!runDir || !*runDir) runDir = "build";
    if (mkdir(runDir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "extc: cannot create `%s/`: %s\n", runDir, strerror(errno));
        return 1;
    }

    const char *cPath = arenaPrintf(&arena, "%s/%s.c", runDir, base);
    /* With `--build`, `-o` names the **binary** (with `--run` it still names the generated
     * C, because there is no other output to name). Without `-o`, both modes use
     * `build/<name>` the way `--run` always has. */
    const char *binPath = (doBuild && outPath) ? outPath : arenaPrintf(&arena, "%s/%s", runDir, base);
    char *text = bufCstr(&c);
    if (!writeFile(cPath, text, c.len)) {
        fprintf(stderr, "extc: cannot write `%s`\n", cPath);
        return 1;
    }

    const char *cc = getenv("CC") ? getenv("CC") : "cc";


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
    vecInit(&ccArgv, &arena, sizeof(char *));
    *(char **)vecPush(&ccArgv) = (char *)cc;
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
    *(char **)vecPush(&ccArgv) = (char *)"-Wl,--gc-sections";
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
    *(char **)vecPush(&ccArgv) = NULL;
    int rc = runCmd((char *const *)vecAt(&ccArgv, 0));
    if (rc != 0) {
        fprintf(stderr, "extc: C compiler failed (exit %d) on `%s`\n", rc, cPath);
        return 1;
    }

    if (doBuild) return 0;              /* the binary is the output; do not run it */

    /* The program's own arguments follow its path, exactly as if it had been started by
     * the shell: `extc run -- a b` is `./build/main a b`. */
    char **runArgv = (char **)arenaAlloc(&arena, sizeof(char *) * (size_t)(nProgArgs + 2));
    runArgv[0] = (char *)binPath;
    for (int k = 0; k < nProgArgs; k++) runArgv[k + 1] = (char *)progArgs[k];
    runArgv[nProgArgs + 1] = NULL;
    return runCmd(runArgv);
}
