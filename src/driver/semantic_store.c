/** @file semantic_store.c
 * @brief Keep one immutable record per editor request identity. Concurrent writers
 * replace the name atomically. Readers use one descriptor throughout. Input
 * hashes and negative module probes decide freshness, never mtimes.
 */
/* Darwin hides O_NOFOLLOW in strict POSIX mode. Retain the same cache
 * open flags on all Unix hosts. */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "semantic_store.h"

#ifdef _WIN32
/** @brief Disable cross-process snapshots on Windows, where this adapter
 * cannot atomically replace records with concurrent readers. */
SemanticStore *semanticOpen(Arena *a, const ExtcRequest *r, const char *version) {
    (void)a; (void)r; (void)version;
    return NULL;
}
/** @brief Report a miss and leave both outputs untouched on Windows. */
bool semanticReplay(SemanticStore *s, Buf *manifest, Buf *mir) {
    (void)s; (void)manifest; (void)mir;
    return false;
}
/** @brief Ignore editor facts when snapshot storage is disabled. */
void semanticAppend(SemanticStore *s, const ExtcFact *fact) {
    (void)s; (void)fact;
}
/** @brief Decline publication without touching the filesystem on Windows. */
bool semanticPublish(SemanticStore *s, const Buf *manifest, const Buf *mir) {
    (void)s; (void)manifest; (void)mir;
    return false;
}
#else

#include "host.h"
#include "sha256.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Magic, request hash, three little-endian byte sizes, then manifest, MIR,
 * fact stream and a SHA-256 of all preceding bytes. Never persist pointers,
 * enum representations, alignment or other host-specific struct bytes. */
#define MAGIC "EXTCSEM1"
enum { DIGEST = 32, FIXED = 8 + DIGEST + 12, MAX_RECORD = 256 * 1024 * 1024 };

typedef struct {
    const char *path, *sourceText;
    bool checked;
} Overlay;

struct SemanticStore {
    const ExtcRequest *request;
    Overlay *overlays;
    size_t overlayCount;
    const char *directory, *path, *cwd;
    unsigned char key[DIGEST];
    Buf facts;
    bool invalid;
};

/** @brief Encode a 32-bit word in little-endian byte order. */
static void put32(unsigned char *out, uint32_t n) {
    for (unsigned i = 0; i < 4; ++i) out[i] = (unsigned char)(n >> (8 * i));
}

/** @brief Read a little-endian word without requiring aligned storage. */
static uint32_t get32(const unsigned char *p) {
    uint32_t n = 0;
    for (unsigned i = 0; i < 4; ++i) n |= (uint32_t)p[i] << (8 * i);
    return n;
}

/** @brief Include the terminator so consecutive key fields stay distinct. */
static void hashText(Sha256 *state, const char *s) {
    sha256Update(state, s, strlen(s) + 1);
}

/** @brief Open a regular file without blocking on a FIFO. For cache records
 * also reject symlinks, foreign owners and group or public write access. */
static int regularFile(const char *path, bool cache, off_t *size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | (cache ? O_NOFOLLOW : 0));
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (cache && (st.st_uid != geteuid() || (st.st_mode & 0022)))) {
        close(fd);
        return -1;
    }
    if (size) *size = st.st_size;
    return fd;
}

/** @brief Compare the overlay and recorded digest against the same file bytes.
 * Using one read keeps an intervening save from hiding a disagreement. */
static bool unchanged(const char *path, const char *text, const char *expected) {
    off_t length;
    int fd = regularFile(path, false, &length);
    if (fd < 0) return false;
    bool ok = !text || (uintmax_t)length == strlen(text);
    Sha256 hash;
    if (expected) sha256Init(&hash);
    while (ok) {
        char chunk[32768];
        ssize_t n = read(fd, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ok = n == 0 && length == 0;
            break;
        }
        if (n > length) { ok = false; break; }
        length -= n;
        if (text) {
            ok = !memcmp(text, chunk, (size_t)n);
            text += n;
        }
        if (expected) sha256Update(&hash, chunk, (size_t)n);
    }
    close(fd);
    if (!expected || !ok) return ok;
    unsigned char bytes[DIGEST];
    char hex[65];
    sha256Final(&hash, bytes);
    sha256Hex(bytes, hex);
    return !strcmp(hex, expected);
}

/** @brief Verify all remaining buffers, including files outside the import graph. */
static bool saved(const SemanticStore *s) {
    for (size_t i = 0; i < s->overlayCount; ++i) {
        const Overlay *o = &s->overlays[i];
        if (!o->checked && !unchanged(o->path, o->sourceText, NULL)) return false;
    }
    return true;
}

/** @brief Use the editor's exact path spelling to sort and locate overlays. */
static int comparePaths(const void *a, const void *b) {
    return strcmp(((const Overlay *)a)->path, ((const Overlay *)b)->path);
}

/** @brief Derive the cache key for a validated request with saved buffers.
 * Include the working directory when source resolution uses relative paths. */
SemanticStore *semanticOpen(Arena *a, const ExtcRequest *r, const char *version) {
    const char *dir = getenv("EXTC_SEMANTIC_DIR");
    if (!dir || !hostAbsolute(dir) || !a || !r || !version || !*version ||
        r->abi != EXTC_EDITOR_ABI || !r->emit || !r->entry || !*r->entry ||
        !r->files || !r->count || r->count > SIZE_MAX / sizeof(Overlay) ||
        r->includeCount > 4096 || (r->includeCount && !r->includes)) return NULL;

    /* Do not let a hit hide a malformed request rejected by editorBuffers. */
    SemanticStore *s = arenaAllocZero(a, sizeof *s);
    s->request = r;
    s->overlayCount = r->count;
    s->overlays = arenaAlloc(a, r->count * sizeof *s->overlays);
    bool entry = false;
    for (size_t i = 0; i < r->count; ++i) {
        ExtcBuffer b = r->files[i];
        if (!b.path || !*b.path || !b.text) return NULL;
        s->overlays[i] = (Overlay){.path=b.path, .sourceText=b.text};
        if (!strcmp(b.path, r->entry)) entry = true;
    }
    if (!entry) return NULL;
    if (r->count > 1) {
        qsort(s->overlays, r->count, sizeof *s->overlays, comparePaths);
        for (size_t i = 1; i < r->count; ++i)
            if (!comparePaths(&s->overlays[i], &s->overlays[i - 1])) return NULL;
    }
    if (!saved(s)) return NULL;

    s->directory = arenaStrndup(a, dir, strlen(dir));
    bufInit(&s->facts, a);
    Sha256 key;
    sha256Init(&key);
    hashText(&key, MAGIC);
    hashText(&key, version);
    unsigned char fields[8];
    put32(fields, EXTC_EDITOR_ABI);
    put32(fields + 4, (uint32_t)r->includeCount);
    sha256Update(&key, fields, sizeof fields);
    hashText(&key, r->entry);
    bool relative = !hostAbsolute(r->entry);
    for (size_t i = 0; i < r->includeCount; ++i) {
        const char *path = r->includes[i];
        if (!path || !*path) return NULL;
        if (!hostAbsolute(path)) relative = true;
        hashText(&key, path);
    }
    const char *std = getenv("EXTC_STD");
    hashText(&key, std ? std : "");
    if (!std || !*std) {
        /* The implicit standard library is relative to the running binary. */
        char binary[4096];
        int n = hostExecutable(binary, sizeof binary - 1);
        if (n <= 0 || (size_t)n >= sizeof binary - 1) return NULL;
        binary[n] = 0;
        hashText(&key, binary);
    } else if (!hostAbsolute(std)) relative = true;
    if (relative) {
        char cwd[4096];
        if (!hostCwd(cwd, sizeof cwd)) return NULL;
        s->cwd = arenaStrndup(a, cwd, strlen(cwd));
        hashText(&key, cwd);
    }
    sha256Final(&key, s->key);
    char hex[65];
    sha256Hex(s->key, hex);
    s->path = arenaPrintf(a, "%s/%s.sem", s->directory, hex);
    return s;
}

/** @brief Advance over one NUL-terminated field or return NULL on truncation. */
static const char *nextText(const unsigned char **p, const unsigned char *end) {
    const unsigned char *start = *p;
    const unsigned char *zero = memchr(start, 0, (size_t)(end - start));
    if (!zero) return NULL;
    *p = zero + 1;
    return (const char *)start;
}

/** @brief Require a complete manifest and recheck all inputs and search probes.
 * Unknown events and volatile dependencies prevent reuse. */
static bool validManifest(const SemanticStore *s, const void *data, size_t size) {
    if (!data || !size) return false;
    if (s->cwd) {
        char cwd[4096];
        if (!hostCwd(cwd, sizeof cwd) || strcmp(cwd, s->cwd)) return false;
    }
    const unsigned char *p = data, *end = p + size;
    const char *digest = NULL;
    bool version = false, entry = false;
    for (size_t i = 0; i < s->overlayCount; ++i) s->overlays[i].checked = false;
    while (p < end) {
        const char *kind = nextText(&p, end);
        const char *value = nextText(&p, end);
        if (!kind || !value || !*value) return false;
        if (!version) {
            if (strcmp(kind, "version") || strcmp(value, "1")) return false;
            version = true;
            continue;
        }
        if (digest) {
            bool input = !strcmp(kind, "input");
            if ((!input && strcmp(kind, "resource")) || (!s->cwd && !hostAbsolute(value))) return false;
            Overlay key = {.path=value};
            Overlay *overlay = bsearch(&key, s->overlays, s->overlayCount, sizeof *s->overlays, comparePaths);
            if (!unchanged(value, overlay ? overlay->sourceText : NULL, digest)) return false;
            if (overlay) overlay->checked = true;
            if (input && !strcmp(value, s->request->entry)) entry = true;
            digest = NULL;
        } else if (!strcmp(kind, "sha256")) {
            if (strlen(value) != 64) return false;
            digest = value;
        } else if (!strcmp(kind, "absent")) {
            struct stat st;
            /* Match module lookup even when a candidate is a dangling link. */
            if ((!s->cwd && !hostAbsolute(value)) || !stat(value, &st) ||
                (errno != ENOENT && errno != ENOTDIR)) return false;
        } else if (!strcmp(kind, "present")) {
            if (!s->cwd && !hostAbsolute(value)) return false;
            int fd = regularFile(value, false, NULL);
            if (fd < 0) return false;
            close(fd);
        } else if (!strcmp(kind, "complete")) {
            return p == end && !strcmp(value, "1") && entry && saved(s);
        } else if (strcmp(kind, "procedures") && strcmp(kind, "mir_reuse")) {
            /* A new probe kind, volatile input or native execution must
             * opt in explicitly once its freshness contract is known. */
            return false;
        }
    }
    return false;
}


/* Each fact begins with 15 little-endian words and up to five NUL-terminated
 * fields. A presence mask preserves NULL versus a present empty string. */
enum { WORDS = 15, STRINGS = 5, ROW = 4 * WORDS };

/** @brief Check both source ranges and the editor ABI's kind and flag limits. */
static bool validFact(const ExtcFact *f) {
    return f->kind >= EC_INPUT && f->kind <= EC_ARGUMENT &&
           f->site.begin <= f->site.end && f->definition.begin <= f->definition.end &&
           !(f->flags & ~(uint32_t)(EC_PRIVATE | EC_MUT | EC_DECL | EC_ALIAS | EC_GENERATED));
}

/** @brief Serialize a borrowed fact or mark the snapshot unpublishable
 * when a field is invalid or the record exceeds the size limit. */
void semanticAppend(SemanticStore *s, const ExtcFact *f) {
    if (!s || s->invalid) return;
    if (!f || !validFact(f) || s->facts.len > MAX_RECORD - ROW) {
        s->invalid = true;
        return;
    }
    const char *strings[STRINGS] = {f->site.path, f->definition.path, f->name, f->detail, f->owner};
    uint32_t words[WORDS] = {
        f->kind, f->from, f->until, f->flags,
        f->site.begin, f->site.end, f->site.line, f->site.column, f->site.last,
        f->definition.begin, f->definition.end, f->definition.line, f->definition.column, f->definition.last,
        0
    };
    for (unsigned i = 0; i < STRINGS; ++i)
        if (strings[i]) words[WORDS - 1] |= 1u << i;
    unsigned char raw[ROW];
    for (unsigned i = 0; i < WORDS; ++i) put32(raw + 4 * i, words[i]);
    bufPutn(&s->facts, (const char *)raw, sizeof raw);
    for (unsigned i = 0; i < STRINGS; ++i) {
        if (!strings[i]) continue;
        size_t n = strlen(strings[i]) + 1;
        if (n > MAX_RECORD - s->facts.len) {
            s->invalid = true;
            return;
        }
        bufPutn(&s->facts, strings[i], n);
    }
}

/** @brief Decode a bounded stream of facts, validating only when emit is NULL. */
static bool decode(const unsigned char *p, size_t n, const ExtcRequest *emit) {
    const unsigned char *end = p + n;
    while (p < end) {
        if ((size_t)(end - p) < ROW) return false;
        uint32_t w[WORDS];
        for (unsigned i = 0; i < WORDS; ++i) w[i] = get32(p + 4 * i);
        p += ROW;
        uint32_t mask = w[WORDS - 1];
        if ((mask >> STRINGS) || w[0] < EC_INPUT || w[0] > EC_ARGUMENT) return false;
        const char *v[STRINGS] = {0};
        for (unsigned i = 0; i < STRINGS; ++i) {
            if (!(mask & (1u << i))) continue;
            v[i] = nextText(&p, end);
            if (!v[i]) return false;
        }
        ExtcFact f = {
            .kind = (ExtcKind)w[0], .from = w[1], .until = w[2], .flags = w[3],
            .site = {v[0], w[4], w[5], w[6], w[7], w[8]},
            .definition = {v[1], w[9], w[10], w[11], w[12], w[13]},
            .name = v[2], .detail = v[3], .owner = v[4]
        };
        if (!validFact(&f)) return false;
        if (emit) emit->emit(emit->user, &f);
    }
    return true;
}

/** @brief Check directory ownership and reject group or public write access. */
static bool privateDirectory(const char *path) {
    struct stat st;
    return !lstat(path, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
           !(st.st_mode & 0022);
}

/** @brief Read exactly n bytes, retrying interrupted reads and rejecting early EOF. */
static bool readAll(int fd, unsigned char *dest, size_t n) {
    while (n) {
        ssize_t got = read(fd, dest, n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        dest += got;
        n -= (size_t)got;
    }
    return true;
}

/** @brief Verify the record identity, digest, input probes and every fact
 * before delivering any bytes or callbacks to the request. */
bool semanticReplay(SemanticStore *s, Buf *manifest, Buf *mir) {
    if (!s || s->invalid || !privateDirectory(s->directory)) return false;
    off_t length;
    int fd = regularFile(s->path, true, &length);
    if (fd < 0) return false;
    unsigned char header[FIXED];
    if (length < FIXED + DIGEST || length > MAX_RECORD ||
        !readAll(fd, header, FIXED) || memcmp(header, MAGIC, 8) ||
        memcmp(header + 8, s->key, DIGEST)) {
        close(fd);
        return false;
    }
    uint32_t a = get32(header + FIXED - 12);
    uint32_t b = get32(header + FIXED - 8);
    uint32_t c = get32(header + FIXED - 4);
    if ((uint64_t)a + b + c + FIXED + DIGEST != (uint64_t)length) {
        close(fd);
        return false;
    }
    size_t n = (size_t)length - FIXED;
    unsigned char *data = malloc(n);
    bool ok = data && readAll(fd, data, n);
    close(fd);
    if (!ok) { free(data); return false; }

    Sha256 hash;
    unsigned char digest[DIGEST];
    sha256Init(&hash);
    sha256Update(&hash, header, sizeof header);
    sha256Update(&hash, data, n - DIGEST);
    sha256Final(&hash, digest);
    /* The first decode validates all row boundaries. A truncated last row
     * must not leak a partial result through the caller's callback. */
    ok = !memcmp(digest, data + n - DIGEST, DIGEST) &&
         validManifest(s, data, a) &&
         decode(data + a + b, c, NULL);
    if (ok) {
        if (manifest) bufPutn(manifest, (const char *)data, a);
        if (mir) bufPutn(mir, (const char *)data + a, b);
        decode(data + a + b, c, s->request);
    }
    free(data);
    return ok;
}

/** @brief Create missing directories at publication time and verify the cache root. */
static bool prepareDirectory(const char *directory) {
    if (privateDirectory(directory)) return true;
    char *path = strdup(directory);
    if (!path) return false;
    bool ok = true;
    for (char *p = path + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(path, 0700) && errno != EEXIST) { ok = false; break; }
        *p = '/';
    }
    if (ok && mkdir(path, 0700) && errno != EEXIST) ok = false;
    free(path);
    return ok && privateDirectory(directory);
}

/** @brief Write one section and add its exact bytes to the record digest. */
static bool writePart(FILE *file, Sha256 *hash, const void *bytes, size_t n) {
    if (!n) return true;
    if (fwrite(bytes, 1, n, file) != n) return false;
    sha256Update(hash, bytes, n);
    return true;
}

/** @brief Revalidate the inputs, write a complete temporary record and
 * atomically replace the cache entry only after a successful close. */
bool semanticPublish(SemanticStore *s, const Buf *manifest, const Buf *mir) {
    if (!s || s->invalid || !manifest || !manifest->data || manifest->len > MAX_RECORD ||
        (mir && (mir->len > MAX_RECORD || (mir->len && !mir->data)))) return false;
    size_t m = mir ? mir->len : 0;
    if (FIXED + manifest->len + m + s->facts.len + DIGEST > MAX_RECORD ||
        !validManifest(s, manifest->data, manifest->len) ||
        !prepareDirectory(s->directory)) return false;

    unsigned char header[FIXED];
    memcpy(header, MAGIC, 8);
    memcpy(header + 8, s->key, DIGEST);
    put32(header + FIXED - 12, (uint32_t)manifest->len);
    put32(header + FIXED - 8, (uint32_t)m);
    put32(header + FIXED - 4, (uint32_t)s->facts.len);
    char *tmp = arenaPrintf(s->facts.arena, "%s.XXXXXX", s->path);
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    FILE *file = fdopen(fd, "wb");
    bool ok = false;
    if (file) {
        Sha256 hash;
        unsigned char digest[DIGEST];
        sha256Init(&hash);
        ok = writePart(file, &hash, header, sizeof header) &&
             writePart(file, &hash, manifest->data, manifest->len) &&
             writePart(file, &hash, mir ? mir->data : NULL, m) &&
             writePart(file, &hash, s->facts.data, s->facts.len);
        sha256Final(&hash, digest);
        if (ok && fwrite(digest, 1, DIGEST, file) != DIGEST) ok = false;
        if (fclose(file)) ok = false;
        if (ok) ok = !rename(tmp, s->path);
    } else close(fd);
    if (!ok) unlink(tmp);
    return ok;
}

#endif
