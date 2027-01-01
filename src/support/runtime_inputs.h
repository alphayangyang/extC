#ifndef EXTC_RUNTIME_INPUTS_H
#define EXTC_RUNTIME_INPUTS_H

/* Shared target C for build input permissions and dependency recording.
 * Keep the checks identical across the two independently emitted runners. */

/* A short evaluation can fit between two driver samples. Linux records the
 * peak for the current image in /proc, even after an arena has been freed.
 * wait4's peak includes the compiler image inherited during fork. Only
 * evaluators emit this block, once after writing all build-time results. */
#define EXTC_CT_MEMORY_EXIT 122
#define EXTC_SOURCE_CHECK_PEAK \
    "{\n" \
    "    const char *limit = getenv(\"EXTC_COMPTIME_MEM\");\n" \
    "    long mb = limit ? strtol(limit, NULL, 10) : 0;\n" \
    "    if (mb <= 0) mb = 1024;\n" \
    "    FILE *status = fopen(\"/proc/self/status\", \"r\");\n" \
    "    if (status) {\n" \
    "        char line[256];\n" \
    "        while (fgets(line, sizeof line, status)) {\n" \
    "            if (strncmp(line, \"VmHWM:\", 6) && strncmp(line, \"VmRSS:\", 6)) continue;\n" \
    "            long kb = strtol(line + 6, NULL, 10);\n" \
    "            if (kb > 0 && (kb - 1) / 1024 >= mb) exit(%d);\n" \
    "        }\n" \
    "        fclose(status);\n" \
    "    }\n" \
    "}\n"

#define EXTC_SOURCE_MODE \
    "static int extc_ct_mode(void) {\n" \
    "    static int m = -1;\n" \
    "    if (m < 0) { const char *v = getenv(\"EXTC_COMPTIME\"); m = (v && *v == '1') ? 1 : 0; }\n" \
    "    return m;\n" \
    "}"

#define EXTC_SOURCE_ALLOWED \
    "/* --comptime-allow=time,env arrives as one comma-separated string; the tokens are\n" \
    " * matched exactly, so `time` does not match `timeout`. */\n" \
    "static int extc_ct_allowed(const char *what) {\n" \
    "    const char *a = getenv(\"EXTC_COMPTIME_ALLOW\");\n" \
    "    if (!a) return 0;\n" \
    "    size_t n = strlen(what);\n" \
    "    for (const char *p = a; *p; ) {\n" \
    "        const char *e = strchr(p, ',');\n" \
    "        size_t len = e ? (size_t)(e - p) : strlen(p);\n" \
    "        if (len == n && strncmp(p, what, n) == 0) return 1;\n" \
    "        if (!e) break;\n" \
    "        p = e + 1;\n" \
    "    }\n" \
    "    return 0;\n" \
    "}"

#define EXTC_SOURCE_FORBID(reason) \
    "EXTC_NORETURN static void extc_ct_forbid(const char *what, const char *flag) {\n" \
    reason \
    "    fprintf(stderr, \"trap: build-time code cannot %s; pass --comptime-allow=%s if the result does not depend on it\\n" \
    "\", what, flag);\n" \
    "    extc_die(1);\n" \
    "}"

#define EXTC_SOURCE_INBUILDDIR \
    "/* Whether a path a build-time program wants to write is inside its build directory. A\n" \
    " * relative path is resolved against the working directory, which the compiler sets to the\n" \
    " * evaluation directory; nothing is resolved through `..`, so a path that climbs out is\n" \
    " * refused rather than followed. */\n" \
    "extern char *getcwd(char *, size_t);\n" \
    EXTC_SOURCE_BUILD_PATH

#define EXTC_SOURCE_BUILD_PATH \
    "static int extc_ct_inBuildDir(const char *p) {\n" \
    "    const char *dir = getenv(\"EXTC_COMPTIME_BUILD_DIR\");\n" \
    "    if (!dir || !*dir) return 0;\n" \
    "    char abs[4096];\n" \
    "    if (p[0] == '/') {\n" \
    "        if (strlen(p) >= sizeof abs) return 0;\n" \
    "        strcpy(abs, p);\n" \
    "    } else {\n" \
    "        if (!getcwd(abs, sizeof abs)) return 0;\n" \
    "        size_t n = strlen(abs), m = strlen(p);\n" \
    "        if (n + 1 + m >= sizeof abs) return 0;\n" \
    "        abs[n] = '/';\n" \
    "        memcpy(abs + n + 1, p, m + 1);\n" \
    "    }\n" \
    "    size_t dl = strlen(dir);\n" \
    "    return strncmp(abs, dir, dl) == 0 && (abs[dl] == '/' || abs[dl] == 0);\n" \
    "}"

#define EXTC_SOURCE_MANIFEST \
    "/* The manifest is the compiler's record of what the evaluation touched: every read file\n" \
    " * becomes a dependency of the cached value, and every write makes the program uncacheable\n" \
    " * (the effect would not be replayed on a cache hit). */\n" \
    "static void extc_ct_manifest(const char *tag, const char *p) {\n" \
    "    const char *mf = getenv(\"EXTC_COMPTIME_MANIFEST\");\n" \
    "    if (!mf || !*mf) return;\n" \
    "    FILE *f = fopen(mf, \"a\");\n" \
    "    if (!f) return;\n" \
    "    fprintf(f, \"%s\\t%s\\n" \
    "\", tag, p);\n" \
    "    fclose(f);\n" \
    "}"

#define EXTC_SOURCE_CHECKOPEN \
    "static void extc_ct_checkOpen(const char *p, int writing) {\n" \
    "    if (!extc_ct_mode()) return;\n" \
    "    if (writing) {\n" \
    "        if (!extc_ct_inBuildDir(p)) {\n" \
    "            fprintf(stderr, \"trap: build-time code cannot write %s: a build-time evaluation writes only under its build directory\\n" \
    "\", p);\n" \
    "            extc_die(1);\n" \
    "        }\n" \
    "        extc_ct_manifest(\"W\", p);\n" \
    "    } else {\n" \
    "        extc_ct_manifest(\"R\", p);\n" \
    "    }\n" \
    "}"

#define EXTC_SOURCE_NOTEOPEN \
    "/* A failed open under a build says which path failed; the trap that follows names only the\n" \
    " * source position, and the path is what the author needs to fix. */\n" \
    "static void extc_ct_noteOpen(const char *p, int writing) {\n" \
    "    if (!extc_ct_mode()) return;\n" \
    "    fprintf(stderr, \"extc: the build-time evaluation cannot %s %s\\n" \
    "\", writing ? \"write\" : \"open\", p);\n" \
    "}"

#endif
