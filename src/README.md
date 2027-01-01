# Compiler source

Start at [main.c](main.c) and [driver/](driver/). Parsing produces the [AST](ast/).
[Type checking](check/) resolves calls and validates programs before [MIR lowering](mir/lower/).
[Analysis](mir/analysis/) and [GC planning](mir/gc/) supply lifetime, placement and tracing
decisions to the [C emitter](mir/backend/c/). See [the allocation walkthrough](../docs/internals.md).

Build with `make -j4`. The C bootstrap needs no existing extC installation.
`make editor-lib` additionally creates a static archive for editor integrations.
