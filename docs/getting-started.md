# Build and run extC

Use a Linux x86-64 environment, including Linux inside WSL2. Install GNU Make and GCC or Clang. The tests also use Python 3. In a fresh source tree run

```sh
make -j4
./build/extc --version
./build/extc run examples/hello-world.extc
```

You should see `hello, extC`. To use Clang for both builds in a fresh tree, set `export CC=clang` before running these commands.

## Your first program

Save this as `main.extc` in the current directory.

```extc
use std::console::{println}

fn main() {
    var prices: [3]i64 = [125, 220, 405]
    var total: i64 = 0
    for i in 0..3 { total += prices[i] }
    println(f"total = {total}")
}
```

```sh
./build/extc run main.extc
./build/extc build main.extc -o build/prices
./build/prices
```

Both executions print `total = 750`. The range ends before 3. Try replacing `prices[i]` with `prices[3]` and run the compiler again. It can see that the index falls outside the array and reports the location.

| Goal | Command |
|---|---|
| Check types | `./build/extc --check-only main.extc` |
| Save generated C | `./build/extc main.extc -o build/prices.c` |
| Build a standalone C source bundle | `./build/extc --bundle build/prices-src main.extc` |
| Pass arguments to a program | `./build/extc run main.extc -- first second` |
| Run all sample programs and check their results | `python3 tests/run.py --examples` |

Type checking alone does not exercise every later compiler pass. Build your program to verify code generation and linking.

## Install locally

```sh
make install PREFIX="$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
extc --version
extc run examples/hello-world.extc
```

Choose a prefix where `bin/extc` and `stdlib/` belong to this installation. If you move the executable, keep the library at `../stdlib` relative to its directory or point `EXTC_STD` at the library root containing `prelude.extc`.

To start a project, put a `main.extc` in an empty directory and run `extc run` there. The driver also recognizes `src/main.extc` and an explicit entry in the `[build]` section of `packages.toml`. Use `extc run path/to/file.extc` to select a specific file.

On a native Linux build, create a Forge project with a minimal entry point. Run the second build with the generated lock file.

```sh
extc new --bare hello
cd hello
extc build
extc build --locked --offline
```

Keep `bin/extc.forge/` beside the compiler when moving an installation. On Windows, use the direct single-file commands with MinGW-w64.

Next, read the [language tour](language.md) or explore the [examples](../examples/).
