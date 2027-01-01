# Phoenix Stage 0 · extC 0.1.5-alpha

This source tree is the C reference compiler for the next implementation.
The source archive is the recovery input. Keep the adjacent `REVISION` and
`SHA256SUMS` with it. A binary package alone cannot reproduce the compiler.

## Start from source

Check the checksums in a directory containing the listed files and extract
the source archive. Use a fresh directory. On Linux the seed needs a native
C11 compiler, GNU Make, a shell and standard build utilities.

```sh
sha256sum -c SHA256SUMS
tar -xzf extC-0.1.5-alpha.tar.gz
cd extC-0.1.5-alpha
make -j4 FORGE_BOOTSTRAP=0
./build/extc -V
./build/extc --run examples/hello-world.extc
```

The first line of the version report should be `extc 0.1.5-alpha`.
[embed.c](../tools/embed.c) builds the embedded prelude, process contracts
and runtime fragments. The compiler reads additional modules from the
matching [stdlib](../stdlib/) tree. Clear `EXTC_STD` before testing if it
points at another installation.

## Build the rest

Run `make -j4` to build the bundled Forge commands with this compiler.
Python 3 is needed for the checks below. No network or package registry
is needed for the standard examples.

```sh
make check
python3 tools/check_bootstrap.py
./build/extc --dump-mir-gc-plan examples/linked-list.extc
```

The bootstrap check independently rebuilds the seed without the Forge
sources. It checks exact C output for a freestanding function, its behavior
across the C ABI, and rejection of a moved value. Keep these observations
separate from the wider [regression suite](../tests/README.md).

For a future compiler, compare the language behavior and diagnostics before
comparing successive generations of the compiler itself. This snapshot
does not freeze the syntax, module cache format, runtime layout or MIR ABI.
