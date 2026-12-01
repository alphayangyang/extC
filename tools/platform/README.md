# 平台矩阵：在容器里跑一遍验收

一句话：**判的不是"能不能编过"，是"从零构建 + 跑完一档验收"**。`tools/platform/run.sh` 把
这件事装进容器：每个目标一个官方镜像，镜像里装好那套工具链，把仓库只读挂进去、复制到容器内
`/work`，`make` 出编译器，再按档位跑验收。所以它测的是目标平台自己的 C 编译器与 libc，不是
交叉编译的产物。

## 用法

```sh
tools/platform/run.sh                              # 默认 ubuntu-24.04 与 musl-24.04，tests 档
tools/platform/run.sh --tier build --jobs 4 ubuntu-22.04
tools/platform/run.sh --all                        # 全部目标
tools/platform/run.sh --list                       # 列出目标
tools/platform/run.sh arm64-ubuntu-24.04           # 单个目标（需要 qemu binfmt，见下）
```

选项：`--tier build|tests|ci|smoke`（默认 `tests`）、`--jobs N`（容器内 `make -jN`，默认
`min(nproc, 8)`）、`--list`。退出码：全部 `ok` 才 0；任一 `FAIL` 或 `skip` 是 1（`skip`
也意味着这条判据没跑到）。日志在 `${TMPDIR:-/tmp}/extc-platform/`：`image-<target>.log` 是
镜像构建，`run-<target>.log` 是这一轮的完整输出；失败时脚本打印尾部，日志不删。

## 目标

| 目标 | 基础镜像 | 平台 | `CC` | 额外包装 | 测的是什么 |
|---|---|---|---|---|---|
| `ubuntu-22.04` | `ubuntu:22.04` | linux/amd64 | `gcc` | — | glibc 2.35 / gcc 11，CI 的最低基线 |
| `ubuntu-24.04` | `ubuntu:24.04` | linux/amd64 | `gcc` | — | glibc 2.39 / gcc 13，CI 的当前基线 |
| `ubuntu-24.04-clang` | `ubuntu:24.04` | linux/amd64 | `clang` | `clang` | 同一套 libc 换编译器 |
| `musl-24.04` | `ubuntu:24.04` | linux/amd64 | `musl-gcc` | `musl-tools` | 同一套 gcc 换 libc 头/库（musl） |
| `arm64-ubuntu-24.04` | `ubuntu:24.04` | linux/arm64 | `gcc` | — | aarch64 指令集与调用约定（qemu-user 跑） |

为什么 musl 用 `ubuntu:24.04` + `musl-tools` 而不是 alpine：`musl-gcc` 只换 C 库的头与库，
gcc 版本、辅助工具、shell 都与 24.04 一份，这样"musl 语义"和"发行版用户态"两个变量不混在一起；
alpine 目标在本机装不上工具链，见下面的"已知边界"。

为什么没有 macOS / Windows 目标：那条路要移植运行时（epoll、eventfd、POSIX 路径、
驱动安装），是运行时工作，不是"补齐工具链"能覆盖的，`RELEASE.md` 里仍记为 not supported。
为什么没有交叉编译目标：本项目不支持交叉编译（`RELEASE.md`），矩阵用 qemu 在容器里跑目标
架构，等价于"在目标上构建"。

## 档位

容器内由 `in-container.sh` 分派，档位就是"跑哪一份验收"：

| 档位 | 容器内命令 | 用途 |
|---|---|---|
| `build` | `make -jN` | 只测构建与零警告 |
| `tests`（默认） | `./tests/run.sh` | **平台判据**：380 个正例/反例/trap 与各子系统套件 |
| `ci` | `./check.sh ci` | 与 GitHub Actions 同一份精简正确性集合 |
| `smoke` | `./check.sh smoke` | 更快的一档，含 callgrind/指令数阈值 |

默认档是 `tests` 而不是 `smoke`：`smoke` 里的 `gate-reclaim-perf` / `gate-reclaim-perf-shapes`
是 callgrind 指令数阈值，按作者机（x86_64）标定，aarch64 上 32.9 s 直接红，其余全绿 ——
那是标定口径，不是平台缺陷。所以矩阵不拿性能当平台判据，bench 一律不进。

## 前提与实现

* 要 `docker`（`docker info` 可用）。镜像用 `Dockerfile.apt` 构建，`apt` 段重试四次：
  镜像源抖动不该被记成平台失败（第一次跑 arm64 时就撞上过）。
* `arm64-ubuntu-24.04` 另需 qemu binfmt：`docker run --privileged --rm tonistiigi/binfmt --install arm64`。
  脚本先探测 `docker run --platform linux/arm64 <base> true`，探测失败打印这条命令记 `skip`，不跑。
* 源码以只读挂载进容器（`-v $root:/src:ro`），容器里再 `tar` 复制到 `/work` 构建；工作树一个字节
  都不被写。仓库旁边的 `../extc-docs` 存在时同样只读挂到 `/extc-docs` 并设 `EXTC_DOCS`，
  文档相关检查因此不会跳过。
* 构建后 `grep -c 'warning:'` 必须为 0：容器里有警告按失败记（退出码 2），与 CI 的门槛一致。
* 镜像除了"那套工具链"还装三件**验收工具**，它们不改变平台 cc：`clang`（`tests/cbindgen` 用
  `clang -ast-dump` 读 C 头、`tests/extbind` 的绑定生成器同理，缺它这两套在 ci 档红成"生成失败"）、
  `libcairo2`（`tests/cabi/outframe.extc:18` 要 `dl::open("libcairo.so.2")`，缺它是 FAIL 不是 skip）、
  以及与 clang 同版本的 `libclang-rt-$v-dev`（`-fsanitize=address` 要它；Ubuntu 的 clang 包不拉，
  装不上时那句注释说明 ASan 判据会 skip 而不是静默通过）。
* `in-container.sh` 在复制完工作树后 `git config --global --add safe.directory '*'`：复制品保留宿主
  uid、容器里跑 root，不加这句 `git ls-files` 会被「dubious ownership」拒，`check_tree.py` 与
  `check_doc_facts.py` 就会把一堆 uid 问题报成平台假红（实测 81 个"文档里有源码里找不到的 API 名"）。
* 超时：镜像构建 30 分钟、容器内验收 60 分钟，到点记失败并打印日志路径 —— 挂住不应该是
  "再等等"。

## 结果（2026-12-01）

宿主：WSL2 / 6.18.58.1-microsoft-standard-WSL2 / x86_64 / 24 核；docker 29.1.3；
`ubuntu:24.04` 里 gcc 13.3.0、glibc 2.39；arm64 经 qemu-user（binfmt `qemu-aarch64`）运行。

| 目标 | 结果 | 墙钟 | `./tests/run.sh` |
|---|---|---|---|
| `ubuntu-22.04` | ok | 1m32s | 通过 380，失败 0 |
| `ubuntu-24.04` | ok | 1m37s | 通过 380，失败 0 |
| `ubuntu-24.04-clang` | ok | 1m39s | 通过 380，失败 0 |
| `musl-24.04` | ok | 1m37s | 通过 380，失败 0 |
| `arm64-ubuntu-24.04` | ok | 13m09s | 通过 380，失败 0 |

`tests` 档在容器里从零构建并跑完 `./tests/run.sh`；arm64 慢是 qemu 的用户态翻译，不代表真机。
上面的表是最终镜像（装了下面那三件验收工具）上重跑的一轮。

`ci` 档（`./check.sh ci`，与 GitHub Actions 同一份集合）后来也在容器里跑过，三个 CI 目标全绿：

| 目标 | 结果 | 墙钟 |
|---|---|---|
| `ubuntu-22.04` | 通过 99，失败 0 | 1m37s |
| `ubuntu-24.04` | 通过 99，失败 0 | 1m37s |
| `ubuntu-24.04-clang` | 通过 99，失败 0 | 1m45s |

musl 与 aarch64 只跑 `tests` 档：`ci` 档是"CI 上跑什么"的集合，CI 上只有那三个目标。

### 这一轮抓到的真 bug

矩阵先当了一次诱饵。下面按抓到它的档位分组：五条在 `tests` 档（本机 gcc + glibc 全绿时看不出来），
五条在 `ci` 档（换成 clang 与精简正确性集合之后才露头）。

**`tests` 档**

1. **musl 的 `<sys/sendfile.h>` 会拉进 `<unistd.h>`**，与生成的 C 自己声明的 `read`/`write`
   冲突，cc 报 `conflicting types for 'read'`。修法：运行期文本只 `#include <sys/types.h>` 并
   自己声明 `extern ssize_t sendfile(int, int, off_t *, size_t);`。
2. **容器里 `setarch -R` 被 seccomp 拦**（`failed to set personality`），14 个套件的重挂守卫
   因此整支失败。修法：守卫从"命令在不在"改成"真的执行一次 `setarch $(uname -m) -R true`"。
3. **ASan 探针只试"编得过"**：`musl-gcc` 能链上 glibc 编的 `libasan`，运行期报
   `Error loading shared library libasan.so.8`。修法：探针改成 `${CC:-cc}` 编 + 真的跑一次，
   并单独识别 loader 错误 ⇒ 记 skip，而不是把环境缺失算成失败。
4. **clang 的 `-Werror` 抓到两处**：`src/back/bufrt.h` 末尾缺换行（`-Wnewline-eof`）、
   `src/check/check_top.c` 里 `eFixed` 只增不读（`-Wunused-but-set-variable`）。
5. **发射出的回收运行期文本里有一处 `-Wmisleading-indentation`**：`60-mark.inc` 里三行被
   续行符拼成一条逻辑行（注释 + `if` + 声明），gcc 不报、clang 报。修法：去掉无意义的续行符，
   让三条语句各自成行、缩进一致。

**`ci` 档**

6. **合语言预算的长表达式链在 clang 下编不过（产品 bug）**：`tests/sugar/sugar_long_chain.extc` 是
   1500 个操作数的左结合链（语言侧预算 `EXPR_DEPTH_LIMIT = 2048`，src/check/check_expr.c:30），
   `genBin` 每层都发 `(l op r)` ⇒ 生成的 C 嵌套 1500 层括号，clang 默认 `-fbracket-depth=256`
   直接拒收（`use -fbracket-depth=N to increase maximum nesting level`），gcc 没有这个上限所以
   一直绿。修法（src/back/cg/60-structural-eq.inc）：同一左结合算符的**左脊**发成扁平形式
   `a + b + c` —— C 里它的分组与 `((a + b) + c)` 相同，少掉的只是括号；比较符不扁平（`a < b < c`
   会撞 `-Wparentheses`），右半边永远走 `genExpr`（已自带括号）⇒ 不涉及优先级推断、不改分组、
   不改求值顺序。效果：生成物最大括号嵌套 1500 → 4；`tests/sugar/run.sh` 新增 §3b 直接量生成物
   的嵌套（≤ 64）而不是靠"某个 cc 恰好能编过"，并用「关掉扁平化」注入反证过它会红（报 1499 > 64）。
7. **镜像缺 `clang` 这个验收工具**：`tests/cbindgen`（`clang -ast-dump` 读 C 头）与 `tests/extbind`
   的绑定生成器在 gcc 镜像里直接 `FileNotFoundError: [Errno 2] ... 'clang'`，两套各红一片
   （extbind 一场 7 条判据连锁）。修法：镜像是"构建 + 验收"环境，把 clang 当验收工具装进去；
   平台 cc 仍只由 `CC` 决定。CI 的 gcc runner 恰好自带 clang，矩阵不依赖这种"恰好"。
8. **镜像缺 clang 的 compiler-rt**：Ubuntu 的 clang 包不拉 `libclang_rt.asan-*.a`，`-fsanitize=address`
   在链接时就失败（`cannot find .../libclang_rt.asan_static-x86_64.a`），`tests/reclaim-shapes/hole_c`
   的 ASan 格红成"生成或编译失败"。修法：镜像按 `clang --version` 解出的主版本装
   `libclang-rt-$v-dev`（装不上则注释说明该格会 skip）；`hole_c` 的 ASan 格改成先过
   `tests/asan-probe.sh`（缺运行时 ⇒ skip 并说原因，不是 FAIL —— 缺件不是悬垂）。
9. **镜像缺 `libcairo2`**：`tests/cabi/outframe.extc:18` 的 `dl::open("libcairo.so.2")!` 在缺库的
   容器里 trap（`the variant was asserted to hold a value but is none or failure`），整套 cabi 红。
   修法：镜像与 CI 都装 libcairo2；这属于"验收需要的运行期库"，与平台无关。
10. **git 属主把平台判据变成 uid 判据**：容器把宿主树按原 uid 复制到 `/work` 却以 root 跑，
    `git ls-files` 被「dubious ownership」拒；`check_tree.py` 报"有转储入库"、`check_doc_facts.py`
    报 81 个"文档项目里有源码里找不到的 API 名"（reference/stdlib.md 的 `json::value`、`std::hash`…）
    与 README.md 的 `io::reader::nextInt` —— 全是假红。修法：`in-container.sh` 复制后
    `git config --global --add safe.directory '*'`（只影响这个一次性容器）；也在容器里做过反证：
    加上之后 `python3 tools/check_doc_facts.py --project` 直接绿。

## 已知边界

* **alpine 目标没有进矩阵**：本机在 `alpine:3.20` 里 `apk add build-base` 会卡住 —— 停在
  `Installing gcc (13.2.1_git20240309-r1)`，`/usr/lib/gcc` 长到 16.7 MB、CPU 0.04%、
  十余分钟无进展；同机同时段 alpine 索引 1 s、`apt` 装 `build-essential` 40 s 正常 ⇒ 不是网络，
  是这台机器上镜像层解包的问题。musl 语义已由 `musl-24.04` 覆盖，所以不保留一个跑不起来的目标。
* **qemu 不是真机**：它验证 aarch64 的指令集与调用约定（编译器与 libc 都在 arm64 容器里编），
  不覆盖真机的时序、页大小之外的细节与性能；性能不在矩阵的判据里。
* **手动档**：要拉镜像、装工具链，arm64 还要 binfmt，成本与 CI 的分钟预算不匹配。CI 是
  `.github/workflows/ci.yml` 的三个原生 runner 作业（ubuntu-22.04/gcc、ubuntu-24.04/gcc、
  ubuntu-24.04/clang）；musl 与 aarch64 留在这里，提交前/发布前手动跑。
* **只测 Linux**：目标表里没有 Windows/macOS，理由见上。
