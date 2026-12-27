/**
 * @file project.c
 * @brief Resolve the input for a project directory, before loading any modules.
 */
#include "driver.h"
#include "host_path.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/** @brief Test whether an entry candidate denotes a regular file. */
static bool sourceFile(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/** @brief Skip horizontal space and the CR in a CRLF-terminated line. */
static char *space(char *s) {
    return s + strspn(s, " \t\r");
}

/** @brief Match one complete bare or quoted TOML name, without matching prefixes. */
static char *key(char *s, const char *name) {
    size_t n = strlen(name);
    char quote = (*s == '"' || *s == '\'') ? *s++ : 0;
    if (strncmp(s, name, n)) return NULL;
    s += n;
    if (quote) {
        if (*s++ != quote) return NULL;
    } else if (*s && !strchr(" \t\r]=.#", *s)) {
        return NULL;
    }
    return space(s);
}

/** @brief Skip multiline values before interpreting table names in other settings. */
static char *nextSetting(char *s, size_t *line) {
    char quote = 0;
    size_t depth = 0;
    bool multi = false;
    while (*s) {
        char c = *s++;
        if (c == '\n') {
            ++*line;
            if (!depth && !multi) {
                s[-1] = 0;
                break;
            }
        } else if (quote) {
            if (quote == '"' && c == '\\' && *s && *s != '\n') ++s;
            else if (c == quote && (!multi || (s[0] == quote && s[1] == quote))) {
                if (multi) s += 2;
                quote = 0;
                multi = false;
            }
        } else if (c == '#') {
            s += strcspn(s, "\n");
        } else if (c == '"' || c == '\'') {
            quote = c;
            multi = s[0] == quote && s[1] == quote;
            if (multi) s += 2;
        } else if (c == '[' || c == '{') ++depth;
        else if ((c == ']' || c == '}') && depth) --depth;
    }
    return s;
}

/** @brief Read a literal path or a basic path with escaped backslashes and double quotes. */
static const char *entryValue(char *s) {
    if (*s != '=') return NULL;
    s = space(s + 1);
    char quote = *s++;
    if (quote != '"' && quote != '\'') return NULL;
    char *start = s, *out = s;
    while (*s && *s != quote) {
        if (quote == '"' && *s == '\\') {
            ++s;
            if (*s != '\\' && *s != '"') return NULL;
        }
        *out++ = *s++;
    }
    if (*s != quote || out == start) return NULL;
    char *end = space(s + 1);
    if (*end && *end != '#') return NULL;
    *out = 0;
    return start;
}

/**
 * @brief Read the single-line build.entry subset shared with the package tool.
 *
 * The driver never resolves dependencies or writes to the project. A missing
 * setting permits conventional discovery. An invalid explicit choice does not.
 */
static bool manifestEntry(Arena *a, const char *dir, const char **entry) {
    const char *path = arenaPrintf(a, "%s/packages.toml", dir);
    size_t len;
    char *src = readWholeFile(a, path, &len);
    if (!src) {
        if (errno == ENOENT) return true;
        fprintf(stderr, "extc: cannot read %s\n", path);
        return false;
    }
    if (memchr(src, 0, len)) {
        fprintf(stderr, "extc: %s: expected a text manifest\n", path);
        return false;
    }
    bool root = true, build = false;
    size_t nextLine = 1, declared = 0;
    while (*src) {
        size_t line = nextLine;
        char *s = space(src);
        src = nextSetting(src, &nextLine);
        if (*s == '[') {
            root = false;
            char *name = key(space(s + 1), "build");
            build = name && *name == ']';
            char *end = build ? space(name + 1) : NULL;
            if (name && *name != '.' && (!end || (*end && *end != '#'))) {
                fprintf(stderr, "extc: %s:%zu: malformed [build] table\n", path, line);
                return false;
            }
            continue;
        }
        if (root) {
            char *name = key(s, "build");
            if (!name || *name != '.') continue;
            s = space(name + 1);
        } else if (!build) continue;
        char *value = key(s, "entry");
        if (!value) continue;
        if (declared) {
            fprintf(stderr, "extc: %s:%zu: duplicate [build] entry (first on line %zu)\n",
                    path, line, declared);
            return false;
        }
        const char *file = entryValue(value);
        if (!file) {
            fprintf(stderr, "extc: %s:%zu: expected entry = \"path/to/file.extc\" in [build]\n",
                    path, line);
            return false;
        }
        *entry = hostAbsolute(file) ? file : arenaPrintf(a, "%s/%s", dir, file);
        declared = line;
    }
    if (*entry && !sourceFile(*entry)) {
        fprintf(stderr, "extc: %s:%zu: [build] entry '%s' is not a file\n", path, declared, *entry);
        return false;
    }
    return true;
}

/** @brief Order the suggested source files independently of directory enumeration order. */
static int compareSources(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/** @brief Choose a manifest entry, a conventional main, or a sole top-level file. */
const char *findProjectEntry(Arena *a, const char *dir) {
    const char *entry = NULL;
    if (!manifestEntry(a, dir, &entry)) return NULL;
    if (entry) return entry;

    static const char *const candidates[] = { "src/main.extc", "main.extc" };
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        const char *p = arenaPrintf(a, "%s/%s", dir, candidates[i]);
        if (sourceFile(p)) return p;
    }

    Vec files;
    vecInit(&files, a, sizeof(const char *));
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            size_t n = strlen(e->d_name);
            if (n < 6 || strcmp(e->d_name + n - 5, ".extc")) continue;
            const char *path = arenaPrintf(a, "%s/%s", dir, e->d_name);
            if (sourceFile(path)) *(const char **)vecPush(&files) = path;
        }
        closedir(d);
    }
    if (files.len == 1) return *(const char **)vecAt(&files, 0);
    fprintf(stderr, "extc: no entry file below '%s'\n", dir);
    fprintf(stderr, "  looked for [build] entry in %s/packages.toml, %s/src/main.extc, "
                    "%s/main.extc, and a single .extc file\n", dir, dir, dir);
    if (files.len) {
        qsort(files.data, files.len, sizeof(const char *), compareSources);
        fprintf(stderr, "  several sources; say which one:");
        size_t skip = !strcmp(dir, ".") ? 2 : 0;
        for (size_t i = 0; i < files.len && i < 8; ++i)
            fprintf(stderr, " %s", *(const char **)vecAt(&files, i) + skip);
        fprintf(stderr, "%s\n  e.g. `extc run %s`\n", files.len > 8 ? " ..." : "",
                *(const char **)vecAt(&files, 0) + skip);
    }
    return NULL;
}
