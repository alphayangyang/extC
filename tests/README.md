# Compiler regressions

Run from the repository root after building the compiler. Python 3.8 or newer and the host C compiler are sufficient.

```sh
make
python3 tests/run.py
python3 tests/run.py --examples
CC=clang python3 tests/run.py
```

The suite exercises the default MIR backend. The runner selects MIR and the checkout’s standard library. `make check` also repeats every runnable case with `-O3`. Each program gets a temporary directory under `build/` for generated code and compile-time values. Tests run with closed standard input and a 60-second timeout per case.

- `language/`, `types/` and `comptime/` cover syntax, value domains, generics and build-time evaluation.
- `ownership/`, `codegen/` and `runtime/` exercise moves, cleanup order, reference lifetimes, Arena reuse and live references during collection.
- `stdlib/` checks representative container, text and numeric operations.
- `regression/` keeps small reproductions of previously fixed bugs.
- `diagnostics/` contains programs the compiler must reject.

## Adding a case

Write a self-contained `.extc` file under the relevant directory. Add its repository-relative path to [expected.json](expected.json). Missing cases or stale paths fail the run.

For runnable programs and [examples](../examples/README.md), specify exact UTF-8 standard output including terminal newlines. By default the runner compiles at `-O0` and requires exit status zero. For a rejected program, supply `[code, line, message]` for the first error from `--diagnostics-json`. The runner also checks the source path and requires compiler exit status one. Choose the expected behavior from the language rule or the bug's intended fix.
