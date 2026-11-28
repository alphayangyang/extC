#!/usr/bin/env bash
# tests/ops/run.sh —— **运算符重载的常设验收**（../extc-docs/archive/DECISIONS.md 定案 82）
#
# 判据：
#   ① 具体类型：方法名**就是**运算符 ⇒ `<` `>` `<=` `>=` `+` `-` `*` `/` `%` 都能用 ✓
#   ② **判据有牙**：方法故意返回错的答案 ⇒ 打印出来的是**用户的方法**，不是内建语义 ✓
#   ③ 泛型体里：`T` 上的运算符**定义时放行、实例化时检查**（有就过、没有就报错点名实例）✓
#   ④ 内建一字不改（`i32 < i32` 还是内建；`!=` 仍由 `==` 派生）✓
#   ⑤ 生成的 C 里运算符名被 mangle 成合法标识符（`vec2_lt` 而不是 `vec2_<`）✓
#   ⑥ 九条反例：缺运算符（比较/算术）· 不派生 `>` · 实例缺运算符 · `%` 实例化成 f64
#      或序枚举/bool（**都不许漏到 gcc** —— 生成物里的报错用户看不见自己的源码）·
#      签名写错（比较返回 void / 算术返回别的类型）✓
set -u
cd "$(dirname "$0")/../.."
EXTC=./build/extc
fail=0
mkdir -p build

run_case() {
    local t=$1 out want ok=1 p
    if ! out=$("$EXTC" --run "tests/ops/$t.extc" 2>&1); then
        echo "  FAIL $t  ->  编不过 / 跑不起来"; echo "$out" | sed 's/^/        /' | head -6; fail=1; return
    fi
    want=$(grep -o '// expect:.*' "tests/ops/$t.extc" | sed 's|// expect: *||' | head -1)
    IFS='|' read -ra parts <<< "$want"
    for p in "${parts[@]}"; do echo "$out" | grep -qF -- "$p" || ok=0; done
    if [ "$ok" = 1 ]; then echo "  ok   $t  ->  $(echo "$out" | tr '\n' '|')"
    else echo "  FAIL $t  ->  输出里缺「$want」（$(echo "$out" | tr '\n' '|')）"; fail=1; fi
}

check_err() {
    local f=$1 want=$2 out
    if out=$("$EXTC" "$f" -o /dev/null 2>&1); then
        echo "  FAIL $(basename "$f")  ->  **编过了**（应该报错 ✗）"; fail=1; return
    fi
    echo "$out" | grep -qF -- "$want" || { echo "  FAIL $(basename "$f")  ->  消息里没有「$want」"; fail=1; return; }
    echo "  ok   $(basename "$f")  ->  $(echo "$out" | grep -m1 'error:' | cut -c1-84)"
}

echo "== 正例：具体类型（比较 + 算术）· 有牙 · 泛型体 · 内建不改 =="
run_case fnptr
run_case rec_opt tests/ops/rec_opt.extc "c=5 sum=15"
run_case fn_callback_view
run_case for_rvalue
run_case orbreak
run_case lend_expr
run_case try_expr
run_case try_nested_option
run_case long_line
run_case slice_place
run_case lend_custom tests/ops/lend_custom.extc "t=6 s=6"
run_case lend_view
run_case lend_mutview
check_err tests/ops/view_promote_neg.extc "whose storage moves when it grows"
run_case conv_float
run_case conv_int_float
run_case concrete
run_case teeth
run_case generic
run_case compound_hook
run_case builtin

# 运算符结果按**目的地**定池层级：`s = s + t` 与 `s.concat(t)` 必须得到同一个池层级
run_case op_result_depth

echo "== ① 流运算符 << 与 >>：它们是两个 < / > 记号，却在可重载集合里 =="
run_case stream

echo "== ①b 有状态的流：<< / >> 可返回 mut ref T（借来的同一个对象，链式靠它）=="
run_case stream-ref

echo "== ② 一个运算符名可以重名，靠**右操作数类型**区分 =="
run_case hetero
# 名字面：两份重载在生成的 C 里必须是**两个函数**（后缀编码右操作数类型），否则重名就白放了 ✗
if "$EXTC" tests/ops/hetero.extc -o build/ops-hetero.c >/dev/null 2>&1 &&
   "$EXTC" tests/ops/stream.extc -o build/ops-stream.c >/dev/null 2>&1; then
    # 后缀规则（`opOverloadSuffix`）：运算符名在这个类型上**只有一个**实现 ⇒ 不加后缀
    # （`vec2_lt`，老名字不动 ✓）；**两个以上**才加**右操作数类型**后缀把它们分开 ✓
    # 所以这里两样都要钉：单一重载不带后缀 + 重名必须带后缀且两个名字不同 ✓
    bad=0
    for n in vec2_mul_f64 vec2_mul_i64 vec2_eq_vec2 vec2_eq_i64; do
        grep -qE "\b$n\b" build/ops-hetero.c || { echo "  FAIL 生成的 C 里没有 $n ⇒ 同名重载没分开"; fail=1; bad=1; }
    done
    grep -qE '\bvec2_lt\b' build/ops-hetero.c || { echo "  FAIL 生成的 C 里没有 vec2_lt（单一重载不该带后缀）"; fail=1; bad=1; }
    # 流运算符：同一个 `<<` 的两份重载 ⇒ `out_shl_i64` 与 `out_shl_slice_u8`（带右操作数类型后缀 ✓）
    grep -qE '\bout_shl_i64\b'      build/ops-stream.c || { echo "  FAIL 生成的 C 里没有 out_shl_i64"; fail=1; bad=1; }
    grep -qE '\bout_shl_slice_u8\b' build/ops-stream.c || { echo "  FAIL 生成的 C 里没有 out_shl_slice_u8 ⇒ 两份 \`<<\` 撞在同一个名字上了"; fail=1; bad=1; }
    if grep -qE '[A-Za-z0-9_]+_[<>+*/%]' build/ops-hetero.c build/ops-stream.c; then
        echo "  FAIL 生成的 C 里有没用 mangle 的运算符名（\`<<\`/\`>>\` 也得进 mangle 表）"; fail=1; bad=1
    fi
    [ "$bad" = 0 ] && echo "  ok   重名分派  ->  5 个运算符方法各自一个 C 函数 · 两份 << 是两个符号 ✓"
else
    echo "  FAIL 生成 C 失败（hetero / stream）"; fail=1
fi

echo "== 生成的 C：运算符名必须 mangle 成合法标识符 =="
if "$EXTC" tests/ops/concrete.extc -o build/ops-concrete.c >/dev/null 2>&1; then
    bad=0
    for n in lt gt le ge add sub mul div; do
        grep -qE "\bvec2_$n\b" build/ops-concrete.c || { echo "  FAIL 生成的 C 里没有 vec2_$n ⇒ mangle 表漏了这一项"; fail=1; bad=1; }
    done
    grep -qE '\bpt_rem\b' build/ops-concrete.c || { echo "  FAIL 生成的 C 里没有 pt_rem"; fail=1; bad=1; }
    # 反面：一个运算符字符都不许漏进**名字**里（`vec2_<` 这种）。
    # 模式是"标识符 + 下划线 + 运算符字符"：生成物里正常的 `a < b` 不会被误判，
    # 而 `#include <stdint.h>` 这类也不沾边 ✓
    if grep -qE '[A-Za-z0-9_]+_[<>+*/%]' build/ops-concrete.c; then
        echo "  FAIL 生成的 C 里有没用 mangle 的运算符名"; fail=1; bad=1
    fi
    [ "$bad" = 0 ] && echo "  ok   mangle  ->  vec2_{lt,gt,le,ge,add,sub,mul,div} · pt_rem（一个运算符字符都没漏进标识符 ✓）"
else
    echo "  FAIL 生成 C 失败"; fail=1
fi

echo "== 计数循环的下标检查前移：形态判据 =="
# 判据：字节循环里的 `v[i]` 必须在**循环入口**一次性判范围，而不是每元素一次。
# 两种最容易漏掉的形态都在 hoist_forms.extc 里：带类型转换的 `i64(v[i])`、`if v[i] == …`。
if "$EXTC" -w --no-line-map -o build/ops-hoist.c tests/ops/hoist_forms.extc >/dev/null 2>&1; then
    bad=0
    n=$(grep -c '__extc_rk' build/ops-hoist.c)
    [ "$n" -ge 3 ] || { echo "  FAIL 生成的 C 里只有 $n 处 __extc_rk（三个循环各要一次入口检查）⇒ 前移没发生"; fail=1; bad=1; }
    if sed -n '/^static int64_t sumConv(/,/^int main(void)/p' build/ops-hoist.c | grep -qE 'slice_u8_index\(v'; then
        echo "  FAIL 生成的 C 里仍有按元素的 slice_u8_index ⇒ 前移没覆盖这种形态"; fail=1; bad=1
    fi
    [ "$bad" = 0 ] && echo "  ok   下标前移  ->  3 个循环各一次入口范围检查，字节循环里没有 slice_u8_index ✓"
else
    echo "  FAIL 生成 C 失败（hoist_forms）"; fail=1
fi
run_case hoist_forms

echo "== 手写 while 循环的下标检查前移（升/降/含端点/offset/系数 vs 反例）=="
# 正例五个形态必须前移；反例两个必须**不**前移：步长 2（端点推不出走过的元素）、
# 循环体里有会 trap 的转换 `u8(i)`（否则先 trap 的可能就变成范围检查）。
if "$EXTC" -w --no-line-map -o build/ops-hoist-while.c tests/ops/hoist_while.extc >/dev/null 2>&1; then
    bad=0
    for f in wAsc wIncl wDesc wOff wScale wEmpty; do
        body=$(sed -n "/^static int64_t $f(/,/^}/p" build/ops-hoist-while.c)
        echo "$body" | grep -q "extc_checkSpan" || { echo "  FAIL $f 没有循环入口检查 ⇒ 这种形态没前移"; fail=1; bad=1; }
        echo "$body" | grep -qE 'slice_u8_index\(v' && { echo "  FAIL $f 里还有按元素的 slice_u8_index"; fail=1; bad=1; }
    done
    for f in wStep2 wConv; do
        body=$(sed -n "/^static int64_t $f(/,/^}/p" build/ops-hoist-while.c)
        echo "$body" | grep -qE 'slice_u8_index\(v' || { echo "  FAIL $f 竟然前移了（步长 2 / 体内会 trap 的转换 ⇒ 必须逐元素检查）"; fail=1; bad=1; }
    done
    [ "$bad" = 0 ] && echo "  ok   手写 while  ->  5 种形态前移，步长 2 与会 trap 的转换不前移 ✓"
else
    echo "  FAIL 生成 C 失败（hoist_while）"; fail=1
fi
run_case hoist_while

echo "== 前移后的 trap 必须报第一个越界元素（不是区间端点）=="
for t in hoist_trap hoist_trap_scale hoist_trap_desc; do
    want=$(sed -n "s|^// trap: *||p" "tests/ops/$t.extc" | head -1)
    if ! "$EXTC" "tests/ops/$t.extc" -o "build/ops-$t.c" >/dev/null 2>&1 \
       || ! ${CC:-cc} -std=c11 -O2 -w "build/ops-$t.c" -o "build/ops-$t" >/dev/null 2>&1; then
        echo "  FAIL $t 编不过"; fail=1; continue
    fi
    if "build/ops-$t" >/dev/null 2>"build/ops-$t.err"; then
        echo "  FAIL $t 竟然跑通了（视图长度不够，必须 trap）"; fail=1
    elif grep -qF -- "$want" "build/ops-$t.err"; then
        echo "  ok   $t  ->  $(head -1 "build/ops-$t.err" | sed "s/.*trap:/trap:/") ✓"
    else
        echo "  FAIL $t  ->  trap 报文是「$(head -1 "build/ops-$t.err")」，要「$want」（端点而不是第一个越界元素？）"; fail=1
    fi
done

echo "== 元素写入前移、引用写入不前移 =="
# 视图的 .len 在入口读一次的前提是「循环体不改变任何绑定」。元素写入（w[i] = v[i]）不改绑定 ⇒
# 写侧也要前移；通过引用/解引用的写入目标不可命名、不做别名假设 ⇒ 整段不前移（慢但语义不变）。
if "$EXTC" -w --no-line-map -o build/ops-hoist-alias.c tests/ops/hoist_alias.extc >/dev/null 2>&1; then
    bad=0
    body=$(sed -n "/^static void wStore(.*) {$/,/^}/p" build/ops-hoist-alias.c)
    [ "$(echo "$body" | grep -c "extc_checkSpan")" = 2 ] \
        || { echo "  FAIL wStore 的元素写入把前移挡住了（要 2 处 extc_checkSpan：w 与 v 各一）"; fail=1; bad=1; }
    echo "$body" | grep -qE 'slice_[a-z0-9]+_index\(' \
        && { echo "  FAIL wStore 里还有按元素的索引调用（写侧或读侧没前移）"; fail=1; bad=1; }
    body=$(sed -n "/^static void wInPlace(.*) {$/,/^}/p" build/ops-hoist-alias.c)
    [ "$(echo "$body" | grep -c "extc_checkSpan")" = 1 ] \
        || { echo "  FAIL wInPlace 的自更新没有前移（要 1 处 extc_checkSpan）"; fail=1; bad=1; }
    echo "$body" | grep -qE 'slice_[a-z0-9]+_index\(' \
        && { echo "  FAIL wInPlace 里还有按元素的索引调用"; fail=1; bad=1; }
    body=$(sed -n "/^static void wRefWrite(.*) {$/,/^}/p" build/ops-hoist-alias.c)
    echo "$body" | grep -q "extc_checkSpan" \
        && { echo "  FAIL wRefWrite 通过引用写入竟然前移了（目标不可命名 ⇒ 必须逐元素检查）"; fail=1; bad=1; }
    echo "$body" | grep -qE 'slice_u8_index\(v' \
        || { echo "  FAIL wRefWrite 的读侧按元素检查不见了（应该保留）"; fail=1; bad=1; }
    [ "$bad" = 0 ] && echo "  ok   元素写入 -> 写侧也前移；通过引用的写入 -> 不前移 ✓"
else
    echo "  FAIL 生成 C 失败（hoist_alias）"; fail=1
fi
run_case hoist_alias

echo "== 值位置的 \`match\`：一个结果临时量 + 每条臂一次赋值 =="
run_case match_expr

# 形状判据：结果临时量只声明一次、每条臂正好一次赋值；带载荷的主语只落一次临时量（求值一次）✓
if "$EXTC" -w --no-line-map -o build/ops-matchexpr.c tests/ops/match_expr.extc >/dev/null 2>&1; then
    bad=0
    body=$(sed -n '/^static int64_t name(/,/^}/p' build/ops-matchexpr.c)
    [ "$(echo "$body" | grep -c 'int64_t __extc_mv0;')" = 1 ] \
        || { echo "  FAIL name  ->  结果临时量应该只声明一次"; fail=1; bad=1; }
    [ "$(echo "$body" | grep -c '__extc_mv0 = ')" = 3 ] \
        || { echo "  FAIL name  ->  三条臂应该正好三次赋值"; fail=1; bad=1; }
    body=$(sed -n '/^static int64_t nest(/,/^}/p' build/ops-matchexpr.c)
    [ "$(echo "$body" | grep -c 'option_i64 __extc_m1 = o;')" = 1 ] \
        || { echo "  FAIL nest  ->  带载荷的主语应该只落一次临时量（求值一次）"; fail=1; bad=1; }
    echo "$body" | grep -qE 'extc_alloc|_new\(' \
        && { echo "  FAIL nest  ->  值位置 match 不该分配"; fail=1; bad=1; }
    [ "$bad" = 0 ] && echo "  ok   match_expr 形状  ->  结果临时量 1 个、每条臂 1 次赋值、主语求值 1 次 ✓"
else
    echo "  FAIL 生成 C 失败（match_expr）"; fail=1
fi

echo "== 值位置的 \`match\` 是零开销：与手写「var + 语句 match + return」的生成 C 相同 =="
D=$(mktemp -d)
cat >"$D/expr.extc" <<'EOF'
type color = | red | green | blue
type shape = | circle(f64) | rect(f64, f64) | dot

fn name(c: color) -> i64 {
    return match c { red => 1, green => 2, blue => 3 }
}

fn area(s: shape) -> f64 {
    return match s { circle(r) => 3.0 * r * r, rect(w, h) => w * h, dot => 0.0 }
}

fn main() -> i32 { return i32(name(color.blue) + i64(area(shape.circle(2.0)))) }
EOF
cat >"$D/manual.extc" <<'EOF'
type color = | red | green | blue
type shape = | circle(f64) | rect(f64, f64) | dot

fn name(c: color) -> i64 {
    var res: i64
    match c { red => { res = 1 } green => { res = 2 } _ => { res = 3 } }
    return res
}

fn area(s: shape) -> f64 {
    var res: f64
    match s { circle(r) => { res = 3.0 * r * r } rect(w, h) => { res = w * h } _ => { res = 0.0 } }
    return res
}

fn main() -> i32 { return i32(name(color.blue) + i64(area(shape.circle(2.0)))) }
EOF
# 归一：结果临时量名（手写版叫 res）、手写 var 语言规则带来的那一次零初始化、#line、trap 里的文件与行号
norm() { sed -E 's/__extc_mv[0-9]+/res/g; s/__extc_m[0-9]+/__extc_mN/g; s/^([[:space:]]*[A-Za-z0-9_]+ res) = 0;/\1;/; /^#line/d; /^$/d; s/"[^"]*\.extc", [0-9]+/"F", 0/g' "$1"; }
if "$EXTC" -w --no-line-map -o "$D/expr.c" "$D/expr.extc" && "$EXTC" -w --no-line-map -o "$D/manual.c" "$D/manual.extc"; then
    if diff <(norm "$D/expr.c") <(norm "$D/manual.c") >"$D/diff.txt"; then
        echo "  ok   match_expr_zero_cost  ->  每臂一次赋值、一个结果临时量，比手写还少一次零初始化 ✓"
    else
        echo "  FAIL match_expr_zero_cost  ->  语句和手写不一致（多了临时量/拷贝？）✗"
        head -8 "$D/diff.txt" | sed 's/^/        /'
        fail=1
    fi
else
    echo "  FAIL match_expr_zero_cost  ->  编不过"; fail=1
fi
rm -rf "$D"

echo "== 值位置的 \`match\` 反例（都必须编译期挡住）=="
check_err tests/ops/errors/match_expr_arms.extc        'the value of a `match` arm expects `i64`'
check_err tests/ops/errors/match_expr_exhaustive.extc  'does not handle `blue`'
check_err tests/ops/errors/match_expr_block.extc       'is an expression, not a block'
check_err tests/ops/errors/match_expr_skipped.extc     'this position may be skipped'
echo "== 反例（都必须编译期挡住）=="
check_err tests/ops/errors/order_missing.extc          'does not define `<`'
check_err tests/ops/errors/arith_missing.extc          'does not define `+`'
check_err tests/ops/errors/derive_not_done.extc        'does not define `>`'
check_err tests/ops/errors/instance_missing.extc       'to define `<`'
check_err tests/ops/errors/modulo_float_instance.extc  'cannot apply `%` to `f64`'
check_err tests/ops/errors/sig_returns_void.extc       'must return `bool`'
check_err tests/ops/errors/sig_arith_wrong_ret.extc    'must return `bad`'
# 下面两条钉着一条修掉的缺陷：泛型实例的判据曾经比具体类型**松**（枚举/bool 都能序）✗
check_err tests/ops/errors/instance_enum_order.extc    'cannot apply `<` to `order`'
check_err tests/ops/errors/instance_bool_order.extc    'cannot apply `<` to `bool`'
# 流运算符的**引用结果**边界：它是借来的，不是值 ⇒ 存起来 / 传出去都必须挡住 ✓
check_err tests/ops/errors/ref_value.extc               'can only be chained'
check_err tests/ops/errors/ref_arg.extc                 'can only be chained'
# `fn(A) -> R`（裸函数指针，C-ABI.md 第 9 节第 1 步）的四条边界：零值 · 骗人的签名 ·
# 泛型裸名 · 结构体字段漏给。每一条都必须是**检查器/代码生成器**报的，不许漏到 gcc ✓
check_err tests/ops/errors/fn_no_init.extc               'it contains a `fn`'
check_err tests/ops/errors/fn_slice.extc                 'cannot cross the C boundary'
check_err tests/ops/errors/fn_generic.extc               'is generic, so its bare name is not a value'
check_err tests/ops/errors/fn_field_missing.extc         'must be given explicitly'

echo "== 那三条“实例化时才检查”的诊断不许来自 gcc（生成物里的报错用户看不见源码）=="
out=$("$EXTC" tests/ops/errors/instance_missing.extc -o /dev/null 2>&1)
if echo "$out" | grep -q 'C compiler failed'; then
    echo "  FAIL instance_missing  ->  漏到 gcc 了 ✗"; fail=1
else
    echo "  ok   instance_missing  ->  检查器报的（点名实例：$(echo "$out" | grep -m1 -o '`[a-z_]*` needs' | head -1)）"
fi
out=$("$EXTC" tests/ops/errors/modulo_float_instance.extc -o /dev/null 2>&1)
if echo "$out" | grep -q 'C compiler failed'; then
    echo "  FAIL modulo_float  ->  漏到 gcc 了 ✗（这条正是修之前的行为）"; fail=1
else
    echo "  ok   modulo_float  ->  检查器报的（不是 gcc 的 invalid operands ✓）"
fi

echo "== 值位置 \`?\` 是零开销：与手写临时量的生成 C 相同（临时名归一后逐字节）=="
D=$(mktemp -d)
cat >"$D/sugar.extc" <<'EOF'
type err = | bad
fn parse(n: i64) -> result<i64, err> {
    if n < 0 { return failure(err.bad) }
    return success(n * 2)
}
fn add(a: i64, b: i64) -> i64 { return a + b }
fn go(n: i64, m: i64) -> result<i64, err> { return success(add(parse(n)?, parse(m)?)) }
fn main() -> i32 { return 0 }
EOF
cat >"$D/manual.extc" <<'EOF'
type err = | bad
fn parse(n: i64) -> result<i64, err> {
    if n < 0 { return failure(err.bad) }
    return success(n * 2)
}
fn add(a: i64, b: i64) -> i64 { return a + b }
fn go(n: i64, m: i64) -> result<i64, err> {
    let t0: i64 = parse(n)?
    let t1: i64 = parse(m)?
    return success(add(t0, t1))
}
fn main() -> i32 { return 0 }
EOF
norm() { sed -E 's/__extc_tq[0-9]+/__extc_tqN/g; s/\/\*.*\*\///g; /^#line/d; /^$/d' "$1"; }
if "$EXTC" -w --no-line-map -o "$D/sugar.c" "$D/sugar.extc" && "$EXTC" -w --no-line-map -o "$D/manual.c" "$D/manual.extc"; then
    if diff <(norm "$D/sugar.c") <(norm "$D/manual.c") >"$D/diff.txt"; then
        echo "  ok   try_hoist_zero_cost  ->  生成 C 相同，没有多余的求值/存储 ✓"
    else
        echo "  FAIL try_hoist_zero_cost  ->  生成 C 不同（提前不是零开销 ✗）"
        head -8 "$D/diff.txt" | sed 's/^/        /'
        fail=1
    fi
else
    echo "  FAIL try_hoist_zero_cost  ->  编不过"; fail=1
fi
rm -rf "$D"

echo "失败 $fail 个（0 = 全过）"
[ "$fail" = 0 ]
