# Contributing to extC

For a compiler bug, share a small program, the exact command, the expected
result and the output of `build/extc --version`. Include the host C compiler
version. Use [private reporting](SECURITY.md) for sensitive issues.

## Build and check a change

Use Linux x86-64 with GNU Make, GCC or Clang, binutils and Python 3. The CI
matrix is in [ci.yml](.github/workflows/ci.yml).

```sh
make -j4
./build/extc --version
make test
make check
```

`make test` runs the public regression cases and examples. Use it for quick
feedback. Before opening a PR, run `make check` for those tests and the
additional backend checks. For a second C compiler, use a clean build.

```sh
make clean
CC=clang make -j4
CC=clang make check
```

MIR is the default. Select Legacy explicitly with `--backend=legacy` when
comparing behavior. Keep backend-specific code in its own subtree and share
language rules through the frontend. See [src/](src/) and [runtime/](runtime/).

## Scope a pull request

- Include a regression case in [tests/](tests/) with an observable result
  or a specific diagnostic. Check that the test catches the original bug.
- Add a short [example](examples/) for a new language feature. Update the
  relevant [guide](docs/) and the [changelog](CHANGELOG.md) for user-visible
  changes. Keep both README translations aligned.
- For optimizations, explain what permits the transformation and which
  checks are preserved. Report the workload, flags, toolchain and before/after
  results. Keep large data sets and generated outputs outside the commit.
- Keep refactoring separate from behavior changes where practical. Summarize
  the commands you ran and any checks that remain outstanding.

Release maintainers can follow the [release checklist](RELEASE.md).
