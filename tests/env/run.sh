#!/usr/bin/env bash
# tests/env/run.sh —— **环境变量**的常设验收：`std::env::getenv` 走运行期垫片（不能自己
# 声明 `getenv`：生成物必带 <stdlib.h>，两份原型冲突）。
#
# 判据三条：
#   ① 有值：`EXTC_ENV_TEST=42` ⇒ `some("42")`；
#   ② 没有：变量不存在 ⇒ `none`（**不是**空串 —— 两者在程序里必须分得开）；
#   ③ 空值：`EXTC_ENV_EMPTY=` ⇒ `some(长度 0 的 string)`；
#   ④ 比内部块（512 字节）更长的值：1200 字节逐块拼回来，长度与字节和都对（分块边界没错位）。
set -u
cd "$(dirname "$0")/../.."
EXTC=${EXTC:-./build/extc}
CC=${CC:-cc}
export CC
fail=0
mkdir -p build

# check <名字> <期望 stdout> <环境赋值...>
check() {
    local name="$1" want="$2" got
    shift 2
    if ! got=$(env "$@" "$EXTC" --run "tests/env/$name.extc" 2>build/env_$name.err); then
        echo "  FAIL $name  ->  跑不起来"
        sed 's/^/        /' "build/env_$name.err" | head -6
        fail=1
        return
    fi
    if [ "$got" = "$want" ]; then
        echo "  ok   $name  ->  $(printf '%s' "$got" | tr '\n' '|')"
    else
        echo "  FAIL $name  ->  期望「$(printf '%s' "$want" | tr '\n' '|')」，得到「$(printf '%s' "$got" | tr '\n' '|')」"
        fail=1
    fi
}

check basic "$(printf 'test:42\nnope:<none>\nempty:0')" \
    EXTC_ENV_TEST=42 EXTC_ENV_EMPTY=

# 1200 = 26 个字母循环 46 遍 + "ghijklmnopqrst"；字节和 = 45 个整轮（45*351=15795）+ 那段的和。
long=$(python3 -c 'chars = "".join(chr(97 + i % 26) for i in range(1200)); print(chars, end="")')
sum=$(python3 -c 'print(sum(97 + i % 26 for i in range(1200)))')
check long "$(printf 'len:1200\nsum:%s' "$sum")" EXTC_ENV_LONG="$long"

if [ "$fail" = 0 ]; then echo "tests/env: 全过"; else echo "tests/env: 有失败"; fi
exit "$fail"
