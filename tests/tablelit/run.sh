#!/usr/bin/env bash
# tests/tablelit/run.sh —— 全局数组字面量：一张表在生成的 C 里必须是**数据**
#
# 判据：
#   ① tablelit：i64 / u64（含 > 2^63）/ i32（含负数）/ 二维 / 尾部 `...` / 只有 `...` /
#      结构体字段里的表，运行时读到的是写下的那些值（13 行输出）
#   ② shape：每个表在生成的 C 里是**一个**静态初始化器（`= { .data = {`），
#      且没有任何一条往这些表里赋值的语句（`T8.data[...] = ` 之类）
#   ③ rows：超过 8 项的表每行 8 项 —— 可读性也是判据，不是把表压成一行
#   ④ neg：元素是算出来的（函数调用）被拒；count：元素个数不符被拒
set -u
cd "$(dirname "$0")/../.."
EXTC=${EXTC:-./build/extc}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
pass=0; fail=0
ok()  { pass=$((pass+1)); printf '  ok   %-10s %s\n' "$1" "$2"; }
bad() { fail=$((fail+1)); printf '  FAIL %-10s %s\n' "$1" "$2"; }

want="150 9223372036854775808 18446744073709551615 1 9223372036854775807 -1483 6 9 0 0 5 4 13 "
out=$("$EXTC" -w --no-line-map --run tests/tablelit/tablelit.extc 2>"$tmp/e" | tr '\n' ' ')
if [ "$out" = "$want" ]; then ok tablelit "→ $out"; else bad tablelit "期望 [$want] 实得 [$out] $(head -2 "$tmp/e")"; fi

if ! "$EXTC" -w --no-line-map -o "$tmp/t.c" tests/tablelit/tablelit.extc 2>"$tmp/e"; then
    bad shape "编译失败：$(head -2 "$tmp/e")"
else
    m=0
    for decl in 'static array_5_i64 T8 = { .data = {' \
                'static array_5_u64 T64 = { .data = {' \
                'static array_6_i32 T32 = { .data = {' \
                'static array_2_array_3_i64 M = { .data = {' \
                'static array_5_i64 Z = { .data = {' \
                'static row R = {.n = 4, .cells = { .data = {'; do
        grep -qF "$decl" "$tmp/t.c" || { echo "  缺静态初始化器：$decl"; m=1; }
    done
    if grep -qE '\b(T8|T64|T32|M|Z|E|BIG|R)\.data\[[^;]*\] = ' "$tmp/t.c"; then
        echo "  还有往表里逐条赋值的语句："$(grep -nE '\b(T8|T64|T32|M|Z|E|BIG|R)\.data\[[^;]*\] = ' "$tmp/t.c" | head -2)
        m=1
    fi
    if [ "$m" -eq 0 ]; then ok shape "九张表都是静态初始化器，没有填表语句"; else bad shape "生成物形状不对"; fi

    if grep -qE '^    1, 2, 3, 4, 5, 6, 7, 8,$' "$tmp/t.c" && grep -qE '^    9, 10, 11, 12$' "$tmp/t.c"; then
        ok rows "12 项的表每行 8 项"
    else
        bad rows "长表的换行不成 8 项一行"
    fi
fi

if "$EXTC" -w --no-line-map -o "$tmp/n.c" tests/tablelit/tablelit_neg.extc 2>"$tmp/e"; then
    bad neg "应当被拒（元素是函数调用），却编过了"
elif grep -q 'must be initialized with a constant' "$tmp/e"; then
    ok neg "算出来的元素被拒"
else
    bad neg "报文不对：$(head -2 "$tmp/e")"
fi

if "$EXTC" -w --no-line-map -o "$tmp/c.c" tests/tablelit/tablelit_count.extc 2>"$tmp/e"; then
    bad count "应当被拒（只有 2 个元素），却编过了"
elif grep -q 'needs 5 element(s), got 2' "$tmp/e"; then
    ok count "元素个数不符被拒"
else
    bad count "报文不对：$(head -2 "$tmp/e")"
fi

printf '通过 %d，失败 %d\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
