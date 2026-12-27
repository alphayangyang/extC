# 数值、文本与 JSON 接口

[自定义类型与编译期过程](type-algebra.md) 有可以直接运行的程序。本页用 `use std::num::decimal`、`use std::text::utf8` 这样的引入方式。模块名和主要类型同名时，`let x: decimal = 1.20` 指类型，`decimal::parse(s)` 调用模块的过程。

## 整数、浮点和定点

### 128 位无符号数

[`std::num::u128`](../stdlib/std/num/u128.extc) 提供由两个 `u64` 构成的值。加、减、乘按模 2¹²⁸ 计算。支持比较、位运算、整数除法和余数。移位参数是 `u64`，须小于 128。除数为零或位移越界会触发错误。

| 入口 | 结果 |
|---|---|
| `u128::from(x)`，`u128::ofWords(lo, hi)` | 从一个无符号字，或按低字、高字顺序构造 |
| `v.low()`，`v.high()` | 取低字、高字，顺序与机器字节序无关 |
| `v.clz()`，`v.ctz()`，`v.popcount()` | 前导零、末尾零、置位的个数 |
| `v.complement()` | 全部 128 位逐位取反 |
| `u128::divRem(v, d)` | 一次得到 `quotient` 和 `remainder` |
| `u128::parse(s)` | 返回 `?u128`。支持十进制及带 `0x`、`0o`、`0b` 前缀的数，下划线只能在数字之间。符号、空白或溢出会失败 |
| `u128::writeDecimal(v, out)` | 写十进制到字节切片，返回 `?i64` 字节数。39 字节足以容纳最大值 |

`literal` 和 `numberLiteral` 让字符串及数字字面量使用同一个解析器。`display` 负责直接打印和插值。需要控制输出缓冲时可直接调用写入过程。

### 两位定点数

[`std::num::decimal`](../stdlib/std/num/decimal.extc) 的 `decimal` 表示以 0.01 为最小单位的精确值。范围为 −92233720368547758.08 至 92233720368547758.07。

- `decimal::fromRaw(123)` 表示 1.23，`decimal::raw(v)` 把值还原为整数单位。
- `decimal::parse(s)` 和字面量都按十进制数字解析，支持指数。小数位过多时只有舍去的部分全为零才能接受。输出用 `decimal::writeDecimal(v, out)`，21 字节可覆盖全部值，包括负号和小数点。
- `tryAdd`、`trySub`、`tryMul`、`tryDiv` 返回 `?decimal`。溢出、除以零、结果无法精确落在百分之一单位上时返回 `none`。对应的四则运算符会在失败时中止。
- 自己定义计量单位时，`parseScaled(s, scale)` 返回 `?i64`，`writeScaled(raw, scale, out)` 写出固定小数位并返回 `?i64` 字节数。`scale` 取 0 到 18。

### 需要保留位型的浮点数

[`std::num::bits`](../stdlib/std/num/bits.extc) 的 `to32`、`from32` 在 `f32` 与 `u32` 间保留位型。`to64`、`from64` 适用于 `f64` 与 `u64`。例如负零与正零的符号位不同。只有相应的基础类型可直接使用这些操作。

[`std::num::real`](../stdlib/std/num/real.extc) 的 `parse32`、`parse64` 接收完整的 JSON 数字，直接按目标精度取最近值，居中时选偶数。保留负零和次正规数。词法无效或溢出为无穷时返回 `none`。

`write32(v, out)`、`write64(v, out)` 选择能按相同精度读回原位型的最短有效数字。24 字节足够容纳任一有限值。非有限值或缓冲区不足时返回 `none`，不修改输出。固定小数位的显示需求可用 `std::io` 的 `fmtF`，它对实际的二进制值舍入，正好一半时向远离零的方向取值。

### 自己实现更宽的字和定长运算

[`std::num::word`](../stdlib/std/num/word.extc) 操作 `u64` 或双字 `pair`。后者的两个字段依次是 `lo` 和 `hi`。

- `addCarry(a, b, carry)`、`subBorrow(a, b, borrow)` 返回 `step`，其中 `value` 是低 64 位，`overflow` 是进位或借位。
- `mulFull(a, b)` 返回两个单字相乘的完整 128 位结果。`mulHigh(a, b)` 只取高字。
- `add`、`sub`、`mul` 计算双字结果的低 128 位。`shl` 与 `shr` 以零填充，位移达到 128 时结果为零。上层的 `u128` 运算符对位移有更严格的范围要求。

[`std::num::lanes`](../stdlib/std/num/lanes.extc) 使用固定数组。以 `lanes::add(u32, 4)(a, b)` 为例，第一组参数确定元素类型和长度，第二组提供实际数组。可用逐元素操作有 `add`、`sub`、`mul`、`div`、`bitAnd`、`bitOr`、`bitXor`。数组元素须可平凡复制，并支持对应运算。

`map` 和 `zip` 分别对一个或两个数组逐项调用给定函数。`sum` 和 `dot` 对非空数组从左到右求和或点积。回调顺序及检查语义保留，机器向量指令由目标编译器决定。动态多维视图的形状可以用 `std::nd` 的 `sameShapeAdd(dst, src)` 比较。

## 字节、标量和文本

| 类型 | 适用场景 | 计量方式 |
|---|---|---|
| `u8`、`[N]u8`、`slice<u8>` | 原始数据、固定缓冲、借用字节 | 字节 |
| `string` | 需要追加或修改的字节串 | 字节，调用 `view()` 借用当前内容 |
| `rune` | 单个 Unicode 标量 | 一个标量占 1 至 4 个 UTF-8 字节 |
| `utf8` | 验证过且不可变的 UTF-8 文本 | 字节下标，标量计数需扫描 |

### 可编辑的字节串

[`std::text::string`](../stdlib/std/text/string.extc) 的 `from`、`clone` 和按值复制都保存独立字节。长度不超过 16 时内容保存在值里，`capacity()` 返回 0，表示没有外部预留。`withCap(n)` 明确申请外部缓冲，最小容量为 16。空串和字节 0 都是正常数据。

```extc
use std::text::string

fn main() {
    var name = string::from("abc")
    name.insert(1, name.subView(1, 3))
    println(name.view())
}
```

这里插入的是编辑前的 `bc`，结果为 `abcbc`。`append`、`insert`、`replaceFirst` 和 `replace` 可以读取来自当前串的子区间。`replace` 从左向右处理互不重叠的匹配，空模式或未命中返回 0，保持原串和视图有效。`subView(lo, hi)` 把两端限制在 0 到长度之间，逆序返回空视图。`sub` 则复制同一段内容。

保存视图时也要保存所有者。原地追加不会延长已有视图，搬迁、移位和销毁会使旧视图失效。想让数据独立于这些操作可以用 `snapshot()`。如需在借用期内禁止搬迁，可用 `borrow()` 的守卫。`std::mem::copy(dst, src)` 允许前后重叠，目标不足时返回 -1 且不写入。

### Unicode 标量与文本

[`std::text::rune`](../stdlib/std/text/rune.extc) 排除代理区和大于 U+10FFFF 的值。`rune::tryFrom(n)` 检查动态整数。字符串字面量必须恰好解出一个标量。`c.width()` 给出编码长度，`rune::encode(c, out)` 在容量足够时写入并返回字节数。`rune::decode(s, off)` 从字节下标开始解一个标量，返回 `?decoded`，字段为 `value` 和 `width`。

[`std::text::utf8`](../stdlib/std/text/utf8.extc) 的 `valid(s)` 只做检查。`validPrefix(s)` 给出最长完整前缀的字节数。例如 `A` 后紧跟一个只收到前两个字节的“中”，它返回 1。截断和非法编码都会在无法解码的标量开头停下。`from(s)` 验证并保存独立快照，`fromRune(c)` 从单个标量构造。

### 选择文本下标

给定 `let v: utf8 = "A嗨😃"`，字节边界依次是 0、1、4、8，标量边界依次是 0、1、2、3。所有下标从 0 开始，区间左闭右开。

| 用法 | 结果 | 代价 |
|---|---|---|
| `v.bytes()`、`v.byteLen()` | 只读字节视图、字节数 8 | 常数时间 |
| `v.isBoundary(2)`、`v.isBoundary(8)` | `false`、`true`，末尾也是边界 | 常数时间 |
| `v.read(1)`、`v.readBefore(4)` | 分别从 1 向后读、从 4 向前读，均得到“嗨”和字节数 3 | 常数时间 |
| `v.sub(1, 4)` | 包含“嗨”的子文本 | 常数时间 |
| `v.count()` | 标量数 3 | 扫描全文 |
| `v.byteOffset(2)`、`v.scalarIndex(4)` | 边界互转，得到 4 和 2 | 至多扫描到该边界 |
| `v.scalarAt(2)`、`v.subScalars(1, 3)` | 标量“😃”、子文本“嗨😃” | 至多扫描到所需标量或区间终点 |

读取、换算和切片返回可选值。越界、逆序或切入编码内部时返回 `none`。末尾可用于切片和边界换算，向后已无标量可读。两种切片都共享不可变存储。标量数无法表示字形数量或屏幕宽度，例如 `"é"` 包含字母 e 和组合重音两个标量。

顺序处理时用 `for ch in v` 逐个得到 `rune`，或用 `for b in v.bytes()` 获得字节。需要位置信息时，`var it = v.iter()` 创建独立的 `runeIter`。每次 `it.next()` 返回 `true` 后，用 `it.value()` 和 `it.byteOffset()` 读取当前标量及其在这段文本中的起始字节下标。整趟遍历只需一次扫描和常数额外空间。反复从头调用 `scalarAt(i)` 则可能耗费平方时间。

### 字节正则

[`std::text::regex`](../stdlib/std/text/regex.extc) 的字面量在构建时生成确定有限自动机。动态模式用 `regex::compile(pattern)`，返回 `?regex`。编译完成后，每次匹配只需扫描输入，额外空间为常数。

- `matches(s)` 要求整串匹配。`contains(s)` 寻找任意匹配。`longestPrefix(s)` 给出从开头匹配的最长字节数，允许空匹配的模式可返回 `some(0)`，完全无匹配返回 `none`。
- 支持分组、选择、`* + ?`、字节范围与补集、ASCII 字符类和转义。点号也匹配换行。`^` 与 `$` 始终匹配整个输入的起点与终点。要重复一个多字节字符，先把整个字符放入括号。
- 暂不支持计数重复、环视及回溯引用。模式长度上限为 8192 字节，状态表上限为 8192 行，另有构建工作量限制。语法错误和超过预算都会让动态编译失败，字面量在构建时报错。

## 输入输出和缓冲

[`std::io`](../stdlib/std/io.extc) 的 `readerOf(fd)` 创建独立读取器。通过 [`std::fs`](../stdlib/std/fs.extc) 打开的文件用 `f.reader()` 取得内部读取器。混用文件方法和读取器方法时，两者从同一位置继续。不要为同一描述符重复创建带预读的读取器。

- `io::readerOn(fd, storage)` 借用一段可写存储，返回 `?reader`。空切片无法预读，返回 `none`，不会接触文件。长度为 1 的切片也能用。整个读取过程中保留这块存储，避免覆盖尚未消费的字节。默认的 `readerOf(fd)` 会在调用者的 Arena 中申请 64 KiB。
- `r.nextLine(buf)` 在 LF 处结束，去掉尾部 CR。空行和文件结束都能返回 0，可以先用 `r.eof()` 区分。需要保留 CR 时用 `r.nextLineRaw(buf)`。
- `s.readLineFrom(ref r)` 追加一行，`s.readAllFrom(ref r)` 追加剩余字节。动态行将 CRLF 视为一处换行，保留文件末尾单独出现的 CR。
- `io::writerOn(fd, storage)` 使用调用者提供的可写切片。空切片直接写入。也可以用 `writerOf(fd)` 从调用者的 Arena 申请 64 KiB。最后一次 `flush()` 完成前，应保持缓冲有效并由该写入器独占。
- 底层 `std::sys::io::writeSpan` 重试短写，返回实际接受的字节数。刷新失败时，带缓冲写入器只保留未发出的后缀，再次 `flush()` 会从这里继续。一次 `write()` 失败前也可能已有部分数据交付，重放整段会产生重复。

### 用固定大小的数组逐行读写

下面的程序把标准输入的换行统一为 LF，包含空行。输入、输出缓冲的容量只影响每次读写的字节数。这里的行长上限由第三个数组决定。示例对 I/O 错误和过长的行使用 `!`，需要恢复时可匹配 `failure(e)`。

```extc
use std::io

fn main() {
    var readBuf: [3]u8
    var writeBuf: [2]u8
    var line: [24]u8
    var r = io::readerOn(io::STDIN_FD, readBuf[..])!
    var w = io::writerOn(io::STDOUT_FD, writeBuf[..])
    while !r.eof()! {
        let n = r.nextLine(line[..])!
        w.write(line[..n])!
        w.write("\n")!
    }
    w.flush()!
}
```

读取器里的 `reader.chunk` 保存预读块，未读区间是 `[pos, len)`。用 `avail()` 看还剩多少字节。直接读同一个文件描述符会跳过这段未读区间。`nextI64State` 是流实现共用的整数扫描过程，更新调用者保存的块长度和位置。它用 `got` 区分读到数字 0 与没有读到数字。普通调用可直接使用 `r.nextInt()`。

`io::inBad()` 和 `io::inClear()` 访问与 `io::cin.bad()`、`io::cin.clear()` 相同的失败标记。清标记不会让输入回到原位置。文件流另存状态。`inBuf.active` 和 `outBuf.active` 分别表示 `fs::fin` 与 `fs::fout` 是否已经打开。`fs::outPut` 向当前文件输出流追加字节，在打开前写入会设置失败标记。使用完文件流应检查 `close()` 的结果。

### HTTP 连接的归属

[`std::net`](../stdlib/std/net.extc) 的 `conn.exchangeClose` 发出一次请求，告诉对端在响应结束后关闭连接。它仍会读取响应。调用方要保留响应缓冲，使用完毕后调用本地连接的 `close()`。要在同一条连接上发送多个请求，可用 `get`、`post` 或把 `exchange` 的最后一个参数 `keepAlive` 设为 `true`。

## JSON

### 生成专用的读写过程

引入 [`std::json::codec`](../stdlib/std/json/codec.extc)。类型参数在编译时确定，生成的过程直接访问字段。完整例子见[编译期读取配置](type-algebra.md)。

| 调用 | 用法 |
|---|---|
| `codec::encode(T)(v, out[..])` | 把值编码到字节缓冲，成功返回 `some(字节数)` |
| `codec::write(T)(ref builder, v)` | 向已有的 `json::builder` 追加一个值，返回是否成功 |
| `codec::decode(T)(text, pool[..])` | 解析一个完整值，用调用者提供的 `[N]json::node` 存放临时节点，成功返回 `some(值)` |
| `codec::read(T)(v)` | 从已解析的 `json::value` 读取一个值，返回 `?T` |

输入不合法、节点池不足或与目标类型不符时，读取返回 `none`。编码失败时应丢弃这一轮输出，缓冲区可能已写入前缀。可以在 `@comptime` 过程中解码已知的输入。这样构建产物只需保留可固化的结果。

- 结构体使用字段名作键。输入顺序任意，必须恰好包含所有字段，转义还原后同名的键也算重复。定长数组要求长度一致。
- 和类型编码成只有一个键的对象，键是分支名，值是按声明顺序排列的载荷数组。例如 `{"none":[]}` 和 `{"some":[{"none":[]}]}` 可以区分两层可选值。
- `slice<u8>`、`mut slice<u8>`、`string` 和 `utf8` 按有效 UTF-8 文本处理。内置解码过程会保存独立副本。`rune` 要求恰好一个标量。`[N]u8` 是数字数组。
- 整数直接读原文并检查范围，浮点只接受有限值。`u128` 和 `decimal` 都用 JSON 数字表示。公开表示的派生值按直接表示读写，并在读入时检查值域。
- 可以单独实现 `codec::Writer` 的 `fn writeJson(self: ref Self, out: mut ref json::builder) -> bool` 或 `codec::Reader` 的 `fn readJson(v: json::value) -> ?Self`。显式实现优先。封闭表示、私有字段等需要由拥有权限的代码给出转换。自己声明释放操作的结构体还要自行决定如何构造有效资源。自定义过程返回借用时照常检查生命周期。

### 只取部分字段

[`std::json`](../stdlib/std/json.extc) 的 `parse` 和 `doc` 适合手动处理。节点及其子视图依赖输入和节点池，使用结束之前需要保留两者。

- 从 `v.children()` 获取游标。对象先用 `it.key()` 看下一个键，再用 `it.next()` 取得对应值并前进。数组只调用 `next()`。游标只遍历直接子节点，结束时返回 `none`。
- `v.escaped()` 检查是否含转义。`v.equalsText(key)` 边还原边比较，无需临时键缓冲。`v.decoded(out)` 把字符串还原到给定缓冲区并返回 `?i64` 字节数。失败时不要使用缓冲内容。
- `v.integer()` 和 `v.unsigned()` 分别读取 `i64` 和 `u64`。小数和指数形式返回 `none`，无符号入口也拒绝 `-0`。如要读取近似值可用 `v.num()`，超出范围的数字可能得到无穷。
- `builder.int(x)` 和 `builder.uint(x)` 分别写出有符号和无符号整数。`builder.flt32(x)` 和 `builder.flt(x)` 按各自位宽输出可读回的有限值。最后用 `builder.ok()` 确认本轮写入成功。

## 可选值和容器的空状态

`?? break` 和 `?? continue` 展开时，编译器通过 `preludeIsNone` 只查分支标签，不取出载荷。容器转移存储时，`buf`、`vector`、`block` 和 `hashMap` 用各自的 `@empty` 过程 `vacant` 留下可用的空值。底层的 `std::sys::heap::emptyView()` 提供零长度可写字节视图。用户代码可直接写 `take` 并按一般的移动规则使用源变量。

### 如何判断哪些状态可以复用

* 在 [`map`](../stdlib/std/data/map.extc) 上用 `len()` 读键值对数量。`map.depth` 是插入和删除时记录下降路径的临时计数。它在下一次搜索时重新计算，不能用它判断树是否为空。
* 修改 [`string`](../stdlib/std/text/string.extc) 后，需要当前内容时重新调用 `view()`。库在更换底层存储时通过 `byteAccess.retire` 使旧视图失效，通过 `byteAccess.dispose` 释放旧缓冲。应用代码应操作字符串本身，避免自行构造并释放这些存储描述符。

## 协程何时结束

要在当前线程运行一组任务并等待它们全部完成，可用 [`std::sys::domain`](../stdlib/std/sys/domain.extc) 的 `domain::single()`。可以在 `d.run` 块中用 `ext` 登记任务。任务按登记顺序各自运行到结束，离开该块时任务已经完成。

需要根据就绪事件调度时，使用 [`std::coro::scheduler`](../stdlib/std/coro/scheduler.extc)。接入自己的事件循环时要区分以下状态。

| 字段 | 由谁使用 |
| --- | --- |
| `row.started` | 调度器据此区分首次启动与恢复任务。挂起时仍为真。 |
| `row.done` | 调度器在结束时设置，已结束的句柄不能再次驱动。 |
| `loop.pendingUntil` | 协程在 `yield WAIT_UNTIL` 前写入与 `loop::now()` 同一时钟的绝对截止时间。 |
| `loop.pendingFd` | 协程在 `yield WAIT_FD_W` 前写入要等待可写的描述符。 |

后两个字段只负责传递这一次请求。统计已登记的定时器用 `pendingTimers()`。判断任务是否结束应读对应行的状态。
