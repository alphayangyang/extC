#include "profile.h"
#include "driver.h"
#include "version.h"
#include <stdio.h>
#include <string.h>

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
    fprintf(stderr,
        "extC compiler " EXTC_VERSION "\n"
        "\n"
        "usage: %s [options] <file.extc>\n"
        "       %s run [<file.extc> | <dir>] [-- <program arguments>]\n"
        "       %s build [<file.extc> | <dir>] [options]\n"
        "\n"
        "`run` and `build` are the `--run` and `--build` modes without the flags: with no\n"
        "file they load [build] entry from packages.toml in the current directory.\n"
        "Without an entry setting, try src/main.extc, main.extc, then a sole top-level\n"
        ".extc file. An explicit file always wins. Everything after -- goes to the\n"
        "program, so `extc run -- -m demo x` runs the `@module` entry `demo`.\n"
        "\n"
        "options:\n"
        "  --version, -V    print the compiler version, target and how it finds the library\n"
        "  -o <file>        write the generated C to this file (default: stdout)\n"
        "  --run            write generated C to build/<name>.c, compile it, run it\n"
        "                   (`extc run` is the same mode; it also discovers the entry file\n"
        "                   and passes arguments after `--` to the program)\n"
        "                   -o also saves a copy of the generated C at the requested path\n"
        "                   (uses $CC, default `" EXTC_DEFAULT_CC "`; creates ./build/ in the CWD)\n"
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
        "                   -l, -L, --ccflag and --pkg-config keep command-line order\n"
        "  -O0 .. -O3       optimisation level for the generated C (default: -O2)\n"
        "  -march=native    allow host-specific instructions (faster, less portable)\n"
        "  --dump-tokens    lex only; print the token table\n"
        "  --dump-effects   print each function's effect summary (Addr/Cont, arena rule)\n"
        "  -fallow-c        allow `inline_c { }` outside the standard library (for fixtures)\n"
#if EXTC_WITH_LEGACY
        "  --rc-group=N     emit the group-certificate prototype (N=0 baseline, 1 metadata,\n"
        "                   2 skipping, 3 container, 4 container plus a per-group round number)\n"
#endif

#if EXTC_WITH_MIR
        "  --emit-mir-c     emit typed MIR as standalone C on stdout\n"
        "  --dump-mir-gc-plan  verify and print GC plan\n"
        "  --dump-mir       print checked MIR including direct dependencies and retention paths, then stop\n"
#endif
#if EXTC_WITH_LEGACY
        "  --dump-c-bodies  print every C body and file-level C block, for the inline C gate\n"
#endif
        "  --no-line-map    do not emit `#line` directives (default: emit them)\n"
        "  --remap-path-prefix FROM=TO\n"
        "                   replace a source path prefix in generated C and runtime errors\n"
        "                   (repeatable, last matching directory or file wins)\n"
        "  --no-fuse        keep adjacent element loops separate\n",
        argv0, argv0, argv0);
    /* Keep each help literal below the 4095-byte minimum supported by ISO C. */
    fputs(
        "  --diagnostics-json  print diagnostics as one JSON object per line (for editors)\n"
        "  --symbols-json   print this file's declarations as JSON; does not generate C\n"
        "  --check-only     stop after type checking; does not generate C, except that a\n"
        "                   unit starting a task also runs the code-generation task gates\n"
        "  --source-stdin   read the source from stdin, keeping the named path as its identity\n"
        "  --workspace-stdin  read unsaved path/source pairs (each NUL terminated) for\n"
        "                   --check-only or --symbols-json; include the named file. With\n"
        "                   --diagnostics-json, also report searched paths and imports\n"
        "\n", stderr);
    fprintf(stderr,
#if EXTC_WITH_LEGACY && EXTC_WITH_MIR
        "  --dump-mir-compare  include Legacy placement for comparison\n"
#endif
#if EXTC_WITH_MIR && EXTC_WITH_LEGACY
        "  --backend=mir|legacy  default mir, no automatic fallback. classic aliases legacy.\n"
#elif EXTC_WITH_MIR
        "  --backend=mir    MIR-only compiler\n"
#else
        "  --backend=legacy Legacy-only compiler\n"
#endif
        "                      Overrides EXTC_BACKEND for checks, emission, run, build and bundle.\n\n"
#if EXTC_WITH_LEGACY
        "calibrated collector model (--backend=legacy, no OS-level limits):\n"
        "  --contract-mem <size>  target resident bytes (512KiB, 7MB, 7000000, 1GiB).\n"
        "                   Linux reserves startup RSS when available. Later native\n"
        "                   allocations and residency changes can exceed this target.\n"
        "  --contract-pause <dur>  target one modeled collector step (5us,\n"
        "                   200ns, 5000000ps); picks the batch b* the budget buys\n"
        "  --contract-live <size>  the live set the program is contracted to hold; defaults\n"
        "                   to --contract-mem/3, and is required without --contract-mem\n"
        "  --contract-enforce  close a round that would cross the contract's admission cap\n"
        "                   instead of admitting past it (EXTC_RC_ROUND_CAP_ENFORCE=1)\n"
        "  --explain-contract  print the calibration, P(1), M_min and the corner to stderr\n"
        "  --contract-calib <file>  read the hardware constants from a `key=value` profile\n"
        "                   instead of the built-in calibration\n"
#endif
        "\n");
    /* Split here, not for style: one concatenated literal over 4095 bytes is longer than
     * ISO C99 requires a compiler to support, and gcc says so with -Woverlength-strings.
     * The second half has no `%s`, so it is a plain one-argument fprintf. */
    fprintf(stderr,
#if EXTC_WITH_MIR
        "  EXTC_MIR_GC_BASELINE=1  disable GC tier refinement for comparison\n"
        "  EXTC_MIR_GC_T1=0|1      choose event counting only where proven eligible\n"
        "  EXTC_MIR_GC_MODEL=1     use the collector model for differential tests\n"
#endif
        "debug switches -- diagnostics only, **except the marked below**:\n"
        "  EXTC_DBG_ARENA=1     check the arena level the checker computed vs codegen\n"
        "  EXTC_DBG_QN=1        trace how a qualified name (a::b::c) is parsed/resolved\n"
        "  EXTC_DBG_M=1         print the per-module renamed-declaration counts\n"
        "  EXTC_DBG_IMPL=1      print each `impl` block and the type it attaches to\n"
        "  EXTC_DBG_HOME=1      print each function's home/zone flags and its arena sites\n"
        "  EXTC_DBG_OWNER=1     report each result slot first reached from another body\n"
        "  EXTC_DBG_RCCOST=1    print each region's rc site census (reference stores / allocations /\n"
        "                       max root-table slots, split by \"inside a loop\")\n"
        "  EXTC_DBG_NO_ROOT_PRUNE=1  keep every local in the root table (the A/B side of the\n"
        "                       liveness pruning; same product, different root count)\n"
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
        "  EXTC_RC_PALLOC=1     diagnostic only: emit the per-allocation pause aggregation block, so a\n"
        "                       generated program reports the p50/p99/p99.9/max of the collector time\n"
        "                       one allocation request pays.\n"
        "                       Default off: the block is not emitted and the product is byte-identical.\n"
        "  EXTC_FORCE_TIER=2    diagnostic only: keep the reclamation runtime in every unit that has a\n"
        "                       governed allocation point -- skip the idle pruning (T0) and the\n"
        "                       event-tier promotion (T1), so a shape runs in the sweep tier\n"
        "                       regardless of what the idle and acyclicity decisions would pick.\n"
        "                       **CHANGES THE OUTPUT**.\n"
        "  EXTC_NO_TYPE_ACYCLIC=1\n"
        "                       diagnostic only: do not build the type graph, so the reference-slot\n"
        "                       store rule loses criterion (v) -- 'the written type cannot reach the\n"
        "                       host type, so the store cannot close a cycle'. This is the\n"
        "                       pre-Feature-2 acceptance exactly. **CHANGES THE OUTPUT** (units fall\n"
        "                       back to the sweep tier).\n");
    /* Split here, not for style: the switch block above sits just under the 4095 bytes ISO C
     * requires a compiler to accept, and `-Woverlength-strings` counts a concatenation as one
     * string (the same reason as the two blocks before it). */
    fprintf(stderr,
        "  EXTC_NO_REGION_CLS=1\n"
        "                       diagnostic only: emit no per-region class table, so every region takes\n"
        "                       the general (cyclic) path -- the pre-Feature-2 product exactly.\n"
        "                       **CHANGES THE OUTPUT**.\n"
        "  EXTC_DBG_REGIONCLS=1\n"
        "                       diagnostic only: at compile time print one '[regcls] level <n>\n"
        "                       cls=<cyclic|acyclic|noscan> ptr=<0|1> cyc=<0|1> seen=<0|1>' line per\n"
        "                       classified arena level, plus a summary.\n"
        "  EXTC_DBG_TYGRAPH=1   diagnostic only: at compile time print one '[tygraph] line <n>\n"
        "                       kind=<type-acyclic|rejected> slot=<t> host=<t> mayCycle=<0|1>' line\n"
        "                       per reference-slot store the type graph was asked about.\n"
        "  EXTC_RC_PAUSE=1      diagnostic only: the generated program times every real sweep (one\n"
        "                       clock read before and after) and prints max/total/collects at exit.\n"
        "                       Uses a monotonic clock when the platform exposes one, else ISO C\n"
        "                       clock() (CPU time).\n");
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
