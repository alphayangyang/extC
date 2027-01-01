/** @file native_tools.inc
 * @brief Per-invocation C toolchains. A layout probe compiles one translation
 * unit for the target. A selector or value evaluator runs on the host.
 */
typedef struct NativeTools {
    const char *target, *host;
    Vec hostFlags;     /* explicit arguments for value evaluation only */
    Vec compileFlags;  /* target options, excluding final link inputs */
    Vec machineFlags;  /* options needed by the compiler's -dumpmachine query */
    bool split;
} NativeTools;

static void appendArguments(Vec *args, Vec *from) {
    for (size_t i = 0; i < from->len; ++i)
        *(char **)vecPush(args) = *(char **)vecAt(from, i);
}

static bool targetArgument(const char *s) {
    return !strcmp(s, "-target") || !strcmp(s, "--target") ||
           !strncmp(s, "--target=", 9) || !strncmp(s, "-target=", 8);
}

/* These options consume the following argument even when it looks like a
 * file or another switch. Do not turn a shim source into a probe input. */
static bool takesOperand(const char *s) {
    static const char *const pairs[] = {
        "-I", "-D", "-U", "-B", "-isystem", "-isysroot", "--sysroot", "-iquote",
        "-idirafter", "-include", "-imacros", "-iprefix", "-iwithprefix",
        "-iwithprefixbefore", "-include-pch", "-target", "--target", "-arch",
        "-resource-dir", "-Xclang", "-Xpreprocessor", "-Xassembler", "-Xlinker",
        "--gcc-toolchain", "-gcc-toolchain", "-F", "-iframework", "-framework",
        "-L", "-l", "-T", "-u", "-z", "-x", "-o", "-MF", "-MT", "-MQ", "-MJ",
    };
    for (size_t i = 0; i < sizeof pairs / sizeof *pairs; ++i)
        if (!strcmp(s, pairs[i])) return true;
    return false;
}

/* Keep the compile-side target options from the ordered command and module
 * flags. In particular, never run a linker, choose its output, or feed
 * multiple source files to a single-object invocation. */
static bool targetFlags(NativeTools *tools, Vec *from) {
    for (size_t i = 0; i < from->len; ++i) {
        char *s = *(char **)vecAt(from, i);
        if (s[0] != '-') continue;
        char *operand = NULL;
        if (takesOperand(s)) {
            if (++i == from->len) {
                fprintf(stderr, "extc: target option %s needs an argument\n", s);
                return false;
            }
            operand = *(char **)vecAt(from, i);
        }
        if (!strncmp(s, "-l", 2) || !strncmp(s, "-L", 2) || !strncmp(s, "-Wl,", 4) ||
            !strcmp(s, "-Xlinker") || !strcmp(s, "-framework") || !strcmp(s, "-T") ||
            !strcmp(s, "-u") || !strcmp(s, "-z") || !strcmp(s, "-shared") ||
            !strcmp(s, "-static") || !strcmp(s, "-pie") || !strcmp(s, "-no-pie") ||
            !strcmp(s, "-nostdlib") || !strcmp(s, "-nodefaultlibs") || !strcmp(s, "-nostartfiles") ||
            !strncmp(s, "-fuse-ld=", 9) || !strcmp(s, "-x") || !strncmp(s, "-o", 2) ||
            !strncmp(s, "-M", 2) || !strcmp(s, "-c") || !strcmp(s, "-S") ||
            !strcmp(s, "-E") || !strcmp(s, "-fsyntax-only")) continue;
        if (targetArgument(s) || !strcmp(s, "-arch")) {
            tools->split = true;
            *(char **)vecPush(&tools->machineFlags) = s;
            if (operand) *(char **)vecPush(&tools->machineFlags) = operand;
        }
        *(char **)vecPush(&tools->compileFlags) = s;
        if (operand) *(char **)vecPush(&tools->compileFlags) = operand;
    }
    return true;
}

static void selectCompilers(NativeTools *tools, bool freestanding) {
    const char *cc = getenv("CC"), *host = getenv("EXTC_HOST_CC");
    if (!cc || !*cc) cc = "cc";
    tools->split = tools->target || tools->host || tools->hostFlags.len || freestanding;
    if (!tools->host) {
        /* With --target-cc the normal CC remains native. If CC itself is
         * the bare-metal toolchain, evaluate using the local cc instead. */
        tools->host = host && *host ? host : (freestanding && !tools->target ? "cc" : cc);
    }
    if (!tools->target) tools->target = cc;
    if (strcmp(tools->target, tools->host)) tools->split = true;
}
