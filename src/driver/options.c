#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "driver.h"
#include "host.h"
#include "version.h"
#include <stdio.h>
#include <string.h>

/** @brief Read build metadata only for an explicit development version query.
 * The working directory and its Git checkout have no bearing on the result. */
void driverPrintVersion(FILE *out, const char *argv0) {
    fputs(EXTC_VERSION, out);
    const char *slash = hostLastSlash(argv0);
    const char *name = slash ? slash + 1 : argv0;
    if (strcmp(name, "extc-dev") && strcmp(name, "extc-dev.exe")) return;
    char path[4096];
    int n = hostExecutable(path, sizeof path);
    if (n <= 0 || (size_t)n > sizeof path - sizeof ".revision") return;
    path[n] = 0;
#ifdef __APPLE__
    char *resolved = realpath(path, NULL);
    if (!resolved) return;
    n = snprintf(path, sizeof path, "%s", resolved);
    free(resolved);
    if (n <= 0 || (size_t)n > sizeof path - sizeof ".revision") return;
#endif
    memcpy(path + n, ".revision", sizeof ".revision");
    FILE *file = hostOpen(path, "rb");
    if (!file) return;
    char revision[66];
    size_t len = fread(revision, 1, sizeof revision, file);
    fclose(file);
    if (len < 9 || len > 65 || revision[len - 1] != '\n') return;
    revision[--len] = 0;
    if (strspn(revision, "0123456789abcdef") == len)
        fprintf(out, "-dev+%s", revision);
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
void usage(const char *argv0) {
    fputs("extC compiler ", stderr);
    driverPrintVersion(stderr, argv0);
    fprintf(stderr,
        "\n\n"
        "usage: %s [options] <file.extc>\n"
        "       %s run [<file.extc> | <dir>] [-- <program arguments>]\n"
        "       %s build [<file.extc> | <dir>] [options]\n"
        "\n"
        "Project commands (Forge protocol 1)\n"
        "  new, add, lock, fetch, vendor      create a project and manage dependencies\n"
        "  pack                               make a source archive from the files in extpkg.toml\n"
        "  abi                                export a resource ABI and extC/C++/Rust bindings (native Forge)\n"
        "  bind                               inspect C headers or generate a binding contract\n"
        "  check, build, run, test, bench     operate on project entries\n"
        "  query                              inspect semantic facts, e.g. query callers\n"
        "  serve                              process local build/check/query JSON lines\n"
        "  Use --help after a command for its options. Use --forge for an explicit file,\n"
        "  --graph for concrete host/target dependencies, --why to explain rebuilds,\n"
        "  --json for build/check/query reports, --fresh to\n"
        "  recompute, --offline and --locked for pinned inputs, --units N for LLVM splits.\n"
        "  build/run select project mode for directories containing packages.toml.\n"
        "  build/run --manifest forge.toml [--target NAME] selects a mixed-language graph.\n"
        "  Direct --build and --run keep the compiler interface without Python.\n"
        "Without an entry setting, try src/main.extc, main.extc, then a sole top-level\n"
        ".extc file. An explicit file always wins. Everything after -- goes to the\n"
        "program, so `extc run -- -m demo x` runs the `@module` entry `demo`.\n"
        "\n"
        "options:\n"
        "  --version, -V    print the compiler version, target and how it finds the library\n"
        "  -o <file>        write the generated C to this file (default: stdout)\n"
        "  --run            write generated C to build/<name>.c, compile it, run it\n"
        "                   (`extc run file.extc` is the same mode; it also discovers the entry file\n"
        "                   and passes arguments after `--` to the program)\n"
        "                   -o also saves a copy of the generated C at the requested path\n"
        "                   (uses $CC, default `cc`; creates ./build/ in the CWD)\n"
        "  --build          same, but stop before running: the binary is `-o <file>` if\n"
        "                   given, otherwise build/<name> (this is what a package's build\n"
        "                   step wants: link flags from <module>.link, no execution)\n"
        "                   (`extc build file.extc` is the same mode)\n"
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
        "                   -l, -L, --ccflag and --pkg-config keep command-line order\n"
        "  -O0 .. -O3       optimisation level for the generated C (default: -O2)\n"
        "  -march=native    allow host-specific instructions (faster, less portable)\n", argv0, argv0, argv0);
    fputs(
        "  --dump-tokens    lex only; print the token table\n"
        "  --dump-effects   print each function's effect summary (Addr/Cont, arena rule)\n"
        "  --native-contract=FILE  trust a process ABI for this build (repeatable)\n"
        "  -fallow-c        allow `inline_c { }` outside the standard library (for fixtures)\n"

        "  --emit-mir-c     emit typed MIR as standalone C on stdout\n"
        "  --dump-mir-host  print target service requirements after MIR optimization\n"
        "  --freestanding   emit MIR C for an independent host without a hosted C library\n"
        "  --dump-mir-gc-plan  verify and print GC plan\n"
        "  --dump-mir       print checked MIR including direct dependencies and retention paths, then stop\n"
        "  --dump-c-bodies  print all checked inline C bodies and file-level C blocks\n"
        "  --no-line-map    do not emit `#line` directives (default: emit them)\n"
        "  --remap-path-prefix FROM=TO\n"
        "                   replace a source path prefix in generated C and runtime errors\n"
        "                   (repeatable, last matching directory or file wins)\n"
        "  --no-fuse        keep adjacent element loops separate\n",
        stderr);
    /* Keep each help literal below the 4095-byte minimum supported by ISO C. */
    fputs(
        "  --target-cc <path>  C compiler for target layout and product (default $CC)\n"
        "  --host-cc <path>    native compiler for MIR build-time evaluation\n"
        "  --host-ccflag <arg> append one argument for value evaluation (repeatable)\n"
        "                   These options and --freestanding keep --ccflag, libraries\n"
        "                   and module flags on the target side. --freestanding --build\n"
        "                   writes a single object to -o or build/<name>.o without linking.\n",
        stderr);
    fputs(
        "  --diagnostics-report  print one JSON verification report (--check-only, --build or -o)\n"
        "  --diagnostics-json  print diagnostics as one JSON object per line (for editors)\n"
        "  --symbols-json   print this file's declarations as JSON; does not generate C\n"
        "  --module-index   check a source module and report declaration and ABI facts as JSON\n"
        "  --module-ast     encode a relocatable standard library syntax tree\n"
        "  --module-tape    encode a lexical image for SDK publication\n"
        "  --module-lexemes report token spans of checked imports for staged publication\n"
        "  --module-data    publish checked integer array constants for direct import\n"
        "  --check-only     stop after semantic and MIR checks; value-level evaluation\n"
        "                   and C emission remain unverified\n"
        "  --source-stdin   read the source from stdin, keeping the named path as its identity\n"
        "  --workspace-stdin  read unsaved path/source pairs (each NUL terminated) for\n"
        "                   --check-only or --symbols-json; include the named file. With\n"
        "                   --diagnostics-json, also report searched paths and imports\n"
        "\n", stderr);
    fprintf(stderr,
        "  --backend=mir    select the MIR backend (default)\n"
        "  --backend=readable-c  export named C11 from the validated MIR program\n"
        "                      Overrides EXTC_BACKEND for checks, emission, run, build and bundle.\n\n"
        "\n");
    fputs(
        "Shared semantic snapshots (saved files on POSIX)\n"
        "  EXTC_SEMANTIC_DIR=DIR    use an absolute directory to share checked facts across\n"
        "                           builds, queries and editor requests (off by default)\n"
        "  EXTC_SEMANTIC_TRACE=1    report snapshot hits, publications and bypasses\n"
        "\n"
        "Internal Forge settings (set by the build driver)\n"
        "  EXTC_FORGE_PROCEDURES=FILE  read and update the procedure checking snapshot\n"
        "  EXTC_FORGE_LOWER=FILE       read and update the MIR lowering snapshot\n"
        "  EXTC_FORGE_MIR=FILE         read and update the MIR analysis snapshot\n"
        "  EXTC_FORGE_GRAPH=1          record host and target dependency graphs for --graph\n"
        "  EXTC_FORGE_DIAGNOSTICS=1    include the source report in a Forge plan\n"
        "  EXTC_FORGE_PARTITIONED=1    prepare eligible target code for --units splitting\n"
        "\n", stderr);
    /* Split here, not for style: one concatenated literal over 4095 bytes is longer than
     * ISO C99 requires a compiler to support, and gcc says so with -Woverlength-strings.
     * The second half has no `%s`, so it is a plain one-argument fprintf. */
    fprintf(stderr,
        "  EXTC_MIR_GC_BASELINE=1  disable GC tier refinement for comparison\n"
        "  EXTC_MIR_GC_T1=0|1      choose event counting only where proven eligible\n"
        "  EXTC_MIR_GC_MODEL=1     use the collector model for differential tests\n"
        "debug switches -- diagnostics only, **except the marked below**:\n"
        "  EXTC_DBG_QN=1        trace how a qualified name (a::b::c) is parsed/resolved\n"
        "  EXTC_DBG_M=1         print the per-module renamed-declaration counts\n"
        "  EXTC_DBG_IMPL=1      print each `impl` block and the type it attaches to\n"
        "  EXTC_DBG_OWNER=1     report each result slot first reached from another body\n"
        "  EXTC_DUMP_EFFECTS=1  print each function's effect summary\n"
        "\n");

    /* The build-time switches are their own table: one fprintf kept out of the table above, so
     * that neither literal has to cross the 4095-character floor every C compiler must support. */
    fprintf(stderr,
        "  EXTC_HOST_CC=path  C compiler for MIR build-time evaluation (defaults to CC)\n"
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
        "                       overwrite each other. Default `build`.\n"

        "\n"
        "  -h, --help       show this help\n");
    /* These further diagnostic switches are printed **separately** from the big table
     * above: one independent fprintf keeps them out of that table's layout. */
    fprintf(stderr,
        "  EXTC_RC_TIME=1       diagnostic only: the generated program counts how often each\n"
        "                       reclamation component is called and prints the tally to stderr.\n"
        "  EXTC_RC_PALLOC=1     diagnostic only: emit the per-allocation pause aggregation block, so a\n"
        "                       generated program reports the p50/p99/p99.9/max of the collector time\n"
        "                       one allocation request pays.\n"
        "                       Default off: the block is not emitted and the product is byte-identical.\n"
        "  EXTC_RC_PAUSE=1      diagnostic only: the generated program times every real sweep (one\n"
        "                       clock read before and after) and prints max/total/collects at exit.\n"
        "                       Uses a monotonic clock when the platform exposes one, else ISO C\n"
        "                       clock() (CPU time). See prototype/reclaim/sim.c for the method.\n");
}

/**
 * @brief Read the value of a `--flag value` or `--flag=value` option.
 *
 * Both spellings are accepted everywhere, so a build script can use whichever it likes; the
 * `--flag=` form cannot swallow the next argument, which is what keeps a missing value from
 * being read as the input file.
 *
 * @param arg   The argument being examined (`argv[i]`).
 * @param name  The option name including its leading `--`.
 * @param i     Index of the argument; advanced when the value is the next argument.
 * @param argc  Argument count.
 * @param argv  Argument vector.
 * @return      The value, or NULL when the option has none (the caller reports it).
 */
const char *optValue(const char *arg, const char *name, int *i, int argc, char **argv) {
    size_t n = strlen(name);
    if (strncmp(arg, name, n) != 0) return NULL;
    if (arg[n] == '=') return arg[n + 1] ? arg + n + 1 : NULL;
    if (arg[n] != '\0') return NULL;   /* a longer option that starts the same way */
    if (*i + 1 >= argc) return NULL;
    (*i)++;
    return argv[*i];
}
