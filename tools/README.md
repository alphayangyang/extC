# Developer tools

The compiler build uses `embed.c`. The backend checks build both single-backend
configurations and inspect their symbol and include dependencies.

* `python3 tools/extpkg.py --help` explains project management.
* `python3 tools/cbindgen.py --help` and `python3 tools/pybind.py --help`
  describe the optional bindings generators.
* `python3 tools/extc-lsp.py` starts the language server over standard I/O.
  Build the compiler first. Install the extension from `vscode-extc/` or use
  `bash tools/install-vscode-ext.sh` for your local VS Code user. Set
  `extc.repoPath` to the absolute compiler checkout path if it is not a
  workspace folder. Windows clients using WSL should set the Linux path.

## Extended validation

The public tests are self-contained. Maintainers with the separate validation
checkout can run `make check-full VALIDATION=/path/to/checkout` for its nightly
suite. It rebuilds using that checkout's harness and requires matching compiler
inputs. `make benchmark VALIDATION=/path/to/checkout` runs the GC v2 workloads
with the public build and writes fresh results under `build/`. Both commands
default to a sibling directory named `extc-validation`.
