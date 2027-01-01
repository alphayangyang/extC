/** @file forge_worker.c
 * @brief Single-writer parse cache. Only the parent parses immutable inputs
 * to seed later requests. Checking and rewriting happen in forked children. */
#define _POSIX_C_SOURCE 200809L
#include "forge_worker.h"
#include "driver.h"
#include "forge_facts.h"
#include "lexer.h"
#include "parser.h"
#include "semantic_image.h"
#include "prelude.h"
#include "sha256.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "token_image.inc"

enum { SLOTS = 160, MAX_BYTES = 128*1024*1024, MAX_PACKET = 8*1024*1024 };
typedef struct {
    Arena arena;
    Ctx ctx;
    Module tree;
    const char *input;
    size_t inputLen;
    char digest[65];
    size_t tokens, age;
    bool claimed;
} Parsed;
static Parsed *cache;
static size_t clockTick, used;
static unsigned hits, misses;
static bool child;

/** @brief Match exact bytes even when mtime, size and path are all unchanged.
 * Parser-only nodes keep their original context address. Replace its contents
 * with the live diagnostic context before any later pass reads them. */
bool forgeParsed(Ctx **ctx, Module *out, size_t *count) {
    if (!child || (*ctx)->editor) return false;
    for (size_t i = 0; i < SLOTS; ++i) {
        Parsed *p = cache+i;
        Ctx *c = *ctx;
        if (!p->age || p->claimed || p->inputLen != c->srcLen ||
            strcmp(p->ctx.path, c->path) || memcmp(p->input, c->src, c->srcLen)) continue;
        p->claimed = true;
        *out = p->tree;
        *count = p->tokens;
        /* Compare the encoded bytes, but report offsets in the decoded text. */
        c->src = p->ctx.src;
        c->srcLen = p->ctx.srcLen;
        c->sdkId = p->ctx.sdkId;
        c->sdkFacts = p->ctx.sdkFacts;
        c->sdkSize = p->ctx.sdkSize;
        c->sdkMir = p->ctx.sdkMir;
        c->sdkMirSize = p->ctx.sdkMirSize;
        p->ctx = *c;
        *ctx = &p->ctx;
        ++hits;
        return true;
    }
    ++misses;
    return false;
}

/** @brief Release one parent's template. No child survives eviction. */
static void discard(Parsed *p) {
    if (p->age) used -= arenaUsed(&p->arena);
    arenaReset(&p->arena);
    memset(p, 0, sizeof(*p));
}

/** @brief Select a free slot for insertion or the least recently used
 * template for eviction, protecting the prelude and the excluded slot. */
static Parsed *oldest(Parsed *exclude) {
    Parsed *best = NULL;
    for (size_t i = 1; i < SLOTS; ++i) {
        Parsed *p = cache+i;
        if (p == exclude) continue;
        if (!p->age) {
            if (!exclude) return p;
            continue;
        }
        if (!best || p->age < best->age) best = p;
    }
    return best;
}

/** @brief Parse the prelude or a source file matching its recorded digest.
 * Editor requests need extra scopes and spans and bypass these templates. */
static void warm(const char *path, const char *digest) {
    Parsed *slot = cache;
    if (digest) {
        if (*path != '/' || strlen(digest) != 64) return;
        slot = NULL;
        for (size_t i = 1; i < SLOTS; ++i) {
            Parsed *p = cache+i;
            if (!p->age || strcmp(path, p->ctx.path)) continue;
            if (!strcmp(digest, p->digest)) { p->age = ++clockTick; return; }
            slot = p;
            break;
        }
        struct stat st;
        if (stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size > 4*1024*1024) return;
        if (!slot) slot = oldest(NULL);
    }
    discard(slot);
    Arena *a = &slot->arena;
    arenaInit(a, 8192);
    size_t n;
    const char *src = digest ? readWholeFile(a, path, &n) : preludeSource(&n);
    if (!src) { discard(slot); return; }
    bool tape = !strncmp(src, TAPE_MAGIC, sizeof TAPE_MAGIC-1);
    bool image = !strncmp(src, SDK_AST_MAGIC, sizeof SDK_AST_MAGIC-1);
    if (!image && !tape && n >= 6 && !memcmp(src, "!extc-", 6)) { discard(slot); return; }
    slot->input = src;
    slot->inputLen = n;
    if (digest) {
        Sha256 s;
        unsigned char result[32];
        sha256Init(&s);
        sha256Update(&s, src, n);
        sha256Final(&s, result);
        sha256Hex(result, slot->digest);
        if (strcmp(slot->digest, digest)) { discard(slot); return; }
    }
    ctxInit(&slot->ctx, a, arenaStrndup(a, path, strlen(path)), src, n);
    Arena scratch;
    arenaInit(&scratch, 0);
    Vec tokens;
    vecInit(&tokens, &scratch, sizeof(Token));
    if (tape) {
        if (!tapeRead(&slot->ctx, &tokens)) {
            arenaReset(&scratch);
            discard(slot);
            return;
        }
    } else if (!image) lexAll(&slot->ctx, &tokens);
    slot->tokens = tokens.len;
    moduleInit(&slot->tree, a);
    if (image) {
        if (!sdkRead(&slot->ctx, &slot->tree)) slot->ctx.hasError = true;
    } else if (!slot->ctx.hasError) parseModule(&slot->ctx, a, &tokens, &slot->tree);
    arenaReset(&scratch);
    if (slot->ctx.hasError || slot->ctx.diagCount || arenaUsed(a) > MAX_BYTES - (digest ? arenaUsed(&cache[0].arena) : 0)) {
        discard(slot);
        return;
    }
    slot->age = ++clockTick;
    used += arenaUsed(a);
    while (used > MAX_BYTES) discard(oldest(slot));
}

/** @brief The parent never changes directories, replaces its environment or
 * opens the child output streams. One failed compilation cannot pollute the next. */
static int request(char **fields, size_t n) {
    if (n < 8) return 2;
    size_t i = 4;
    while (i < n && fields[i][0]) ++i;
    if (i + 2 >= n) return 2;
    fields[i++] = NULL;
    char **args = fields+i;
    int argc = (int)(n-i);
    bool query = !strcmp(args[1], "--forge-facts");
    if (!query && strcmp(args[1], "--forge-plan")) return 2;
    hits = misses = 0;
    int report[2];
    if (pipe(report)) return 2;
    if (fcntl(report[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(report[0]); close(report[1]); return 2;
    }
    pid_t pid = fork();
    if (!pid) {
        close(report[0]);
        extern char **environ;
        environ = fields+4;
        if (chdir(fields[0]) ||
            !freopen(fields[1], "rb", stdin) || !freopen(fields[2], "wb", stdout) ||
            !freopen(fields[3], "wb", stderr)) _exit(2);
        child = true;
        int rc = query ? forgeFacts(argc, args) : extcDriver(argc, args);
        unsigned counts[] = {hits, misses};
        if (fflush(NULL) || write(report[1], counts, sizeof counts) != sizeof counts) _exit(2);
        _exit(rc);
    }
    close(report[1]);
    int status = 0;
    pid_t done = -1;
    if (pid > 0) do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    unsigned counts[2] = {0};
    if (done > 0 && read(report[0], counts, sizeof counts) == sizeof counts) {
        hits = counts[0];
        misses = counts[1];
    }
    close(report[0]);
    return done < 0 ? 2 : WIFEXITED(status) ? WEXITSTATUS(status) : 128+WTERMSIG(status);
}

/** @brief Parent accepts bounded, NUL-delimited requests from the installed
 * scheduler. Each frame has a native-endian uint32 length. */
int forgeWorker(void) {
    cache = calloc(SLOTS, sizeof *cache);
    if (!cache) return 2;
    warm(PRELUDE_PATH, NULL);
    uint32_t size;
    while (fread(&size, sizeof size, 1, stdin) == 1) {
        if (!size || size > MAX_PACKET) return 2;
        char *packet = malloc(size);
        if (!packet || fread(packet, 1, size, stdin) != size || packet[size-1]) return 2;
        size_t n = 0;
        for (size_t k = 0; k < size; ++k) n += !packet[k];
        if (n > 65536) return 2;
        char **fields = calloc(n+1, sizeof(char *));
        if (!fields) return 2;
        char *next = packet;
        for (size_t k = 0; k < n; ++k) {
            fields[k] = next;
            next += strlen(next)+1;
        }
        if (!strcmp(fields[0], "warm")) {
            for (size_t k = 1; k+1 < n; k += 2) warm(fields[k], fields[k+1]);
        } else {
            int status = request(fields, n);
            if (printf("%d %u %u %zu\n", status, hits, misses, used) < 0 || fflush(stdout)) return 2;
        }
        free(fields);
        free(packet);
    }
    for (size_t i = 0; i < SLOTS; ++i) discard(cache+i);
    free(cache);
    return ferror(stdin) ? 2 : 0;
}
#else
/** @brief Report that this host cannot run a fork-based worker. */
int forgeWorker(void) { return 2; }
/** @brief Request ordinary parsing on hosts without a resident worker. */
bool forgeParsed(Ctx **ctx, Module *out, size_t *count) {
    (void)ctx; (void)out; (void)count;
    return false;
}
#endif
