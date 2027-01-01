#define _POSIX_C_SOURCE 200809L
#include "driver.h"
#include "forge_record.h"
#include "host.h"
#include "sha256.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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
bool appendPkgConfig(Arena *a, Vec *args, const char *name) {
    forgeEvent("volatile", "pkg-config");
    char *argv[] = { (char *)"pkg-config", (char *)"--cflags", (char *)"--libs",
                     (char *)name, NULL };
    Buf out;
    bufInit(&out, a);
    int rc = driverCapture(argv, &out);
    if (rc != 0) {
        fprintf(stderr, "extc: `pkg-config --cflags --libs %s` failed (exit %d)\n", name, rc);
        return false;
    }
    /* pkg-config prints shell-quoted words. Decode their boundaries in
     * place, without running a shell or expanding environment variables. */
    char *s = bufCstr(&out);
    while (*s) {
        while (isspace((unsigned char)*s)) ++s;
        if (!*s) break;
        char *word = s, *dst = s;
        char quote = 0;
        while (*s && (quote || !isspace((unsigned char)*s))) {
            char c = *s++;
            if (c == quote) {
                quote = 0;
            } else if (!quote && (c == '"' || c == '\'')) {
                quote = c;
            } else if (c == '\\' && quote != '\'') {
                if (!*s) {
                    fprintf(stderr, "extc: incomplete escape from pkg-config for %s\n", name);
                    return false;
                }
                if (quote && !strchr("\"$\\`\n", *s)) *dst++ = '\\';
                if (*s != '\n') *dst++ = *s;
                ++s;
            } else {
                *dst++ = c;
            }
        }
        if (quote) {
            fprintf(stderr, "extc: unterminated quote from pkg-config for %s\n", name);
            return false;
        }
        if (*s) ++s;
        *dst = 0;
        *(char **)vecPush(args) = word;
    }
    return true;
}

/** @brief Keep sidecar coordinates separate from the importing module's buffer. */
static bool linkError(Ctx *module, const char *path, const char *text, size_t len,
                      size_t at, size_t width, const char *message) {
    Ctx ctx;
    ctxInit(&ctx, module->arena, path, text ? text : "", len);
    ctx.editor = module->editor;
    ctxReport(&ctx, (Diag){.category="module", .code="E0508", .msg=message,
                         .span={(uint32_t)at, (uint32_t)(at+width)}});
    ctxFlushErrors(&ctx);
    return false;
}

/** @brief Compute the content identity of one native module component. */
static void componentId(const char *bytes, size_t len, char hex[65]) {
    Sha256 h;
    unsigned char digest[32];
    sha256Init(&h);
    sha256Update(&h, bytes, len);
    sha256Final(&h, digest);
    sha256Hex(digest, hex);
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
bool loadModuleLinks(Arena *a, Vec *ctxs, Vec *args, Vec *libNames, Vec *pkgNames, const char *host) {
    for (size_t i = 0; i < vecLen(ctxs); i++) {
        Ctx *mc = *(Ctx **)vecAt(ctxs, i);
        if (!mc || !mc->path) continue;
        size_t len = strlen(mc->path);
        if (len > 5 && strcmp(mc->path + len - 5, ".extc") == 0) len -= 5;
        const char *linkPath = arenaPrintf(a, "%.*s.link", (int)len, mc->path);
        bool native = !strncmp(mc->src, "// extc-native-v1\n", sizeof("// extc-native-v1\n") - 1) ||
                      !strncmp(mc->src, "!extc-native-v2\n", sizeof("!extc-native-v2\n") - 1);
        if (access(linkPath, R_OK) != 0) {
            forgeEvent("absent", linkPath);
            if (native) return linkError(mc, linkPath, NULL, 0, 0, 0, "missing native module manifest");
            continue;
        }

        size_t n = 0;
        char *text = readWholeFile(a, linkPath, &n);
        if (text) forgeSource(linkPath, text, n);
        if (!text) return linkError(mc, linkPath, NULL, 0, 0, 0, "cannot read module link requirements");
        if (native) {
            if (!host) return linkError(mc, linkPath, text, n, 0, 0, "native modules require a local host build");
            bool archive = n >= 11 && !memcmp(text, "archive-v1 ", 11);
            const char *obj = arenaPrintf(a, "%.*s.%s", (int)len, mc->path, archive ? "a" : "o");
            size_t count = 0;
            char *data = readWholeFile(a, obj, &count);
            if (!data || !count) return linkError(mc, linkPath, text, n, 0, 0, "missing native module object");
            forgeSource(obj, data, count);
            char api[65], code[65];
            componentId(mc->src, mc->srcLen, api);
            componentId(data, count, code);
            const char *expected = arenaPrintf(a, "%s %s %s %s\n",
                                               archive ? "archive-v1" : "native-v1", host, api, code);
            if (strlen(expected) != n || memcmp(expected, text, n))
                return linkError(mc, linkPath, text, n, 0, n, "stale native module target, interface or object");
            *(const char **)vecPush(args) = *obj == '-' || *obj == '@' ? arenaPrintf(a, "./%s", obj) : obj;
            continue;
        }
        /* Tokenization is destructive. Keep the original bytes for UTF-16 and byte spans. */
        char *copy = arenaStrndup(a, text, n);
        char *p = copy;
        while (*p) {
            char *line = p;
            while (*p && *p != '\n') p++;
            if (*p == '\n') *p++ = 0;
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
            size_t at = (size_t)(line - copy), width = strlen(line);
            if (strcmp(line, "lib") == 0) {
                if (!*arg) return linkError(mc, linkPath, text, n, at, width, "`lib` needs a name");
                for (const char *c = arg; *c; c++) {
                    if (isalnum((unsigned char)*c) || *c == '_' || *c == '.' || *c == '+'
                        || *c == '-' || *c == ':') continue;
                    return linkError(mc, linkPath, text, n, (size_t)(arg-copy), strlen(arg),
                        arenaPrintf(a, "bad library name `%s` (letters, digits, `_ . + - :` only)", arg));
                }
                *(char **)vecPush(args) = arenaPrintf(a, "-l%s", arg);
                *(const char **)vecPush(libNames) = arg;
            } else if (strcmp(line, "pkgconfig") == 0) {
                if (!*arg) return linkError(mc, linkPath, text, n, at, width, "`pkgconfig` needs a package name");
                if (!appendPkgConfig(a, args, arg))
                    return linkError(mc, linkPath, text, n, (size_t)(arg-copy), strlen(arg),
                                     arenaPrintf(a, "cannot load pkg-config flags for `%s`", arg));
                *(const char **)vecPush(pkgNames) = arg;
            } else if (strcmp(line, "ccflag") == 0) {
                if (!*arg) return linkError(mc, linkPath, text, n, at, width, "`ccflag` needs a flag");
                *(char **)vecPush(args) = arg;
            } else {
                return linkError(mc, linkPath, text, n, at, width,
                    arenaPrintf(a, "unknown directive `%s` (expected `lib`, `pkgconfig` or `ccflag`)", line));
            }
        }
    }
    return true;
}
