# Standard library

Import modules with `use`. For example, `use std::data::vector` brings the vector module into scope. The [vector example](../examples/vector.extc) creates a resizable array using `vector<i64>::withCap(2)`, pushes five values and handles the optional result of `pop()`.

| Task | Module | Example or implementation |
|---|---|---|
| Write a line | [std::console](../stdlib/std/console.extc) | [Hello world](../examples/hello-world.extc) |
| Read or write files | [std::fs](../stdlib/std/fs.extc) | Open files with `fs::openRead` and close them after use |
| Own a mutable byte sequence | [std::text::string](../stdlib/std/text/string.extc) | [Strings](../examples/strings.extc) |
| Validate text and decode scalar values | [std::text::utf8](../stdlib/std/text/utf8.extc), [std::text::rune](../stdlib/std/text/rune.extc) | [Unicode](../examples/unicode.extc) |
| Store key-value pairs | [std::data::hashMap](../stdlib/std/data/hashMap.extc), [std::data::map](../stdlib/std/data/map.extc) | [Hash map](../examples/hash-map.extc) |
| Parse JSON or generate typed codecs | [std::json](../stdlib/std/json.extc), [std::json::codec](../stdlib/std/json/codec.extc) | [Typed examples in Chinese](type-algebra.md) |

## Bytes and text

A `slice<u8>` borrows bytes. A `string` owns its bytes, which can include zero bytes. Keep the owner alive for as long as you need the view. When the owner changes, obtain a fresh view. Use `utf8::from` to validate input and take an independent snapshot. A byte offset can fall inside a multibyte character. A Unicode scalar can also be part of a larger displayed character.

## Input and output

For an open file, use `f.reader()` to share the file's read cursor. Two independently buffered readers on the same descriptor can consume each other's input. For explicit buffering, `io::readerOn` and `io::writerOn` accept caller-provided storage. Remember to flush a buffered writer before closing its descriptor.

Browse the [library sources](../stdlib/std/) or the [detailed Chinese reference](value-libraries.md).
