<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo-dark.svg">
    <img src="assets/logo-light.svg" width="144" height="144" alt="extC">
  </picture>
</p>

# extC

[English](README.md) · [快速入门](docs/getting-started.md) · [示例](examples/) · [文档](docs/README.md)

**能在编译期确定的，就不要留到运行期。**

extC 是一门编译到 C11 的过程式语言。你可以用普通函数在构建时生成数据。对于运行时创建的对象，编译器会分析引用关系，决定哪些内存可以一起释放，哪些需要增量垃圾回收。

从 [0.1.5-alpha 的示例](examples/) 开始，可以把筛选、变换和求和写成一条管道。下面的 [完整程序](examples/pipeline.extc) 打印 `29`。编译期展开这些操作，循环中无需构造中间数组。

```extc
use std::console::{println}

fn main() {
    let samples: [5]i64 = [2, -1, 3, 0, 4]
    let total = samples
        |> .filter($ > 0)
        |> .map($ * $)
        |> .fold(i64(0), $1 + $2)
    println(total)
}
```

下文的跨语言图表保留了上次发布的测量结果，不代表本版复测。

## 一百万次循环，运行时还剩什么？

把下面的程序保存为 `fib.extc`。它用 64 位无符号整数计算第 100 万个斐波那契数，结果按 2⁶⁴ 取模。

```extc
@comptime fn fib(n: i64) -> u64 {
    var a: u64 = 0
    var b: u64 = 1
    for i in 0..n {
        let next = a + b
        a = b
        b = next
    }
    return a
}

fn main() {
    println(fib(1000000))
}
```

编译器把 `@comptime` 过程编译成宿主机上的原生代码，在构建时执行。打开生成的 C，可以找到这一行：

```c
static const uint64_t frozen0 = (uint64_t)14197223477820724411ULL;
```

程序启动后直接打印这个值。循环在构建时就跑完了，后续构建还可以复用缓存。

### 和 C++20 比，什么时候值得这样做？

构建并运行宿主机程序有固定成本。只算 100 次时，四种 C++ 配置都更快。算到 100 万次时，extC 禁用缓存的完整构建耗时为 **314 ms**，命中缓存为 **179 ms**。这次最快的 C++ 配置是 GCC 的 `consteval`，耗时 **868 ms**。

![Fibonacci 完整构建耗时，单位为毫秒](benchmarks/results/comptime.svg)

[两份程序](benchmarks/comptime/)使用相同的迭代算法。C++ 用常量初始化强制编译期求值。GCC 和 Clang 的默认求值上限都不足以完成 100 万次循环，图中已放宽限制。计时从启动编译器到生成可执行文件，包含最终编译和链接。

## 分配 500 万个节点，需要多少内存？

答案取决于哪些节点还在被引用。把下面的程序保存为 `nodes.extc`。

```extc
struct node { value: i64 next: ?mut ref node }
struct world { current: ?mut ref node }

fn churn(w: mut ref world, n: i64) {
    for i in 0..n {
        var p = new node
        p.value = i
        p.next = p
        w.current = p
    }
}

fn main() {
    var w: world
    churn(ref w, 5000000)
    var last = w.current
    if last != null { println(last.value) }
}
```

每个节点都指向自己。下一轮覆盖 `w.current` 后，程序就再也访问不到旧节点了，即使它还引用着自己。增量追踪回收器可以回收这样的环。

现在只改一行，让新节点指向上一个节点。两版程序都输出 `4999999`，内存占用却相差很大。

| 赋值 | 循环结束时从 `w.current` 可达的节点 | 峰值 RSS |
|---|---:|---:|
| `p.next = p` | 1 | 3.34 MiB |
| `p.next = w.current` | 5,000,000 | 90.53 MiB |

```sh
./build/extc build nodes.extc
/usr/bin/time -f '%M KiB' ./build/nodes
./build/extc --dump-mir-gc-plan nodes.extc
```

这两版都使用增量回收。再看[循环内的临时数组](tests/runtime/arena_churn.extc)，数组只在本轮使用。编译器为它生成 Arena 分配和清理代码，下一轮可以复用存储。三种写法都用 `new`，无需手动选择分配器。

### GC V2 跨语言实测

从左到右，四项负载分别是短命对象与长期存活表混用、混合尺寸分配、随机指针追逐和循环引用。每列独立缩放，条形越短越好。

![GC V2 运行时间，单位为毫秒](benchmarks/results/memory.svg)

extC 在前两项用时最短，分别为 **75 ms** 和 **107 ms**。随机指针追逐中 C++ 最快。循环引用中 Java 用时 **415 ms**，extC 用时 **432 ms**。

![GC V2 峰值常驻内存，单位为 MiB](benchmarks/results/rss.svg)

循环引用这一列也能看出时间和空间的取舍。Java 的进程峰值为 **480 MiB**，extC 为 **2.60 MiB**，显式断环的 Rust 为 **2.20 MiB**。

两组图表均在 Core Ultra 9 275HX、WSL2 Linux x86-64 上测量，预热一次后取三次计时的中位数。原生程序计时包含进程启动，Java 和 Node.js 在同一进程内预热和计时，其 RSS 包含虚拟机和预热阶段。C++ 和 Rust 使用主动清理版本。上面的 500 万节点示例单独测了七次，取中位数。

[测试方法、工具链和原始数据](benchmarks/README.md) · [六种语言的实现](benchmarks/memory/)

## 快速开始

在 Linux x86-64 或 WSL2 上安装 GNU Make 和 GCC 或 Clang，然后在仓库根目录运行

```sh
make -j4
./build/extc run examples/hello-world.extc
./build/extc run examples/checkout.extc
```

用 `make install PREFIX="$HOME/.local"` 安装，再将 `$HOME/.local/bin` 加入 PATH。生成的原生程序无需虚拟机或独立的 extC 动态库。

在 Windows x64 上将 MinGW-w64 GCC 加入 PATH。若从源码构建，请使用 Windows 版 Python 3.10 或更新版本，在 PowerShell 中运行

```powershell
python tools/windows.py
.\build\extc.exe run examples/hello-world.extc
python tests/run.py
```

使用预编译 ZIP 时，保留同级的 `bin` 和 `stdlib` 目录，将 `bin` 加入 PATH。编译程序仍需 GCC，无需 WSL。

安装[基准依赖](benchmarks/README.md)后，可在本机重新测量并生成 SVG 图表。

```sh
make benchmark-comptime
make benchmark-memory
```

## 继续探索

- [编译期生成数组](tests/comptime/arr.extc) · [派生类型](examples/derived-types.extc) · [泛型](examples/generics.extc)
- [所有权转移](examples/ownership.extc) · [切片与借用](examples/slices.extc) · [存储规划](docs/internals.md)
- [语言教程](docs/language.md) · [标准库](docs/stdlib.md) · [诊断与快速修复](docs/diagnostics.md)

## 项目状态

[extC 0.1.5-alpha](CHANGELOG.md) 支持使用 glibc 的 Linux x86-64 和使用 MinGW-w64 GCC 的 Windows x64。语法、标准库和命令行选项仍可能改变。编译器统一使用带类型的中间表示（MIR），编译失败时不会自动回退。Legacy 已移除。

安装 Python 3 后运行 `make test`，或用 `make check` 验证优化构建与发行目录。参见[贡献指南](CONTRIBUTING.md)和[发布政策](RELEASE.md)。

这个标志由 [extC 程序](assets/source/logo.extc)调用 Cairo 绘制。运行 `make logo` 即可[重新生成](assets/README.md)。

## 许可证

[Apache License 2.0](LICENSE) · [署名](NOTICE)
