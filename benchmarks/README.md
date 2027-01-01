# Reproducing the measurements

From the repository root on Linux, run either target. Both build the extC compiler
first. Use a quiet machine. Each run creates its own directory under `build/`,
prints its location and writes the individual samples as JSON alongside the charts.
A missing compiler or an unexpected result fails the run. Nothing replaces the
[published samples](results/) automatically.

```sh
make benchmark-comptime
make benchmark-memory
python3 benchmarks/chart.py benchmarks/results/{comptime,memory}.json
```

The last command regenerates the checked-in SVGs from the published data.
The renderer uses the Python standard library. Bars start at zero and are
scaled to the largest value in **each column**. The numbers are medians.

## Machine and tools

The samples use a Core Ultra 9 275HX on WSL2 Linux x86-64. Both suites need
GNU Make, Python 3, GCC and G++ 15.2 for the reference configuration.
The build comparison also uses Clang++ 21.1.8. The memory suite uses GNU
time at `/usr/bin/time`, Rust 1.99.0, Go 1.26.8, OpenJDK 25.0.5.1 and
Node.js 26.14.0. No CPU affinity or heap size was set. Host load, power
management, allocator, compiler and runtime versions affect these small samples.

## Compile-time Fibonacci

The [extC](comptime/fib.extc) and [C++20](comptime/fib.cpp) programs use the
same iterative algorithm with unsigned 64-bit wrapping addition. The runner
substitutes four literal inputs. C++ initializes a constexpr variable with either
a constexpr or a consteval function. Both force constant evaluation. At one
million iterations GCC and Clang hit their default evaluation limits here.
All plotted C++ builds use the following extra flags, even at the smaller sizes.

- G++ uses `-fconstexpr-loop-limit=1100000 -fconstexpr-ops-limit=100000000`.
- Clang++ uses `-fconstexpr-steps=10000000`.

Each entry times a complete build from source through linking at `-O2`.
extC uses GCC for host evaluation and final compilation. The uncached run
disables value reuse. The cached run uses a fresh directory per suite and
primes the cache for each input. This is an unchanged-input rebuild.
After one warm-up the runner takes three samples, alternating the order.
It executes every binary outside the measured interval and checks the result
against a Python calculation modulo 2⁶⁴. Timings include parsing and process
startup, so they do not measure the cost of arithmetic alone.

## Comparing compiler releases

The programs here retain their original output calls so compiler versions
can run the same input files. Changing the formatting library may introduce
additional views and change the storage plan, even for a loop that finishes
before the first output call. Measure API migrations separately.

## GC v2

The [sources](memory/) implement four workloads. The [runner](run.py)
contains exact arguments, seeds and expected output for every run.

| Program | Work |
|---|---|
| promote | Five million rounds with short-lived chains and a retained table |
| sizeratio | 80 million allocations in four size classes and 1,024 live slots |
| chase | Four million random steps on a graph of 1,048,576 nodes with temporary allocations |
| cycleratio | 16 million cyclic groups, keeping the latest 256 |

extC uses MIR and GCC at `-O2`, C++17 uses G++ at `-O2` with the
workload's `_CAREFUL` macro, Rust uses `-O --edition=2021 --cfg careful`,
and Go uses `go build`. C++ deletes discarded objects and keeps the chase
graph until exit. Rust explicitly breaks discarded cycles. Node uses the
default split arithmetic where provided. Historical source comments referring
to other configurations describe alternatives outside this comparison.

Each implementation runs once for warm-up and three more times. Native times
cover a new process for each run, including the GNU time wrapper. Java and
Node use four calls in one process and time each call internally, excluding VM
startup. One warm-up does not guarantee steady-state JIT optimization.
RSS is the median of three native process peaks, or one VM process peak
including warm-up. GNU time reports KiB, converted to MiB by dividing by 1024.
All runs must match the expected stdout. Equivalent output does not imply
identical allocation counts after optimization. The numbers cover the whole
program, including representations and cleanup, and do not isolate GC pauses.
