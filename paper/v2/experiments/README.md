# Experiments in this paper

Every table in the paper is a rendering of a `.tsv` under `data/`; the tables under `tables/` are
generated from those files and are not edited by hand.  This directory holds the three harnesses
that were written for the paper (the reclamation harnesses live in `bench/gc/v2` and the scripts in
`figures/`).  All numbers in the paper come from commit `f5208786` of the compiler repository, and
the protocol is described in Section 6.1: interleaved repetitions, minimum reported, identical output
required across arms.

## Prerequisites

    make -j8                       # build/extc
    gcc, g++, clang, rustc, go, zig, java, node   # comparison arms
    python3                        # only the standard library

The machine used for the paper is a 24-core Intel Core Ultra 9 275HX with 19 GiB, Linux 6.18 under
WSL2, gcc 15.2.0, clang 21.1.8, rustc 1.93.1, go 1.26.8, OpenJDK 25.0.5, node 24.21.0, Zig 0.14.1.
Single-thread measurements are pinned with `taskset -c 2`; the four-task measurements with
`taskset -c 2-5`.

## Concurrency (`concurrency/`)

    bash experiments/concurrency/run.sh

Builds the extC programs in `src/` (and the two that have lived in `bench/threads` all along), the C
pthread arms in `c/`, the Go arms in `go/` and the Rust arms in `rust/`, then runs `measure.py`,
which runs every arm five times in interleaved order (three for the speedup shapes), keeps the
minimum, and writes `data/concurrency.tsv`.  Before reporting it checks that every language computes
the same result: the channel arms must receive one million messages with the same sum, and the
speedup arms must print the same checksum at every task count.  A language that silently optimizes
away the work (Go did, once, with a blank assignment) fails that check.

Two calibration notes are recorded here because they decide the shape of the arms.  A rendezvous in
this comparison is two capacity-one channels, not a capacity-zero one: `withCap(0)` means unbounded
in extC, and the shape that the C, Go and Rust arms implement is a rendezvous.  The spawn arm is
thread creation plus run plus join, not thread creation alone, because that is what a nursery does.

## Build-time evaluation (`comptime/`)

    bash experiments/comptime/run.sh

Writes `data/comptime-fib.tsv` and `data/comptime-table.tsv`.  The first compares one Fibonacci
chain computed by `@comptime`, by `g++ constexpr` (with the operation and loop limits the standard
defaults require) and by Zig `comptime` (with an evaluation branch quota the standard default
requires); it also measures the same chain with a warm build-time cache and with a run-time loop.
The second compares a one-million-entry table built at build time by the same three languages, its
cached rebuild, and a run-time-filled control.

`--no-comptime-cache` is used for every cold measurement; the warm measurement runs the same command
twice against one `EXTC_COMPTIME_CACHE_DIR`.  Zig is measured through a binary that prints its
checksum, never through the compiler's own output, and g++ runs with
`-fconstexpr-ops-limit=8000000000 -fconstexpr-loop-limit=100000000`.

## Compile-time contracts (`contracts/`)

    python3 experiments/contracts/probe.py

Generates the C for the `promote` shape once, then compiles it once per `-D` constant, recording
whether the build accepts the constant and the first diagnostic when it does not.  This is what
produces `data/contracts.tsv` and the table of Section 6.5: the runtime's constants are checked at
compile time, so a value that would break the capacity invariant is refused rather than silently
producing a collector that no longer bounds its step.

## A real application (`realapp/`)

    GOMOKU_ENGINE=/path/to/engine bash experiments/realapp/run.sh

Writes `data/realapp.tsv`, the rows of Table `tab:realapp`.  This is the one measurement the
artifact cannot repeat from a clean checkout, because its subject is a separate project: a
gomoku engine of 4,460 lines that predates the paper.  The script documents the protocol --- a
60,000-node budget written into the probe, one process for 300 positions, three interleaved
runs pinned to core 2 --- and prints the two checks behind the claim: empty stderr under
`EXTC_RC_PAUSE=1 EXTC_RC_STATS=1`, and no occurrence of the run-time prefix in the generated C.

## Reclamation harnesses (`../figures/` and `bench/gc/v2`)

The cross-language matrix, the pause harness, the mechanism ablation, the boundedness run, the census
and the roofline output are produced by the scripts of `paper/v2/figures/`, which read the checked-in
`data/*.tsv` copies and, for the measurements, re-run the harnesses of `bench/gc/v2`.  The commands
for each table are listed in `chapters/artifact.tex`.

## Data files

    data/crosslang.tsv        cross-language matrix (REPS=7)
    data/pause.tsv            pause distribution per language and shape
    data/pauseruntimes.tsv    what the comparison languages report as GC time
    data/ablate.tsv           mechanism ablation, four shapes
    data/ablate-pause.tsv     pause of the ablation variants
    data/bounded.tsv          flat-memory run at three orders of magnitude
    data/contracts.tsv        which constants the build accepts or refuses
    data/census.tsv           tier of every program under tests/
    data/realapp.tsv          one application outside the corpus (gomoku engine)
    data/concurrency.tsv      this directory's concurrency run
    data/comptime-fib.tsv     build-time comparison, Fibonacci chain
    data/comptime-table.tsv   build-time comparison, one-million-entry table
    data/roofline-pareto.tsv  model output, not measurement
