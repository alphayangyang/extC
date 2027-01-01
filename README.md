<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo-dark.svg">
    <img src="assets/logo-light.svg" width="144" height="144" alt="extC">
  </picture>
</p>

# extC

[中文](README.zh.md) · [Getting started](docs/getting-started.md) · [Examples](examples/) · [Documentation](docs/README.md)

**Decide at compile time. Do less at run time.**

extC is a procedural language that compiles to C11. You can use ordinary functions to generate data during the build. For objects created at run time, the compiler analyzes references to decide which allocations can be released together and which need incremental garbage collection.

Try the [0.1.5-alpha examples](examples/). This [pipeline](examples/pipeline.extc) filters, transforms and sums values in one loop. The stages expand at compile time, so the loop needs no intermediate arrays. It prints `29`.

```extc
use std::console::{println}

fn main() {
    let samples: [5]i64 = [2, -1, 3, 0, 4]
    let total = samples
        |> .filter($ > 0)
        |> .map($ * $)
        |> .fold(i64(0), $1 + $2)
    println(total)
}
```

The cross-language charts below retain the earlier measurements. They have not been remeasured for this release.

## What survives a million iterations?

Save this as `fib.extc`. It computes the millionth Fibonacci number modulo 2⁶⁴ using unsigned 64-bit arithmetic.

```extc
@comptime fn fib(n: i64) -> u64 {
    var a: u64 = 0
    var b: u64 = 1
    for i in 0..n {
        let next = a + b
        a = b
        b = next
    }
    return a
}

fn main() {
    println(fib(1000000))
}
```

The compiler builds the `@comptime` procedure as native code for the host and runs it during the build. Look for this line in the generated C.

```c
static const uint64_t frozen0 = (uint64_t)14197223477820724411ULL;
```

The program prints that value directly. The loop has already run, and subsequent builds can reuse the cached result.

### When does this pay off compared with C++20?

Building and running a host program has a fixed cost. At 100 iterations all four C++ configurations built faster. At one million iterations a complete extC build took **314 ms** with caching disabled and **179 ms** with a cache hit. GCC with `consteval` was the fastest C++ configuration here at **868 ms**.

![Fibonacci build times in milliseconds](benchmarks/results/comptime.svg)

[Both programs](benchmarks/comptime/) use the same loop. C++ initializes a constant to force compile-time evaluation. Both GCC and Clang hit default evaluation limits at one million iterations, so the chart uses raised limits. Timings start at compiler launch and include final compilation and linking.

## How much memory do five million nodes need?

That depends on which nodes remain reachable. Save this program as `nodes.extc`.

```extc
struct node { value: i64 next: ?mut ref node }
struct world { current: ?mut ref node }

fn churn(w: mut ref world, n: i64) {
    for i in 0..n {
        var p = new node
        p.value = i
        p.next = p
        w.current = p
    }
}

fn main() {
    var w: world
    churn(ref w, 5000000)
    var last = w.current
    if last != null { println(last.value) }
}
```

Each node points to itself. Once the next iteration overwrites `w.current`, the previous node becomes unreachable even though it still references itself. The incremental tracing collector can reclaim these cycles.

Change just one line to link each new node to its predecessor. Both programs print `4999999`, but their memory footprints differ sharply.

| Assignment | Nodes reachable from `w.current` after the loop | Peak RSS |
|---|---:|---:|
| `p.next = p` | 1 | 3.34 MiB |
| `p.next = w.current` | 5,000,000 | 90.53 MiB |

```sh
./build/extc build nodes.extc
/usr/bin/time -f '%M KiB' ./build/nodes
./build/extc --dump-mir-gc-plan nodes.extc
```

Both variants use incremental collection. In [this temporary array example](tests/runtime/arena_churn.extc), the array lives for one iteration. The compiler emits arena allocation and cleanup code so the next iteration can reuse storage. All three examples use `new` without selecting an allocator by hand.

### GC v2 across six languages

From left to right the workloads combine short-lived objects with a retained table, allocate mixed-size objects, chase random pointers and create cycles. Each column has its own scale. Shorter bars are better.

![GC v2 elapsed time in milliseconds](benchmarks/results/memory.svg)

extC finished the first two workloads fastest at **75 ms** and **107 ms**. C++ led on pointer chasing. Java took **415 ms** on cycles, compared with **432 ms** for extC.

![GC v2 peak resident memory in MiB](benchmarks/results/rss.svg)

The cycles column also illustrates a time and space trade-off. The Java process peaked at **480 MiB**, extC at **2.60 MiB** and Rust with explicit cycle breaking at **2.20 MiB**.

Both chart suites ran on a Core Ultra 9 275HX under WSL2 Linux x86-64. Times are medians of three runs after one warm-up. Native timings include process startup. Java and Node.js warm up and run in one process, with VM and warm-up memory included in RSS. C++ and Rust use explicit cleanup variants. The separate five-million-node example reports medians of seven runs.

[Methods, toolchains and raw data](benchmarks/README.md) · [Implementations](benchmarks/memory/)

## Quick start

On Linux x86-64 or WSL2, install GNU Make and GCC or Clang. From the repository root, run

```sh
make -j4
./build/extc run examples/hello-world.extc
./build/extc run examples/checkout.extc
```

Install with `make install PREFIX="$HOME/.local"` and add `$HOME/.local/bin` to PATH. Native programs require no VM or separate extC shared library.

On Windows x64, put MinGW-w64 GCC on PATH. To build from source, use native Python 3.10+ in PowerShell.

```powershell
python tools/windows.py
.\build\extc.exe run examples/hello-world.extc
python tests/run.py
```

For a prebuilt ZIP, keep `bin` and `stdlib` together and add `bin` to PATH. Compiling programs still requires GCC. WSL is optional.

With the [benchmark dependencies](benchmarks/README.md) installed, rerun the measurements and generate SVG charts locally.

```sh
make benchmark-comptime
make benchmark-memory
```

## Explore further

- [Build-time arrays](tests/comptime/arr.extc) · [Derived types](examples/derived-types.extc) · [Generics](examples/generics.extc)
- [Ownership](examples/ownership.extc) · [Slices and borrowing](examples/slices.extc) · [Storage planning](docs/internals.md)
- [Language tour](docs/language.md) · [Standard library](docs/stdlib.md) · [Diagnostics](docs/diagnostics.md)

## Project status

[extC 0.1.5-alpha](CHANGELOG.md) targets Linux x86-64 with glibc and Windows x64 with MinGW-w64 GCC. Syntax, library APIs and command-line options may change. All programs use typed MIR. Compilation errors stop the build. Legacy has been removed.

With Python 3 installed, run `make test` or use `make check` to also verify optimized builds and distribution contents. See [Contributing](CONTRIBUTING.md) and [Release policy](RELEASE.md).

The [logo generator](assets/source/logo.extc) is written in extC and draws the logo with Cairo. Run `make logo` to [rebuild the artwork](assets/README.md).

## License

[Apache License 2.0](LICENSE) · [Attribution](NOTICE)
