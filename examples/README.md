# extC examples

From the repository root, build once and run any file with `build/extc run`.

```sh
make
./build/extc run examples/hello-world.extc
./build/extc run examples/checkout.extc
```

## Reading order

| Topic | Programs |
| --- | --- |
| Output, functions and control flow | [Hello](hello-world.extc), [Fibonacci](fibonacci.extc), [loops](loops.extc) |
| Values and borrowed data | [Arrays](arrays.extc), [slices](slices.extc), [structs](structs.extc), [references](references.extc) |
| Decisions and error handling | [Enums](enums.extc), [integer matches](match.extc), [options](options.extc), [results](results.extc) |
| Reusable computations | [Generics](generics.extc), [closures](closures.extc), [derived types](derived-types.extc), [compile-time evaluation](comptime.extc) |
| Collections and text | [Vectors](vector.extc), [hash maps](hash-map.extc), [strings](strings.extc), [Unicode](unicode.extc) |
| Composition | [Pipeline](pipeline.extc), [temporary state and lexical cleanup](scoped-value.extc) |
| Lifetime and ownership | [Linked list](linked-list.extc), [transfer with take](ownership.extc) |

[Checkout](checkout.extc) combines a shared order list, price snapshots, parallel tasks and explicit error handling. Run `python3 tests/run.py --examples` to verify all examples against their expected output.
