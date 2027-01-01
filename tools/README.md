# Developer tools

The C build runs `embed.c` to package the prelude and runtime. The resulting
compiler builds [Forge](forge_extc/) and freezes its [binding profiles](bindings/).
Use `extc new --bare demo` for a project and `extc bind --help` to explore C bindings.
The Python extpkg command belongs to the previous package format.

* `make std-sdk` builds and checks an optional host-specific library snapshot.
* `make editor-lib` builds the editor integration archive.
* `python3 tools/cbindgen.py --help` and `python3 tools/pybind.py --help`
  describe the optional bindings generators.
* `python3 tools/extc-lsp.py` starts the language server over standard I/O.
  Build the compiler first. Install the extension from `vscode-extc/` or use
  `bash tools/install-vscode-ext.sh` for your local VS Code user. Set
  `extc.repoPath` to the absolute compiler checkout path if it is not a
  workspace folder. Windows clients using WSL should set the Linux path.
