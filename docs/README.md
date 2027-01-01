# extC documentation · 文档

Start with the [build and run guide](getting-started.md). All paths in these guides refer to this checkout. Use `./build/extc --help` for the exact options available in your build.

| English | Covers |
|---|---|
| [Language tour](language.md) | Types, functions, ownership, errors and compile-time evaluation |
| [Standard library](stdlib.md) | Modules, containers, text, files and JSON |
| [Compiler internals](internals.md) | Front end, MIR, storage plans and C emission |
| [Phoenix Stage 0](stage0.md) | Recover the reference compiler from C sources |
| [Contributing](../CONTRIBUTING.md) | Building and testing changes |

从[中文首页](../README.zh.md)开始，运行[示例](../examples/)，然后按需要查阅专题。

| 中文专题 | 内容 |
|---|---|
| [自定义类型与编译期过程](type-algebra.md) | 派生类型、值域、能力约束、特化与编解码 |
| [标准库接口](value-libraries.md) | 数值、文本、输入输出、JSON 和任务调度 |
| [声明标注](annotations.md) | 标注位置、资源协议、外部调用约定 |
| [诊断与快速修复](diagnostics.md) | 诊断编号、检查顺序与编辑器集成 |
