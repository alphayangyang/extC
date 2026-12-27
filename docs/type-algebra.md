# 自定义类型与编译期过程

用 `type` 给数据独立的身份，选择表示、合法值和可用操作。编译期可以判定的值域条件会提前检查。依赖运行期数据的构造仍需要验证。

本页每个完整例子都可以单独保存为 `main.extc`，在仓库根目录用 `./build/extc --run main.extc` 运行。以下使用默认 MIR 后端。

## 用一个机器字区分两种含义

颜色和用户编号都可以用一个 `u32` 存储，却不能相互代入。颜色要用位操作，只向基础类型借用这几个操作就够了。

```extc
type color = u32
type userId = u32
impl color { use |, &, == }

fn paint(tint: color, who: userId) {
    println(f"#{who} color={u32(tint)}")
}

fn main() {
    let red: color = 0xff0000
    let blue: color = 0x0000ff
    paint(red | blue, 7)
}
```

输出

```text
#7 color=16711935
```

`let red: color = 0xff0000` 的类型由上下文给出。已有的 `u32` 变量要用 `color(x)` 显式构造，取回基础值用 `u32(red)`。这些转换保留原生标量布局，无须装箱、存储运行期类型标签或查找方法表。整数、浮点与布尔标量都能派生。

下面一行有意把两种同宽身份混用。编译器会拒绝。

<!-- must-fail -->
```extc
type color = u32
type userId = u32
fn paint(c: color) {}
fn main() { let who: userId = 7 paint(who) }
```

| 写法 | 外部模块拥有的权限 |
|---|---|
| `type color = u32` | 可以命名、构造和解构 |
| `type ticket: u64` | 可以命名和传递。直接构造和解构由定义模块控制 |
| `@private type slot = u32` | 名字仅在定义模块可见 |

例如定义者可以公开 `issue(n: u64) -> ?ticket`，保留签发规则，按需单独公开读取函数。调用方传入一个封装类型给泛型过程，不会把定义者的权限转交给该过程。表示权限也限制零初始化、显示和对外接口。

名字按使用它的文件解析。当前模块的声明优先，其次是 `use palette::{color}` 或 `use palette::*` 明确打开的名字，再次是直接导入模块提供的公开类型名。同一声明经多条路径导入只算一次。同级候选冲突时写 `palette::color`。跨模块继续提供一个类型名时，可用 `pub use palette::{color}`。

## 一元运算

```extc
type evalScore = i64
impl evalScore { use +, - }

fn reverse<T: caps.neg>(x: T) -> T { return -x }

fn main() {
    let score: evalScore = 7
    println(+score, " ", reverse(score), " ", score - 2)
}
```

输出

```text
7 -7 5
```

| 前缀 | 派生声明 | 能力 | 基础类型 |
|---|---|---|---|
| `+x` | `use +` | `caps.pos` | 整数、浮点 |
| `-x` | `use -` | `caps.neg` | 整数、浮点 |
| `~x` | `use ~` | `caps.bitNot` | 整数 |
| `!x` | `use !` | `caps.not` | 布尔 |

一元运算保留类型身份。对派生布尔值取反仍得到该派生类型。后缀 `x!` 继续表示解包或断言。整数取负沿用原位宽的回绕语义。

`use -` 同时转发二元减法和父类型可用的一元取负，`use +` 同理。手写二元方法只提供二元能力。每一层派生都需要显式开放对应操作。编译器目前保守拒绝带 `where` 约束的取负、按位取反与逻辑取反转发。需要特殊值域规则时，可以写返回可选值的函数来处理。

## 限定合法值

```extc
type digit = u8 where n => n <= 9

fn guarded(n: u8) -> ?digit {
    if n > 9 { return none }
    return some(digit(n))
}

fn main() {
    let d: digit = 7
    println(f"{d} {guarded(8)!}")
    if let none = digit::tryFrom(10) { println("out of range") }
}
```

输出

```text
7 8
out of range
```

- 已知数值用 `digit(7)` 或上下文中的 `7`。写成 `digit(10)` 会在编译时报错。
- `guarded` 返回之前已经排除了大于 9 的值，因此构造无需再比较一次。对可变变量的写入或可能改变它的借用会使相应的旧证据失效。
- 证据不足时用 `digit::tryFrom(n)`，得到 `?digit`。参数只求值一次，能证明的条件不产生动态检查。实际输入不合法时返回 `none`。
- `@comptime let ok = digit::tryFrom(7)` 在构建时得到 `some(7)`。参数可以是编译期计算的结果，包括自定义字面量。运行期输入仍要在普通函数中处理。
- `where` 支持整数、布尔、常量比较、位掩码与逻辑组合。多层约束取交集。对复杂格式，可把表示封装在模块里，用普通函数验证后构造。

`impl digit { use ==, < }` 可以选用比较。直接沿用加法需要证明结果仍在值域内。若做不到，应由类型作者约定溢出、取模或失败语义。

## 自己定义字面量和匹配键

字节串不一定成为运行期字符串。下面把三种名字在构建期解析为稀疏的单字节编码。匹配只用三个合法值就能穷尽。

```extc
type job = u8 where n => n == 1 || n == 4 || n == 9

impl job {
    @comptime fn literal(s: slice<u8>) -> ?job {
        if s == "idle" { return some(job(1)) }
        if s == "read" { return some(job(4)) }
        if s == "write" { return some(job(9)) }
        return none
    }
}

fn cost(x: job) -> i32 {
    return match x { "idle" => 0, "read" => 2, "write" => 3 }
}

fn main() {
    let task: job = "read"
    println(cost(task))
}
```

输出

```text
2
```

`@comptime fn literal` 接收字符串内容。`@comptime fn numberLiteral` 接收完整数字拼写，保留进制前缀、下划线、尾零、指数和一元负号，整数可以超过 64 位。输入类型都是 `slice<u8>`，返回 `T`、`?T` 或 `result<T, E>`。隐式使用时，构建失败会定位到字面量。显式调用过程时保留它的返回类型。

两种拼写若解出同一个值，作为两个匹配分支就会冲突。只检查语法和类型的命令不执行用户的值级构建过程。要检查依赖这些过程结果的字面量和匹配分支，请实际构建，例如运行 `./build/extc --check-c main.extc`。

## 封装数组、记录、和类型或引用

```extc
type packet = [4]u8
type tagged<T> = T

fn main() {
    let raw: [4]u8 = [1, 2, 3, 4]
    let p = packet(raw)
    let t = tagged<packet>::of(p)
    let bytes = packet::repr(tagged<packet>::repr(t))
    println(bytes[3])
}
```

输出

```text
4
```

`T::of(x)` 和 `T::repr(v)` 分别跨越一层表示边界。直接读取返回的表示不会获得对内部槽位的额外写权限。需要转移资源时写 `T(move x)` 或 `T::repr(move v)`。移动后，原位置必须重新初始化才能再次读取。`take` 会在原处留下合法空值，因此只对有相应能力的可写位置开放。

编译器会保留底层存储的借用和释放义务。封装一个可变切片并不能消除既有别名。复合表示走单字段记录布局，与 C 互操作时请核对调用约定。

## 用过程创建新类型

```extc
@comptime fn pair(T: type) -> type {
    return struct { first: T second: T }
}

@comptime fn block(T: type, n: i64) -> type {
    return struct { ...pair(T), data: [n]u8 }
}

type event<T> = | idle | send(T)
@comptime fn action(T: type) -> type {
    return | ...event<T> | pairSum(T, T)
}

fn next() -> action(i32) { return pairSum(3, 4) }

fn main() {
    let p: block(i32, 2) = { first: 1, second: 2, data: [6, 8] }
    let n = match next() { idle => 0, send(x) => x, pairSum(x, y) => x + y }
    println(p.data[0], " ", n)
}
```

输出

```text
6 7
```

`...pair(T)` 与 `...event<T>` 按声明顺序拼接可见字段或变体，方法与资源协议不会自动拼接。和类型的第一个变体前也要写 `|`。同一过程以相同的类型和值参数构造出的类型身份相同。两个过程即使产生一模一样的字段，也可以各自持有独立身份。

在需要固定布局的生成器中，可以查询 `T.size`、`T.align` 和 `f.offset`。这些数来自目标 C 编译器，单位为字节。仅在需要布局的编译中执行探测，交叉编译时无需运行目标程序。

## 约束泛型并生成专用过程

```extc
type score = i32
impl score { use + }
type countable = { (i32 | score) & caps.add & caps.copy }

fn twice<T: countable>(x: T) -> T { return x + x }

fn scale(T: countable, n: i64)(x: T) -> T {
    var y = x
    @comptime for i in 0..n { y = twice(y) }
    return y
}

fn main() {
    let timesEight = scale(score, 3)
    println(timesEight(5))
}
```

输出

```text
40
```

`{...}` 声明类型集合。可以取并集 `|`、交集 `&`、差集 `-`，用 `*` 代表全集。成员可以是具体类型、其他集合、`caps.add` 这样的能力或已经实现的 trait。用 `T in countable` 检查成员关系，用 `@comptime if` 只展开选中的分支。能力描述可调用性，例如 `caps.add` 要求两个同类型的值能相加为该类型。结合律、交换律需要由使用者另行保证。

`scale(score, 3)` 在编译期选择类型和次数，生成一个接收 `score` 的函数。也可直接写 `scale(score, 3)(5)`。三次操作按原有顺序展开，仍检查类型、资源和引用的有效性。展开有预算，长度大或只有运行时才知道时可以用普通循环。

### 批量搬动元素

`T.caps.plainCopy` 允许把一段已初始化的 `T` 用同类型的 `copyInto` 搬动，移出有效范围的原槽无需逐个清理。例如容器在数组中间插入时，目标与源可以重叠。选用哪条路径在实例化时就已确定。

```extc
fn shift<T>(data: mut slice<T>, first: i64, end: i64) {
    @comptime if T.caps.plainCopy {
        copyInto<T>(data[first + 1..], data[first..], end - first)
    } else {
        var i = end
        while i > first {
            let _ok = elemPut<T>(data, i, elemTake<T>(data, i - 1))
            i = i - 1
        }
    }
}

fn main() {
    var a: [4]i64 = [10, 30, 40, 0]
    shift<i64>(a[..], 1, 3)
    a[1] = 20
    println(a[0], " ", a[1], " ", a[2], " ", a[3])
}
```

输出

```text
10 20 30 40
```

这里要求 `0 <= first <= end < data.len`，且 `data[end]` 是预留的空槽。容器还要负责检查借用、使旧视图失效并维护有效长度。类型能力不取消这些责任，也不允许按字节构造任意值。

* 整数、浮点和布尔基础类型，以及仅由这些类型构成的非空定长数组和普通记录可以通过。泛型字段代入具体类型后递归判断。
* 引用、视图、带访问版本的内联存储、派生类型（含有值域约束的类型）、和类型、闭包及具有自定义复制、移动或清理协议的值都会保留逐元素路径。编译器无法确认的布局也保守处理。
* `T.caps.trivialCopy` 只描述单个值的复制。例如只读视图可以浅拷贝描述符，但容器移动槽位时仍要处理借用信息，所以其 `plainCopy` 为假。

共享标准库可在泛型自由函数的 `@comptime if` 使用 `plainCopy`。Legacy 只在这个位置支持编译期分支，按具体类型选择后检查函数体。完整的类型过程和泛型方法特化仍需 MIR。

### 从视图批量追加

`buf<T>` 和 `vector<T>` 都提供 `extend(src)`。它在追加前取源视图的长度。来源可以是同一个容器的全部或部分内容。

```extc
use std::data::vector

fn main() {
    var a: [4]i64 = [1, 2, 3, 4]
    var v = vector::from(a[..])
    v.extend(v.view()[1..3])
    var w = v.clone()
    v.release()
    println(w.len(), " ", w[4], " ", w[5])
}
```

输出

```text
6 2 3
```

* 追加空视图不改变存储。需要搬迁时，先将追加段复制到新预留的尾部，再分块搬动旧元素。自追加不需要另建一份临时数组。
* `extend`、`vector::from` 和 `clone` 都从借用位置复制元素。存在 `@copy` 时按顺序逐个调用。独占元素请用 `push(take x)` 显式转移。元素自身携带的引用或视图仍受各自的有效期限制。
* 在 MIR 中，原地追加保留原视图及其长度。搬迁会使旧视图失效，活跃的 `borrow()` 守卫阻止搬迁。Legacy 保守地拒绝在可能搬迁的操作之后再次读取旧视图。
* 存储的类型约束仍然生效。例如原始预留无法为每个槽建立派生类型的值域证明，不能通过 `plainCopy` 绕过这条限制。

默认 MIR 支持在较短的内层作用域里先执行 `var w = v.clone()`，再将 `w.view()` 追加到外层整数容器 `v`。Legacy 的跨函数检查有时会把搬迁时保存的新存储误认成这个输入视图，因而拒绝 `v.extend(w.view())`。需要同时兼顾 Legacy 时，可以把两个容器放到同一作用域。如果只是希望重复当前元素，直接用 `v.extend(v.view())` 即可。

### 把一行数据交给外层容器

`vector<T>` 独占自己的存储。把一个已有的数组加入另一个数组时，`take row` 转移整行，给原变量留下可以继续使用的空数组。

```extc
use std::data::vector

fn main() {
    var row = vector<i64>::new()
    row.push(i64(42))
    var table = vector<vector<i64>>::new()
    table.push(take row)
    println(row.len(), " ", table.view()[0].view()[0])
    row.push(i64(7))
    println(row[0], " ", table.view()[0].view()[0])
}
```

输出

```text
0 42
7 42
```

需要保留原来的行时，可用 `table.push(row.clone())` 复制其中的整数。改用 `table.extend(table.view())` 会要求从借用位置复制独占的整行，编译器会拒绝。

## 按字段构造、按名字分派

```extc
struct row { id: i32 value: i64 }

fn copyRow(T: type)(x: ref T) -> T {
    @comptime assert(T.fields.complete, "all fields must be visible")
    return T{ @comptime for f in T.fields => x.(f) }
}

fn indexOf(T: type)(key: slice<u8>) -> i64 {
    return match key {
        @comptime for f in T.fields : f.name => f.index,
        _ => -1
    }
}

fn main() {
    let r = row{ id: 4, value: 7 }
    let copy = copyRow(row)(r)
    println(copy.value, " ", indexOf(row)("value"))
}
```

输出

```text
7 1
```

`f.name`、`f.type`、`f.index` 和 `x.(f)` 分别对应字段名、类型、从零开始的声明下标和实际字段。只有可见字段参与遍历。需要完整结构时先检查 `T.fields.complete`。同理可用 `T.variants` 与 `v.payloads` 展开和类型的匹配和构造。字段名在编译期已知，输入字符串仍在运行时匹配，不要求在程序中保留反射表。

生成的代码还可以查询 `T.representation`、`T.element`、`T.len`、`T.isScalar` 和 `T.caps.copy` 等属性。生成过程只通过受检查的表达式、语句、构造参数和匹配分支进入 MIR。

## 让自己的类型参与插值

```extc
type letter: u8
impl letter {
    @display
    fn display(self: ref letter, out: mut ref [1]u8) -> i64 {
        out[0] = u8(*self)
        return 1
    }
}

fn main() {
    let c = letter(65)
    println(f"letter={c}")
}
```

输出

```text
letter=A
```

`@display` 可以借出只读字节视图，也可以向固定长度的字节数组写入并返回使用的字节数。长度必须在缓冲区内。公开标量没有自定义方法时可使用基础值的显示方式。

立即传给 `print` 或 `println` 的插值，在保证求值顺序、视图稳定性和资源清理时可分段输出。每个槽只求值一次。保存插值结果、需要自定义拼接或无法证明借用稳定时会构造字符串。

## 标准库里的完整用法

### 双字整数、定点数和数组运算

```extc
use std::num::decimal
use std::num::u128
use std::num::lanes

fn main() {
    let wide: u128 = 18446744073709551616
    let price: decimal = 12.30
    let a: [4]u32 = [1, 2, 3, 4]
    let total = lanes::dot(u32, 4)(a, a)
    println(f"{wide + 1} {price * 2.00} {total}")
}
```

输出

```text
18446744073709551617 24.60 30
```

`u128` 用两个 `u64` 表示，`decimal` 用 `i64` 表示百分之一单位。`lanes::dot` 的类型和长度在编译期确定。目标 C 编译器根据实际操作和目标架构选择机器指令。

### Unicode 标量、UTF-8 文本和正则

```extc
use std::text::rune
use std::text::utf8
use std::text::regex

fn main() {
    let title: utf8 = "A嗨😃"
    let hi: rune = "嗨"
    let pattern: regex = "^[A-Z][0-9]+$"
    println(title.byteLen(), " ", title.count(), " ", title.read(1)!.value == hi)
    println(f"{title.sub(1, 4)!} {pattern.matches("A42")}")
    for ch in title.subScalars(1, 3)! {
        println(ch, " ", ch.width())
    }
}
```

输出

```text
8 3 true
嗨 true
嗨 3
😃 4
```

`rune` 是一个 Unicode 标量，`utf8` 是有效的 UTF-8 字节序列。这里共有 8 字节、3 个标量。`sub` 按字节偏移切片，截断一个标量会返回 `none`。`subScalars` 按标量序号切片。遍历文本会依次得到 `rune`，遍历 `title.bytes()` 则得到 `u8`。正则匹配按字节进行，字面量在构建时生成状态表。

### 在字节偏移和标量序号之间换算

下面的输入以两个完整标量开头，最后两个字节只给出了下一个标量的开头。`validPrefix` 返回最长完整前缀的字节长度。需要继续读取时，可以保留末尾的未完成字节，等下一批输入到达后再验证。

```extc
use std::text::utf8

fn main() {
    var data: [6]u8 = [0x41, 0xe5, 0x97, 0xa8, 0xf0, 0x9f]
    let n = utf8::validPrefix(data[..])
    let text = utf8::from(data[0..n])!
    data[0] = 0
    println(n, " ", text.byteLen(), " ", text.count())
    println(text.byteOffset(2)!, " ", text.scalarIndex(4)!, " ", text.isBoundary(2))
    println(text.scalarAt(0)!, " ", text.readBefore(4)!.value)
}
```

输出

```text
4 4 2
4 2 false
A 嗨
```

`utf8::from` 复制并验证输入，所以后来覆写原数组不会改变文本。字节偏移和标量序号都从 0 起算。偏移 2 落在“嗨”内部，不能作为切点。偏移 4 是文本末尾，可以作为半开区间的右端，也可以传给 `readBefore` 读取前一个标量。

`sub(lo, hi)` 用字节边界，`subScalars(lo, hi)` 用标量序号。两者都借用现有文本。`byteOffset`、`scalarIndex` 和 `scalarAt` 需要扫描前缀，顺序处理时用 `for ch in text` 只需一次遍历。这里统计的是 Unicode 标量，组合字符和表情序列可能包含多个标量。

### 把配置文件解成自己的记录

```extc
use std::json
use std::json::codec

type digit = u8 where x => x < 10
struct item { id: i32 score: digit }

@comptime fn initial() -> item {
    var pool: [8]json::node
    return codec::decode(item)("{\"score\":9,\"id\":42}", pool[..])!
}

fn main() {
    let x = initial()
    var out: [64]u8
    let n = codec::encode(item)(x, out[..])!
    println(out[..n])
}
```

输出

```text
{"id":42,"score":9}
```

此例把解析放在构建期，运行时直接读取初始化后的记录。动态输入也可以调用同一套 `codec::decode(item)`。字段顺序任意，每个字段必须恰好出现一次，`score` 的值域仍然有效。需要自定义格式时实现 `codec::Reader` 或 `codec::Writer`。

更多用法见[数值、文本与 JSON 接口](value-libraries.md)。
