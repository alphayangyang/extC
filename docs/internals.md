# From source to a native program

The driver loads modules and coordinates compile-time evaluation. The front end parses declarations and expressions. After type checking, the default backend lowers the checked program into typed MIR. Analysis tracks control flow, retained references and storage requirements. The backend emits C11 with the runtime support needed by that program. For `run` and `build`, the driver then invokes the system C compiler.

## Follow an allocation

Run from the repository root after `make`.

```sh
./build/extc --dump-mir examples/linked-list.extc
./build/extc --dump-mir-gc-plan examples/linked-list.extc
./build/extc examples/linked-list.extc -o build/list.c
```

Find `new node` in the [source](../examples/linked-list.extc). Each node links to the old head, so ending one iteration does not by itself make the old head unreachable. Compare the plan with [an array example](../examples/arrays.extc). Storage can be released together when the compiler proves nothing reachable depends on it. Where incremental tracing is required, generated code supplies information such as the roots and layouts the collector needs. A plan can combine local storage and traced allocations. A plan is not a prediction of peak RSS or wall-clock pauses.

## Source map

| Area | Code |
|---|---|
| Driver and parsing | [driver](../src/driver/), [front](../src/front/), [AST](../src/ast/) |
| Types and semantic checks | [types](../src/types/), [check](../src/check/) |
| Typed representation | [lowering](../src/mir/lower/), [IR](../src/mir/ir/) |
| Proofs used by code generation | [analysis](../src/mir/analysis/), [optimization](../src/mir/opt/), [storage planning](../src/mir/gc/) |
| Emission and runtime support | [C backend](../src/mir/backend/c/), [runtime](../runtime/) |

The [Legacy backend](../src/legacy/) has its own analysis and C emitter. In a dual-backend build, set `EXTC_BACKEND=legacy` or pass `--backend=legacy` for older programs. The command-line option takes precedence. MIR compilation failures do not trigger a retry with Legacy. Generated C, dump formats and backend-specific options may change during alpha.
