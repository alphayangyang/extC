#define _POSIX_C_SOURCE 200809L
#include "driver.h"
#include "host.h"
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
bool loadModuleLinks(Arena *a, Vec *ctxs, Vec *args, Vec *libNames, Vec *pkgNames) {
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
