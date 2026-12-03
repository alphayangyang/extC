# tests —— 判据

一百多个套件目录、1,500 多个 `.extc` 文件（九成左右的目录带 `run.sh`）。**不要一个一个跑**：统一入口是仓库根上的 `./check.sh`，它调 `tools/check.py`，把每个套件按档位编排（预算与准入规则见 [GATE-BUDGET.md](../GATE-BUDGET.md)）。

```sh
./check.sh smoke     # 改完代码第一件事：高信号集，约 20 秒
./check.sh           # 提交前档（默认 = precommit）：非基准，去掉分钟级深水项，约 2.5 分钟
./check.sh docs      # 只跑文档与工具闸门，秒级
./check.sh ci        # CI 档：精简正确性子集（只判跑通/结果正确，不判性能与指令数）
./check.sh nobench   # push 前档：非基准全量加语料扰动，约 2.5 分钟
./check.sh nightly   # 每天/每周：非基准全量（含整轮断言版、lvl-witness、回收集账），约 4.5 分钟
./check.sh ratchet   # 棘轮项（生成物/发射身份/idle 指纹），只在改 codegen 后跑
./check.sh all       # 全部，含基准（要 g++ / rustc / go / java / node），15 分钟量级
./check.sh --list    # 看项名、分组、最近耗时
```

CI（[`.github/workflows/ci.yml`](../.github/workflows/ci.yml)）只跑 `ci` 一档，因为它要求的环境正好是 `cc` + `python3`。

## 核心套件

| 组 | 套件 |
|---|---|
| 语言核心 | [`ops/`](ops/) [`ops2/`](ops2/) [`flow/`](flow/) [`io/`](io/) [`fstring/`](fstring/) [`generics/`](generics/) [`instimpl/`](instimpl/) [`lam/`](lam/) [`dyn/`](dyn/) [`iflet/`](iflet/) [`errors/`](errors/)（负例） [`defaults/`](defaults/) [`ergonomics/`](ergonomics/) [`comptime/`](comptime/) |
| 内存与所有权 | [`pin/`](pin/) [`drop/`](drop/) [`move/`](move/) [`value/`](value/) [`pool/`](pool/) [`heap/`](heap/) [`arena/`](arena/) [`any/`](any/) |
| 回收机制 | [`reclaim/`](reclaim/) [`reclaim-shapes/`](reclaim-shapes/) [`reclaim-elide/`](reclaim-elide/) [`reclaim-idle/`](reclaim-idle/) [`reclaim-perf/`](reclaim-perf/) |
| 并发 | [`coro/`](coro/) [`par/`](par/) [`domain/`](domain/) |
| 外部接口 | [`cabi/`](cabi/) [`extbind/`](extbind/) [`extpkg-system/`](extpkg-system/) [`python-ext/`](python-ext/) |
| 工具链 | [`cli/`](cli/) [`lsp/`](lsp/) [`packages/`](packages/) [`sha256/`](sha256/)（编译器内部摘要的 FIPS 向量） |
| 产物质量 | [`cgen/`](cgen/)（`-Wall -Wextra -Werror` 编生成 C） [`frozen/`](frozen/)（AST 冻结） |
| 安全 | [`asan/`](asan/) [`hostile/`](hostile/) [`attacks/`](attacks/) [`escape-fuzz/`](escape-fuzz/) |

其余目录是专项与历史套件：接了线的那部分同样参与 `nobench`；少数手工探针目录不接线，见下一节。

## 一个套件的形状

每个套件的入口脚本自己负责编译、运行、比对，约定是：

- 注册进 `tools/check.py` 的条目才会被档位跑到 —— 加套件时**必须**注册。多数入口是 `run.sh`，回收与安全的主门禁是 `gate-*.sh` / `run-*.sh`。
- 没注册的目录（`tests/gc-p0/`、`tests/gc-torture/`、`tests/reclaim-rootstack/`、`tests/reclaim-unified/`、`tests/gomoku/`、`tests/http/`、`tests/tui/` 等）不会因为自己的 `run.sh` 被跑到。有的仍会被语料类闸门扫到（ASan 语料、发射身份），有的是纯手工复核 —— 用 `grep -l "tests/<目录>" tools/*.py` 看它归谁管。
- 常用助手：`one`（跑一个正例、比单行 stdout）、`neg`（期望编译失败并匹配报文）、`dump_fail`（失败时打印产物便于定位）、`withrc`（要求生成 C 里真的有回收运行期符号）。
- 负例放在套件的 `errors/` 子目录或 `*_neg.extc`，断言的是**编译错误文本**，不是"退出码非零"。
- 涉及内存的套件再跑一遍 ASan/UBSan 变体；涉及回收的套件要断言生成 C 里有没有 `extc_rc_` 符号（否则"没跑回收"会被当成"回收很快"）。

## 加一个判据的顺序

1. 先写**会红的**用例，跑一遍看到它按预期失败（红）。
2. 改实现，直到它变绿。
3. 再补一条反例，防止规则被放宽。
4. 注册进 `tools/check.py`，跑 `./check.sh nobench`。
5. 结果写进 [`../extc-docs/devlog/changelog/`](../../extc-docs/devlog/changelog) 当月页 —— 判据也是交付物，不能只有代码。
