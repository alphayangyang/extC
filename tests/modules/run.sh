#!/usr/bin/env bash
# tests/modules/run.sh —— **模块系统（定案 70）的常设验收**
#
# 两条判据，缺一不可：
#   ① 正例：**一个模块 = 一个文件**，`use a::b` + `a::name` 跨模块引用必须跑得通
#      · `samenames` 是**模块 mangle 的验收**：两个模块逐声明重名也必须互不干扰 ✓
#   ② 反例：该挡的必须**编译期**挡住，而且消息要指对文件、说清怎么办 ✓
#      （未 use · @private · 漏限定名 · 环 · 文件不存在 · 模块里写 main · 同名类型歧义 ·
#        **模块体内的诊断指对文件**）
#   ③ 正例里有**模块内部的具名字面量**（`box { v: v }`）与**限定名的具名字面量**
#      （`shape::box { .. }`）—— PLAN #54 的两条正面判据 ✓
#   ⑤ 正例 `qn-array`：**限定名出现在复合类型里**（`[N]a::point`、嵌套数组、`?a::point`、
#      `ref a::point`、`fn` 参数）也必须解析 —— 修复前 `rwType` 漏了 `inner`，
#      只有走 `targs` 的那几种能过（发现于写 `std::json`：`var pool: [256]json::node`）
#   ⑦ 正例 `moddecl`：文件开头 `module fancy::core` 决定模块**叫什么**（生成 C 前缀
#      `fancy$core`），路径只负责找文件；两条反例：同名声明、入口文件声明 ✓
#   ⑥ 正例 `facade`：门面模块 `pub use impl::{…}` 再导出后，`api::twice` / `api::pair2`
#      与 `api::pair2 { … }` 构造照常工作；没被再导出的名字仍不可达（`facade-unlisted` 反例）✓
#   ⑧ 正例 `nameshadow`：**导入模块里**局部名/形参与模块级函数同名（`wait`、`self`）时，
#      局部仍是局部、模块函数仍可限定调用 —— 缺陷：重写器无作用域，局部被 mangle 成
#      `m$wait` 后检查器扫不到，把局部读成函数值（`found `fn(i32) -> i32``）✗
#   ④ 正例 `qn-local`：本模块声明了同名函数时，`a::who()` 仍必须调到 **a 的**那个
#      —— PLAN #56（修复前它会变成调自己 ⇒ 静默无限递归 ✗）✓
#   ⑨ 正例 `tui-loop`：**两个标准库模块同时 import** 时各自的平台声明不得打架
#      （tui 的定长 `ioctl` vs loop 经 <sys/epoll.h> 拉来的变参 `ioctl`；缺陷已在
#      tui 侧修好，声明挪进运行期 os.c 垫片）✓
set -u
cd "$(dirname "$0")/../.."

EXTC=./build/extc
fail=0

echo "== 正例（多文件程序：一个模块 = 一个文件）=="
for d in tests/modules/manydecls tests/modules/impl-stdlib tests/modules/hello tests/modules/chain tests/modules/samenames tests/modules/crossmod tests/modules/namedlit tests/modules/qn-local tests/modules/open tests/modules/selective tests/modules/qn-array tests/modules/export-cross tests/modules/facade tests/modules/moddecl tests/modules/io-split tests/modules/ext-impl tests/modules/nameshadow tests/modules/tui-loop; do
    name=$(basename "$d")
    if ! out=$("$EXTC" --run "$d/main.extc" 2>&1); then
        echo "  FAIL $name  ->  编译/运行失败"; echo "$out" | sed 's/^/        /' | head -6; fail=1; continue
    fi
    # `// expect: a|b|c` —— 每一段都必须出现在输出里 ✓（跟 examples 一个规矩）
    want=$(grep -o '// expect:.*' "$d/main.extc" | sed 's|// expect: *||' | head -1)
    ok=1
    if [ -n "$want" ]; then
        IFS='|' read -ra parts <<< "$want"
        for p in "${parts[@]}"; do
            echo "$out" | grep -qF -- "$p" || ok=0
        done
    fi
    if [ "$ok" = 1 ]; then
        echo "  ok   $name  ->  $(echo "$out" | tr '\n' '|')"
    else
        echo "  FAIL $name  ->  输出里缺「$want」（$(echo "$out" | tr '\n' '|')）"; fail=1
    fi
done

echo "== 标准库用 -I 显式指路（同一个目录的另一种拼法）=="
tmpi=$(mktemp -d)
if out=$("$EXTC" -w -I "$PWD/stdlib" --build -o "$tmpi/x" tests/modules/stdlib-via-include/main.extc 2>&1); then
    echo "  ok   stdlib-via-I  ->  显式 -I <stdlib> 照样能编（特权层检查按**规范化路径**判断）"
else
    echo "  FAIL stdlib-via-I  ->  $(echo "$out" | head -1)"; fail=1
fi
rm -rf "$tmpi"

echo "== 反例（必须编译期挡住，而且消息要指对文件）=="
check_err() {   # check_err 目录名 消息里必须出现的关键字...
    local d=$1 want=$2 out
    if out=$("$EXTC" "tests/modules/errors/$d/main.extc" -o /dev/null 2>&1); then
        echo "  FAIL $d  ->  **编过了**（应该报错 ✗）"; fail=1; return
    fi
    if ! echo "$out" | grep -qF -- "$want"; then
        echo "  FAIL $d  ->  消息里没有「$want」"; echo "$out" | sed 's/^/        /' | head -3; fail=1; return
    fi
    echo "  ok   $d  ->  $(echo "$out" | grep -m1 'error:' | cut -c1-88)"
}
check_err not-imported   "not imported here"
check_err private        "is private to module"
check_err unqualified    "write \`lib::open\`"
check_err cycle          "import cycle"
check_err missing-file   "cannot find module"
check_err main-in-module "must live in the entry file"
check_err ambiguous-type  "ambiguous type \`pair\`"
check_err privileged      "privileged layer"
# ⭐ **判据④（PLAN #54）：模块体内的诊断必须指到模块文件**（不是入口文件）——
#    关键字就是**模块的路径**：位置错了这一条一定会响 ✓
#    （为什么单独抓：指错文件比没有位置更坏，读的人会被带到完全无关的一行 ✗）
check_err body-position   "errors/body-position/mod.extc"
# `use mod::*`（带进作用域）的**三条边界**：隐私 · 不跨文件泄漏 · 两个模块重名歧义 ✓
# 前两条钉的是"这个新写法没有削弱已有的规则"，第三条钉的是"重名不许静默挑一个" ✓
check_err private-open    "is private to module"
check_err open-leak       "belongs to module \`b\`"
check_err open-ambiguous  "exported by both"
# `use mod::{a, b}`（**按名字**带进作用域）的三条边界：没列进来的仍要限定 · 隐私 · 裸写要教你这句 ✓
check_err selective-unlisted "belongs to module \`lib\`"
check_err selective-private  "is private to module"
check_err selective-bare     "is a **name**, not a module"
# 门面的**边界**：只再导出列出来的名字 —— 实现模块里没被 `pub use` 的名字仍然拿不到 ✓
check_err facade-unlisted    "has nothing named"
check_err module-dup          "is also declared by"
check_err module-root         "in the entry file"
# `@ext`：扩展别的模块的类型必须写出提供者；块在自己模块里时反过来不许写 ✓
check_err ext-missing         "extends a type of module"
check_err ext-own-module      "impl block of the type's own module"
check_err ext-duplicate       "has duplicate method"

# ⭐ **判据③：诊断里不许出现 mangle 名**（`$` 在 extC 标识符里不合法 ⇒
#    消息里出现 `$` 就一定是把内部编码漏给了用户 ✗）
#    为什么单独抓一条：这类泄漏**不影响编译结果**，只有人眼才看得出来
#    （踩过：`struct \`alpha$pair\` has no field \`zzz\``）✓
echo "== 判据③：诊断里不许泄漏 mangle 名（消息里不许出现 \$）=="
leak=0
for d in tests/modules/errors/*/ tests/modules/samenames/; do
    [ -f "$d/main.extc" ] || continue
    out=$("$EXTC" "$d/main.extc" -o /dev/null 2>&1 || true)
    # 判据：`$` 夹在标识符字符之间（`alpha$pair`）才叫泄漏；
    # `$EXTC_STD` 这种**环境变量名**是正常文案 ⇒ 前后要是标识符字符 ✓
    if echo "$out" | grep -qE '[A-Za-z0-9_]\$[A-Za-z0-9_]'; then
        echo "  FAIL $(basename "$d")  ->  诊断里出现了 mangle 名（\$）"
        echo "$out" | grep -E '[A-Za-z0-9_]\$[A-Za-z0-9_]' | head -2 | sed 's/^/        /'
        leak=1
    fi
done
# 正例也不能漏（含跨模块的类型/枚举/泛型实例 —— 那几种最容易漏 ✓）
for d in tests/modules/manydecls tests/modules/impl-stdlib tests/modules/hello tests/modules/chain tests/modules/samenames tests/modules/crossmod tests/modules/namedlit tests/modules/qn-local tests/modules/open tests/modules/selective tests/modules/qn-array tests/modules/export-cross tests/modules/facade tests/modules/moddecl tests/modules/io-split; do
    out=$("$EXTC" "$d/main.extc" -o /dev/null 2>&1 || true)
    if echo "$out" | grep -qE '[A-Za-z0-9_]\$[A-Za-z0-9_]'; then
        echo "  FAIL $(basename "$d")(正例)  ->  输出里出现了 mangle 名（\$）"
        echo "$out" | grep -E '[A-Za-z0-9_]\$[A-Za-z0-9_]' | head -2 | sed 's/^/        /'
        leak=1
    fi
done
# 调试开关的输出也算（`EXTC_DUMP_EFFECTS` 原来把 `pair$make` 打得到处都是 ✓）
# ⚠️ `EXTC_DBG_M` **故意**不在这里 —— 它的用途就是打印"谁被改名成了什么"
#    （`pair->pair$pair`），`$` 正是它要展示的东西 ✓ 唯一的例外 ✓
for env in EXTC_DUMP_EFFECTS EXTC_DBG_MOD; do
    out=$(env "$env=1" "$EXTC" tests/modules/crossmod/main.extc -o /dev/null 2>&1 || true)
    if echo "$out" | grep -qE '[A-Za-z0-9_]\$[A-Za-z0-9_]'; then
        echo "  FAIL $env  ->  调试输出里出现了 mangle 名"
        echo "$out" | grep -E '[A-Za-z0-9_]\$[A-Za-z0-9_]' | head -2 | sed 's/^/        /'
        leak=1
    fi
done
[ "$leak" = 0 ] && echo "  ok   所有模块测试的诊断/输出/调试开关里都没有 \$ ✓" || fail=1

exit $fail
