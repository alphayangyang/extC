# 驱动开关

本页由编译器自身的 `--help` 生成（`tools/gen_flags.py`），因此与实现同步：`check.sh` 在本页与 `extc --help` 不一致时会失败。

开关共 38 个：`--build` · `--bundle` · `--ccflag` · `--cflags` · `--check-c` · `--check-only` · `--comptime-allow` · `--comptime-cache` · `--diagnostics-json` · `--dump-c-bodies` · `--dump-effects` · `--dump-tokens` · `--help` · `--libs` · `--no-comptime-cache` · `--no-fuse` · `--no-line-map` · `--pkg-config` · `--rc-group` · `--run` · `--source-stdin` · `--symbols-json` · `--version` · `-I` · `-L` · `-O0` · `-O2` · `-O3` · `-V` · `-Wno-narrow-arith` · `-fallow-c` · `-fsyntax-only` · `-h` · `-l` · `-m` · `-march` · `-o` · `-w`

```text
extC compiler 0.0.2-alpha

usage: build/extc [options] <file.extc>
       build/extc run [<file.extc> | <dir>] [-- <program arguments>]
       build/extc build [<file.extc> | <dir>] [options]

`run` and `build` are the `--run` and `--build` modes without the flags: with no
file they take the entry of the project in the current directory. The entry is the
first of src/main.extc, main.extc that exists, else the path named by
`[build] entry` in packages.toml. Everything after `--` goes to the
program, so `extc run -- -m demo x` runs the `@module` entry `demo`.

options:
  --version, -V    print the compiler version, target and how it finds the library
  -o <file>        write the generated C to this file (default: stdout)
  --run            write generated C to build/<name>.c, compile it, run it
                   (`extc run` is the same mode; it also discovers the entry file
                   and passes arguments after `--` to the program)
                   (uses $CC, default `cc`; creates ./build/ in the CWD)
  --build          same, but stop before running: the binary is `-o <file>` if
                   given, otherwise build/<name> (this is what a package's build
                   step wants: link flags from <module>.link, no execution)
                   (`extc build` is the same mode, with entry discovery)
  --bundle <dir>   write the generated C to <dir>/prog.c plus a Makefile, then
                   stop; build-time values too large for an initializer become
                   side files next to it, so the directory moves and needs only
                   a C compiler to build (`make` in the directory works)
  --check-c        syntax-check the generated C with `$CC -fsyntax-only`
  --comptime-cache=off|clear|DIR
                   off: evaluate every build-time call again instead of reusing
                   the value the last build stored; clear: delete the cache and
                   exit; DIR: keep the cache under this directory
  --no-comptime-cache  same as --comptime-cache=off
  --comptime-allow=WHAT
                   let build-time code read WHAT (`time`, `env`); the result is
                   then not cached, because the cache key cannot name it
  -w               suppress warnings
  -Wno-narrow-arith  do not warn when narrow i8/i16 arithmetic is widened
  -I <dir>         add a module search directory (for `use a::b`)
  -l <name>        link with `-l<name>` (repeatable; e.g. `-l z`)
  -L <dir>         add a library search directory (repeatable)
  --ccflag <flag>  append one raw flag to the C compiler command (repeatable);
                   e.g. `--ccflag -l:libsqlite3.so.0` or `--ccflag -I/x`
  --pkg-config <name>  add `pkg-config --cflags --libs <name>` (repeatable)
  -O0 .. -O3       optimisation level for the generated C (default: -O2)
  -march=native    allow host-specific instructions (faster, less portable)
  --dump-tokens    lex only; print the token table
  --dump-effects   print each function's effect summary (Addr/Cont, arena rule)
  -fallow-c        allow `inline_c { }` outside the standard library (for fixtures)
  --rc-group=N     emit the group-certificate prototype (N=0 baseline, 1 metadata,
                   2 skipping, 3 container, 4 container plus a per-group round number)
  --dump-c-bodies  print every C body and file-level C block, for the inline C gate
  --no-line-map    do not emit `#line` directives (default: emit them)
  --no-fuse        keep adjacent element loops separate
  --diagnostics-json  print diagnostics as one JSON object per line (for editors)
  --symbols-json   print this file's declarations as JSON; does not generate C
  --check-only     stop after type checking; does not generate C, except that a
                   unit starting a task also runs the code-generation task gates
  --source-stdin   read the source from stdin, keeping the named path as its identity

debug switches -- diagnostics only, **except the marked below**:
  EXTC_DBG_ARENA=1     check the arena level the checker computed vs codegen
  EXTC_DBG_QN=1        trace how a qualified name (a::b::c) is parsed/resolved
  EXTC_DBG_M=1         print the per-module renamed-declaration counts
  EXTC_DBG_IMPL=1      print each `impl` block and the type it attaches to
  EXTC_DBG_HOME=1      print each function's home/zone flags and its arena sites
  EXTC_DBG_OWNER=1     report each result slot first reached from another body
  EXTC_DBG_RCCOST=1    print each region's rc site census (reference stores / allocations /
                       max root-table slots, split by "inside a loop")
  EXTC_DBG_IDLEMEM=1   print the units the idle proof clears on references alone whose
                       garbage is a frame-level array a loop replaces (criterion (d) keeps
                       the runtime: the block survives the round)
  EXTC_DUMP_EFFECTS=1  print each function's effect summary
  EXTC_NO_LEVELPASS=1  skip the arena level pass -- **CHANGES THE OUTPUT**: it moves arena
                       placement in 2 of the 414 golden programs
  EXTC_SELFCHECK=1     run the checker's self-check -- **CAN FAIL THE BUILD** (exit 1)
  EXTC_RECLAIM=0       turn reclamation off; it is **on by default** -- **CHANGES THE OUTPUT**.
                       A program with a governed allocation point (`new T` / `alloc<T>(n)` /
                       `@overwrite`) gets the slab allocator / holder-count / region-sweep
                       block; `=1` **allows** it (side-by-side runs) but does not force it: a
                       unit proved to have no reclaim work emits no reclamation runtime at all
  EXTC_RC_SHARDS=N     reclamation's shard count, the pause knob -- **CHANGES THE OUTPUT**.
                       Default 1 = one runtime region per logical one; N > 1 splits each
                       logical region into N runtime regions that sweep one at a time

  EXTC_COMPTIME_TIMEOUT=S  build-time evaluation budget: CPU seconds, default 10. Raising it
                       only matters for an honest `@comptime` that does real work
  EXTC_COMPTIME_MEM=M  build-time evaluation budget: resident memory in MiB, default 1024.
                       The runtime reserves address space up front and touches it page by page,
                       so the limit is on memory it actually touches
  EXTC_COMPTIME_CACHE_DIR=DIR  where build-time values are cached; default
                       .extc-cache/comptime under the working directory
  EXTC_COMPTIME_CACHE_MAX=M  total cache budget in MiB, default 256; 0 keeps every
                       entry. Going over it drops the least recently used entries
                       (a cache hit counts as a use)
  EXTC_COMPTIME_OUT=F  internal: where the build-time evaluator writes its values. The compiler
                       sets it for the child process; do not set it yourself
  EXTC_COMPTIME_ALLOW=W  internal: the --comptime-allow list, exported to the evaluator so
                       the runtime guards answer without the compiler parsing options again
  EXTC_COMPTIME_BUILD_DIR=D  internal: the one directory a build-time evaluation may write
                       under; the runtime guards enforce it
  EXTC_COMPTIME_MANIFEST=F   internal: where a build-time evaluation records the files it
                       read, so the result can be tied to them
  EXTC_ARENA_FILL=NN   diagnostic only: fill every **non-zeroed** arena allocation with the
                       byte NN (0-255), so "read of never-written arena memory" becomes
                       deterministic instead of load-dependent -- the arena's own
                       `MALLOC_PERTURB_`. Unset (default) writes nothing: byte-identical output
  EXTC_RUN_DIR=DIR     `--run`/`--build` write `<DIR>/<name>.c` and `<DIR>/<name>` instead of
                       `build/<name>.c` and `build/<name>`. **Does not change the program's
                       output** -- it only picks where the artifacts land, so two runs that
                       share a source basename (`a/generic.extc` and `b/generic.extc`) do not
                       overwrite each other. Default `build`, the path every caller gets

  -h, --help       show this help
  EXTC_RC_NOCOUNT=0    force holder counting on: the budget regime is chosen per unit by
                       the compile-time RcPlan (no-count / count / event), so counting is
                       off by default; `=0` bypasses the plan and counts holders
                       everywhere -- **CHANGES THE OUTPUT**.
  EXTC_RC_DBG_LEVEL=1  diagnostic only: print, for every reference store site, whether the
                       value and its host object sit in the same arena level.
  EXTC_RC_LOCALSTORE=0 kill switch: turn OFF the local/parameter slot store entry
                       `extc_rc_storeRefLocal` (write-only: it skips the two `ownSlab`
                       probes the generic entry performs and discards, because the host
                       is a slot, not an object). **On by default**; no-count regime
                       only; `=0` restores the pre-flip output byte for byte.
  EXTC_TASK_ROOTS=0   kill switch: turn OFF task-root registration -- the emitter registers
                       the task id slots it proves alive for the whole task with the runtime's
                       task table (`extc_task_rootPush`/`extc_task_rootPop`), so
                       `extc_task_collect` can tell a live task-owned place from a dead one.
                       **On by default**; `=0` emits no registration line and restores the
                       pre-P0-6 product byte for byte.
  EXTC_RC_TIME=1       diagnostic only: the generated program counts how often each
                       reclamation component is called and prints the tally to stderr.
  EXTC_RC_SWEEPFREE=1  diagnostic only: event regime -- turn holder counting on and stop
                       sweeping entirely (reclaim only when a holder count hits zero).
  EXTC_DBG_ACYCLIC=1   diagnostic only: at compile time print one line per used function,
                       `[acyclic] <name> fn=<0|1> reason=<...>`, plus a summary.
  EXTC_DBG_RCIDLE=1    diagnostic only: at compile time print one line per used function,
                       `[rcidle] <name> idle=<0|1> reason=<...>` -- the `(a)(b)(c)` proof
                       that its region has no reclaim work to do.
  EXTC_RC_PAUSE=1      diagnostic only: the generated program times every real sweep (one
                       clock read before and after) and prints max/total/collects at exit.
                       Uses a monotonic clock when the platform exposes one, else ISO C
                       clock() (CPU time). See prototype/reclaim/sim.c for the method.
```

## 环境变量与调试开关

带 `EXTC_` 前缀的开关只用于诊断，不改变输出；它们的含义以编译器自身打印的说明为准（见上）。
