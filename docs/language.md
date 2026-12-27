# A short language tour

Start with [hello-world](../examples/hello-world.extc). In `fn main() {}`, omitting the return type implies `i32`. Falling through exits with status zero. A program can use `return 1` to signal failure.

## Values and control flow

Use `let` for a binding you won't reassign and `var` for one you intend to change. A type annotation such as `var sum: i64 = 0` specifies the integer width. A fixed array `[4]i32` contains four integers. The slice `a[1..3]` views the two middle elements. It borrows the underlying storage.

An optional result `?T` has two cases, `some(value)` and `none`. The expression `x ?? fallback` evaluates the fallback only for a missing value. Use `result<T, E>` when the caller needs to know why an operation failed.

```extc
type issue = | empty

fn average(total: i64, count: i64) -> result<i64, issue> {
    if count == 0 { return failure(issue.empty) }
    return success(total / count)
}

fn main() {
    match average(42, 2) {
        success(value) => { println(value) }
        failure(reason) => { println("empty input") }
    }
}
```

This prints `21`. Change the second argument to zero to select the failure arm. Use `?` to propagate a failure through a compatible return type. In checked code, forcing a failed unwrap with `!` traps. See [options](../examples/options.extc), [match](../examples/match.extc) and [checkout](../examples/checkout.extc).

## Independent types

`type color = u32` creates a distinct type with the representation of a 32-bit unsigned integer. In [derived-types](../examples/derived-types.extc), `color` and `userId` have the same width. Interchanging the arguments to `paint` is a compile-time error. The declaration `impl color { use |, &, == }` selects operations from the base type. A generic function can require specific capabilities, such as `T: caps.neg` for unary minus.

## Storage and ownership

A reference `ref T` borrows a value. A `mut ref T` allows modification. When a container replaces its storage, an existing view may become invalid. Obtain a new view after modifying the container. The compiler diagnoses invalid references where it can and retains dynamic checks where needed.

- `move x` transfers ownership of a local value. Initialize the source again before reading it.
- `take x` transfers the current value while leaving a valid replacement. It requires a writable place and a type that supports the operation. In [ownership](../examples/ownership.extc), the original vector can immediately accept another item.
- Use the type's explicit copying operations when you need two independent owners.

The [linked list](../examples/linked-list.extc) uses `new` for each node. Storage reclamation is planned by the compiler. Other resources such as open files still need the cleanup their APIs specify.

## Compile-time evaluation

In [comptime](../examples/comptime.extc), `@comptime` evaluates a loop over known input at build time. Try changing the argument and regenerating C. The driver uses a host C compiler for this step and can cache results under `.extc-cache/`. Use `--no-comptime-cache` to repeat the evaluation.

For more detail see [compiler internals](internals.md) and the [type guide in Chinese](type-algebra.md).
