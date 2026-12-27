# 编译器源码

默认构建生成 `build/extc`。无参数选择时走 MIR，显式传入 `--backend=legacy` 才选择旧路径。`EXTC_BACKEND` 提供进程级默认值，命令行优先。某条路径报错后编译立即失败。

| 目录 | 职责 |
| --- | --- |
| `main.c`、`driver/` | 进程入口、参数、模块、构建、编译期求值和后端选择 |
| `base/`、`front/`、`ast/`、`types/`、`check/`、`plan/` | 语言前端、检查结果和公共接口 |
| `support/` | 嵌入标准库和目标运行时、C 产物元数据 |
| `mir/lower/` | 从已检查的程序构造 MIR，保留来源映射 |
| `mir/ir/`、`mir/analysis/` | 指令、验证、数据流和语义分析 |
| `mir/opt/`、`mir/gc/`、`mir/report/` | 优化、回收规划与校验、诊断输出 |
| `mir/backend/c/` | 按类型、操作数、指令、函数、运行时和入口分别编译，私有接口在 `emit_internal.h` |
| `legacy/analysis/`、`legacy/contract/`、`legacy/backend/c/` | 基于 AST 的逃逸和放置分析、回收合同、旧 C 生成器 |

只有驱动可以同时接触两个后端。公共检查器通过类型表上的回调请求能力查询或放置分析。两个后端可以使用相同的前端和运行时源码，禁止互相引用头文件和实现符号。

`--dump-mir` 和 `--dump-mir-gc-plan` 只走 MIR。需要把旧放置决策附到报告中时，用完整构建的 `--dump-mir-compare`。单后端构建拒绝不可用的模式。

## 构建与验证

- `make` 构建双后端版本。
- `make extc-mir` 生成 `build/extc-mir`，只编译 MIR 和公共代码。
- `make extc-legacy` 生成 `build/extc-legacy`，只编译 Legacy 和公共代码。此版本默认使用 Legacy。
- `make check-backends` 检查头文件和链接符号依赖，分别在缺少另一后端目录的临时源码树中重建，核对输出和错误路径。
