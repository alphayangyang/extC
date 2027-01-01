# Changelog

## 0.1.5-alpha

### Upgrading from 0.1.0-alpha

1. Install the compiler and its matching standard library in a new prefix.
   Unset an older `EXTC_STD`. Check `extc -V` before rebuilding. Regenerate
   generated C, module caches and host SDKs from source.
2. Remove `--backend=legacy`, `EXTC_BACKEND=legacy` and single-backend
   build targets. Compilation now always passes through typed MIR.
   `--backend=readable-c` exports C from the checked program.
3. Prefer `xs.len()` for slices. Import `use std::console::{println}`
   for formatted console output. The prelude printer and the new formatter
   have different display rules. When printing a nominal number, convert
   explicitly to its representation where permitted, or implement `display`.
   Printing through a fallible writer is unsuitable for infallible cleanup.
4. Keep the project manifest and lock file under version control. With native
   Forge installed, build once to resolve dependencies and review changes
   to the lock. Use `extc build --locked --offline` with all inputs available.
   Treat build-time code and foreign declarations as trusted inputs.

### Highlights

- [Pipelines](examples/pipeline.extc) and [lexical macros](examples/scoped-value.extc)
  compose loops and scoped cleanup. Tuples, argument packs, contextual
  closures and staged procedures support typed library code.
- The standard library includes text and data processing, scoped tasks,
  executor and process contracts, and explicit writer interfaces.
- Native Forge supports dependency resolution, semantic queries and
  C bindings. Header inspection cannot establish arbitrary pointer
  lifetimes or ownership. Review the contracts before relying on them.
- The [Phoenix Stage 0](docs/stage0.md) compiler ships a C bootstrap. The optional `make std-sdk` target
  produces host-specific artifacts. They have no stable binary ABI.
- The MinGW runtime now uses matching aligned allocation and release
  functions for GC slabs.

### Limits

The Windows archive contains the direct compiler and standard library.
Bundled native Forge requires a supported POSIX host. Linux-only event
APIs, optional system libraries and host-specific C flags remain platform
dependent. Compiling output still requires a C toolchain. Collection
plans do not guarantee a bound on process RSS or on wall-clock pauses.

On allocation-heavy workloads, introducing a slice anywhere in the program
can currently inhibit conditional allocation and local-cell reuse. This can
include slices created by formatting code after a loop. Compare storage plans
and benchmark the complete program when changing output APIs.

## 0.1.0-alpha

### Migration

- MIR is now the default backend. A MIR compilation error stops compilation.
  To compare a program with the previous backend, use `--backend=legacy`.
- Check code that copies resource-owning values. Use the type's copy protocol
  or transfer ownership explicitly. A view invalidated by mutation must be
  borrowed again before use.

### Language and libraries

- A minimal entry point can be written as `fn main() {}`. Normal fallthrough
  returns status zero.
- Nominal derived types preserve their underlying representation and keep
  distinct type identities. Type capabilities and value constraints support
  compile-time checks.
- Pattern matching supports integer and string constants and explicit
  consumption of owned payloads.
- The standard library adds UTF-8 text operations and buffered input and
  output. Strings and maps have faster common operations.

### Compiler and runtime

- MIR plans storage and reclamation. Eligible short-lived objects can share
  local Arena storage, and some programs can omit incremental collection.
- Diagnostics include more source information for ownership, initialization
  and lifetime errors.
- `make test` runs the curated regressions and examples. `make check` also
  checks backend boundaries and builds.

### Distribution

- Targets include Linux x86-64 with glibc and native Windows x64 with MinGW-w64 GCC.
  Windows GC slabs use paired aligned allocation and release in both free modes. The prebuilt compiler
  needs a host C compiler. Keep `bin/` and `stdlib/` under the same prefix.
- This alpha does not guarantee source or ABI compatibility. See the
  [release policy](RELEASE.md) and [benchmark methodology](benchmarks/README.md).
- The source archive includes the logo generator and both optional benchmark
  suites. Their dependencies are not required to build the compiler.

## 0.0.2-alpha

Previous alpha, released before the start of this public history.
