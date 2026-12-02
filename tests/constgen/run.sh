#!/usr/bin/env bash
# tests/constgen/run.sh —— `const` 参数（编译期长度）的行为判据
#
# 判据：
#   ① `dot`：同一函数按长度实例化两次，`N` 在体内当整数用（输出 14 / 41 / 3 / 2）
#   ② `mismatch`：长度不符在调用点报 `expects [3]f64, found [2]f64`
#   ③ `mdim`：多维长度 `[N, N]f64` 与 `[N][N]f64` 是同一种类型
#   ④ `const_global`：模块级 `const N: i64 = 15` 当 `[N]T` 的长度（结构体字段、二维、负数值）
#   ⑤ `const_expr_len`：长度可以是常量表达式（字面量、本文件 const、算术、移位、转换），
#      按自身宽度精确求值——`A: u8 = 200` 的 `A + 100` 是 44，不是 300
#   ⑥ `importexpr`：导入模块的 const 初值可以是表达式，导入方按单名字拿折叠后的值
#      反例 `importexpr_arith`：导入 const 出现在长度表达式里不做解析期求值，诊断说明边界
#   ⑦ `const_trap_len` / `const_trap_init`：长度与全局初值在编译期求值，会 trap 的表达式
#      是编译错误（修复前全局初始化式被原样发给 C 编译器）
#   ⑧ `const_no_init` / `const_not_literal`：const 不写值被拒；初值不是整数常量时不能当长度
set -u
cd "$(dirname "$0")/../.."
EXTC=${EXTC:-./build/extc}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
pass=0; fail=0
ok()  { pass=$((pass+1)); printf '  ok   %-14s %s\n' "$1" "$2"; }
bad() { fail=$((fail+1)); printf '  FAIL %-14s %s\n' "$1" "$2"; }

out=$("$EXTC" -w --no-line-map --run tests/constgen/dot.extc 2>"$tmp/e" | tr '\n' ' ')
if [ "$out" = "14 41 3 2 " ]; then ok dot "→ $out"; else bad dot "期望 [14 41 3 2] 实得 [$out] $(head -2 "$tmp/e")"; fi

if "$EXTC" -w --no-line-map -o "$tmp/m.c" tests/constgen/mismatch.extc 2>"$tmp/e"; then
    bad mismatch "应当被拒，却编过了"
elif grep -q 'argument expects `\[3\]f64`, found `\[2\]f64`' "$tmp/e"; then
    ok mismatch "长度不符在调用点报出来"
else
    bad mismatch "报文不对：$(head -2 "$tmp/e")"
fi

out=$("$EXTC" -w --no-line-map --run tests/constgen/mdim.extc 2>"$tmp/e" | tr '\n' ' ')
if [ "$out" = "5 15 6 " ]; then ok mdim "→ $out"; else bad mdim "期望 [5 15 6] 实得 [$out] $(head -2 "$tmp/e")"; fi

out=$("$EXTC" -w --no-line-map --run tests/constgen/const_global.extc 2>"$tmp/e" | tr '\n' ' ')
if [ "$out" = "1 2 -7 15x3 3.14 3 105 " ]; then
    ok const_global "模块级 const 当长度、当值、进结构体字段"
else
    bad const_global "期望 [1 2 -7 15x3 3.14 3 105] 实得 [$out] $(head -2 "$tmp/e")"
fi

if "$EXTC" -w --no-line-map -o "$tmp/ni.c" tests/constgen/const_no_init.extc 2>"$tmp/e"; then
    bad const_no_init "应当被拒（const 没有初值），却编过了"
elif grep -q '`const` needs an initializer' "$tmp/e"; then
    ok const_no_init "const 不写值被拒"
else
    bad const_no_init "报文不对：$(head -2 "$tmp/e")"
fi

if "$EXTC" -w --no-line-map -o "$tmp/nl.c" tests/constgen/const_not_literal.extc 2>"$tmp/e"; then
    bad const_not_literal "应当被拒（初值不是整数字面量），却编过了"
elif grep -q 'is a `const`, but its value is not an integer constant' "$tmp/e"; then
    ok const_not_literal "非字面量初值的 const 不能当长度"
else
    bad const_not_literal "报文不对：$(head -2 "$tmp/e")"
fi

out=$("$EXTC" -w --no-line-map --run tests/constgen/const_expr_len.extc 2>"$tmp/e" | tr '\n' ' ')
if [ "$out" = "16 8 44 6 " ]; then ok const_expr_len "→ $out"; else bad const_expr_len "期望 [16 8 44 6] 实得 [$out] $(head -2 "$tmp/e")"; fi

out=$("$EXTC" -w --no-line-map --run tests/constgen/importexpr/main.extc 2>"$tmp/e" | tr '\n' ' ')
if [ "$out" = "7 300 " ]; then ok importexpr "→ $out"; else bad importexpr "期望 [7 300] 实得 [$out] $(head -2 "$tmp/e")"; fi

if "$EXTC" -w --no-line-map -o "$tmp/ia.c" tests/constgen/importexpr_arith/main.extc 2>"$tmp/e"; then
    bad importexpr_arith "应当被拒（导入 const 的算术不折叠），却编过了"
elif grep -q 'arithmetic after a name is not evaluated here' "$tmp/e"; then
    ok importexpr_arith "导入 const 的算术被拒，并说明边界"
else
    bad importexpr_arith "报文不对：$(head -2 "$tmp/e")"
fi

if "$EXTC" -w --no-line-map -o "$tmp/tl.c" tests/constgen/const_trap_len.extc 2>"$tmp/e"; then
    bad const_trap_len "应当被拒（长度为 1 / 0），却编过了"
elif grep -q 'array length would trap: division by zero' "$tmp/e"; then
    ok const_trap_len "长度里的 trap 在编译期报出来"
else
    bad const_trap_len "报文不对：$(head -2 "$tmp/e")"
fi

if "$EXTC" -w --no-line-map -o "$tmp/ti.c" tests/constgen/const_trap_init.extc 2>"$tmp/e"; then
    bad const_trap_init "应当被拒（初值为 1 / 0），却编过了"
elif grep -q 'initializer would trap: division by zero' "$tmp/e"; then
    ok const_trap_init "全局初值里的 trap 在编译期报出来"
else
    bad const_trap_init "报文不对：$(head -2 "$tmp/e")"
fi

printf '通过 %d，失败 %d\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
