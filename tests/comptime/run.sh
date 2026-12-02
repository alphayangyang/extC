#!/usr/bin/env bash
# 值级 comptime 的判据：标注与边界（C1）、合成执行与回填（C2）。
#
# 判据：
#   ① 正例：int / struct / 数组 / f64 / 无载荷 enum / 模块级 @comptime let 都能过类型检查；
#   ② 真跑：站点在构建期求值，产物里的调用点变成常量对象（发射物不再有那次调用），
#      常量按（类型, 字节）去重；同一份产物用 cc 单独编也能跑；
#   ③ 拒绝：运行期取值、非常量实参、view 进/出边界、unit 结果、带载荷 enum、方法上的标注、
#      重复标注 —— 每条一个用例，文案稳定；
#   ④ 构建期失败：trap 与超时都必须让构建失败，并且消息说明是构建期求值器而不是用户程序；
#   ⑤ --check-only 只检查边界，不执行：会 trap 的程序在 --check-only 下必须通过；
#   ⑥ 结果缓存：命中时不编译也不运行构建期求值（CC 不存在也照样构建、产物逐字节相同），
#      实参变了就不命中，--no-comptime-cache 强制重新求值；
#   ⑦ 大块数据：>256 KiB 的值在 --build 下走侧文件（incbin + extern 声明），
#      -o 模式仍然自包含（内联 + 体积提示），两种模式运行结果相同。
set -u
cd "$(dirname "$0")/../.."
EXTC=${EXTC:-./build/extc}
CC=${CC:-cc}
pass=0; fail=0
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
# 缓存默认会写进仓根的 .extc-cache/；套件里一律放到临时目录，跑完就没了。
export EXTC_COMPTIME_CACHE_DIR="$tmp/cache"

ok()  { echo "  ok   $1"; pass=$((pass+1)); }
bad() { echo "  FAIL $1"; fail=$((fail+1)); }

# build <name>：编译到临时目录，C 编译也走一遍（产物要能单独编）
build() {
    local name=$1 src=tests/comptime/$1.extc
    if ! "$EXTC" -w --no-line-map -o "$tmp/$name.c" "$src" >"$tmp/$name.err" 2>&1; then
        bad "$name -> 编译失败：$(head -2 "$tmp/$name.err" | tr '\n' ' ')"
        return 1
    fi
    if ! "$CC" -std=c11 -fwrapv -O2 -pthread -o "$tmp/$name" "$tmp/$name.c" 2>"$tmp/$name.cerr"; then
        bad "$name -> C 编译失败：$(head -2 "$tmp/$name.cerr" | tr '\n' ' ')"
        return 1
    fi
    return 0
}

# accept <name>：只过类型检查
accept() {
    local name=$1 src=tests/comptime/$1.extc
    if "$EXTC" --check-only "$src" >"$tmp/$name.out" 2>&1; then
        ok "$name -> 通过类型检查"
    else
        bad "$name -> 应通过却失败：$(grep -m1 error "$tmp/$name.out" | sed 's/^ *//')"
    fi
}

# reject <name> <文案片段>：必须失败且诊断里有这段文字
reject() {
    local name=$1 want=$2 src=tests/comptime/$1.extc
    if "$EXTC" --check-only "$src" >"$tmp/$name.out" 2>&1; then
        bad "$name -> 应被拒绝却通过"
        return
    fi
    if grep -qF -- "$want" "$tmp/$name.out"; then
        ok "$name -> $want"
    else
        bad "$name -> 文案不符：$(grep -m1 error "$tmp/$name.out" | sed 's/^ *//')"
    fi
}

# run <name> <期望 stdout>：退出码 0 且 stdout 逐字节相等；产物里要有常量对象
run() {
    local name=$1 want=$2
    build "$name" || return
    if ! grep -q '__extc_ct_' "$tmp/$name.c"; then
        bad "$name -> 产物里没有常量对象"
        return
    fi
    local got; got=$(timeout 20 "$tmp/$name" 2>"$tmp/$name.runerr"); local rc=$?
    if [ "$rc" = 0 ] && [ "$got" = "$want" ]; then
        ok "$name -> $got"
    else
        bad "$name -> 退出码 $rc，stdout [$got]，stderr [$(head -1 "$tmp/$name.runerr")]"
    fi
}

# build_fail <name> <期望 stderr 片段…>：--run 必须失败（退出 1），每个片段都要出现
build_fail() {
    local name=$1; shift
    local src=tests/comptime/$name.extc
    timeout 30 "$EXTC" --run "$src" >"$tmp/$name.out" 2>"$tmp/$name.err"; local rc=$?
    if [ "$rc" != 1 ]; then
        bad "$name -> 期望构建失败（退出 1），实际退出码 $rc"
        return
    fi
    local w
    for w in "$@"; do
        if ! grep -qF -- "$w" "$tmp/$name.err"; then
            bad "$name -> stderr 缺「$w」：$(head -2 "$tmp/$name.err" | tr '\n' ' ')"
            return
        fi
    done
    ok "$name -> 构建失败，消息齐全"
}

# ---- ① 正例：边界与标注 ----------------
accept pos_basic      # 整数参数、整数结果
accept pos_nested     # 站点套站点
accept pos_bind       # 模块级 @comptime let，初值里有 comptime 调用
accept pos_struct     # 结构体按值过边界
accept pos_arr        # 定长数组按值过边界
accept pos_f64        # 浮点按值过边界
accept pos_enum       # 无载荷 enum 按值过边界
accept pos_loop       # 构建期循环
accept pos_dedup      # 同一个调用写两次
accept pos_no_main    # 没有 main 的库单元也能用 @comptime

# ---- ② 真跑：值真的被回填 ----------------
run pos_basic  "42"
run pos_nested "20"
run pos_bind   "49"
run pos_struct "$(printf '7\n7000')"
run pos_arr    "23"
run pos_f64    "2.5"
run pos_enum   "1"
run pos_loop   "500500"
run pos_multi  "50"
run pos_dedup  "98"

# 去重：同一个（类型, 字节）只落一个常量对象，两个站点读同一个对象
if build pos_dedup; then
    n=$(grep -c 'static EXTC_UNUSED const union' "$tmp/pos_dedup.c")
    uses=$(grep -o '__extc_ct_0.v' "$tmp/pos_dedup.c" | wc -l)
    if [ "$n" = 1 ] && [ "$uses" -ge 2 ]; then
        ok "pos_dedup -> 1 个常量对象、$uses 处读取"
    else
        bad "pos_dedup -> 常量对象 $n 个、读取 $uses 处"
    fi
    if grep -q 'sq(' "$tmp/pos_dedup.c"; then
        bad "pos_dedup -> 产物里还留着调用"
    else
        ok "pos_dedup -> 产物里没有那次调用"
    fi
fi


# only_c <name>：没有入口的模块也必须能在构建期求值并发射；产物只能编到 .o（没有 main 链接不了）
only_c() {
    local name=$1 src=tests/comptime/$1.extc
    if ! "$EXTC" -w --no-line-map -o "$tmp/$name.c" "$src" >"$tmp/$name.err" 2>&1; then
        bad "$name -> 编译失败：$(head -2 "$tmp/$name.err" | tr '\n' ' ')"
        return
    fi
    if ! grep -q 'static EXTC_UNUSED const union' "$tmp/$name.c"; then
        bad "$name -> 产物里没有常量对象"
        return
    fi
    if ! "$CC" -std=c11 -fwrapv -O2 -c -o "$tmp/$name.o" "$tmp/$name.c" 2>"$tmp/$name.cerr"; then
        bad "$name -> C 编译失败：$(head -2 "$tmp/$name.cerr" | tr '\n' ' ')"
        return
    fi
    ok "$name -> 无 main 的模块也求值并发射"
}
only_c pos_no_main

# ---- ③ 拒绝：边界逐条 ----------------
reject neg_runtime_value 'comptime function called at run time'
reject neg_args          'comptime call must have constant arguments'
reject neg_view_result   'a comptime result cannot contain a view'
reject neg_view_arg      'a comptime argument cannot contain a view'
reject neg_unit          'a comptime result cannot be `unit`'
reject neg_payload       'a comptime result cannot contain the payload enum'
reject neg_method        '`comptime` goes on a free function, not on a method'
reject neg_twice         'appears twice'

# ---- ④ 构建期失败：trap 与预算 ----------------
build_fail run_trap    'trap: division by zero' 'build-time evaluation failed'
EXTC_COMPTIME_TIMEOUT=1 build_fail run_timeout 'build-time evaluation was killed'

# ---- ⑤ --check-only 不执行 ----------------
if "$EXTC" --check-only tests/comptime/run_trap.extc >"$tmp/co.out" 2>&1; then
    ok "--check-only -> 不执行构建期求值（会 trap 的程序照样通过检查）"
else
    bad "--check-only -> 检查期执行了求值：$(head -1 "$tmp/co.out")"
fi

# ---- ⑥ 结果缓存：命中时不编译、不运行构建期求值 ----------------
cache_checks() {
    local cache="$tmp/cachehit" a="$tmp/cache_a.c" b="$tmp/cache_b.c" c="$tmp/cache_c.c"
    local src=tests/comptime/pos_multi.extc n
    rm -rf "$cache"
    if ! EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --no-line-map -o "$a" "$src" 2>"$tmp/cache.err"; then
        bad "cache -> 首次构建失败：$(head -1 "$tmp/cache.err")"
        return
    fi
    n=$(find "$cache" -name '*.bin' 2>/dev/null | wc -l)
    if [ "$n" -ge 1 ]; then
        ok "cache -> 首次构建写下 $n 个结果文件"
    else
        bad "cache -> 首次构建没写结果文件"
        return
    fi
    if ! CC=/bin/false EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --no-line-map -o "$b" "$src" 2>"$tmp/cache2.err"; then
        bad "cache -> 命中时仍调用 C 编译器：$(head -1 "$tmp/cache2.err")"
        return
    fi
    if cmp -s "$a" "$b"; then
        ok "cache -> 命中时 CC=/bin/false 仍构建，产物逐字节相同"
    else
        bad "cache -> 命中与未命中的产物不同"
    fi
    if CC=/bin/false EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" --no-comptime-cache -w --no-line-map -o "$c" "$src" 2>"$tmp/cache3.err"; then
        bad "cache -> --no-comptime-cache 仍然用了缓存"
    else
        ok "cache -> --no-comptime-cache 强制重新求值"
    fi
    sed 's/sq(5)/sq(6)/' "$src" >"$tmp/cache_src.extc"
    if CC=/bin/false EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --no-line-map -o "$c" "$tmp/cache_src.extc" 2>"$tmp/cache4.err"; then
        bad "cache -> 实参变了还命中旧值"
    else
        ok "cache -> 实参变了就不命中"
    fi
}
cache_checks

# ---- ⑦ 大块数据：>256 KiB 的值走侧文件 ----------------
cat >"$tmp/only-runner-refused.sh" <<'WRAP'
#!/bin/sh
for a in "$@"; do
  case "$a" in
    *extc-comptime-*) echo "runner compile refused" >&2; exit 1 ;;
  esac
done
exec cc "$@"
WRAP
chmod +x "$tmp/only-runner-refused.sh"
big_checks() {
    local dir="$tmp/side" src=tests/comptime/pos_big.extc want=33749634 got
    mkdir -p "$dir"
    if ! EXTC_RUN_DIR="$dir/build" EXTC_COMPTIME_CACHE_DIR="$dir/cache" "$EXTC" --build -o "$dir/big.bin" "$src" 2>"$dir/build.err"; then
        bad "pos_big -> --build 失败：$(head -2 "$dir/build.err" | tr '
' ' ')"
        return
    fi
    if [ -s "$dir/build/pos_big.ct0.bin" ] && grep -q 'incbin' "$dir/build/pos_big.ct.s"         && grep -q 'extern const union' "$dir/build/pos_big.c"; then
        ok "pos_big -> --build 用侧文件（incbin + extern 声明）"
    else
        bad "pos_big -> 产物里没有侧文件"
        return
    fi
    got=$(timeout 20 "$dir/big.bin" 2>"$dir/run.err")
    if [ "$got" = "$want" ]; then
        ok "pos_big -> 侧文件的值正确（$got）"
    else
        bad "pos_big -> 运行时输出 [$got]"
    fi
    rm -rf "$dir/build"
    if ! CC="$tmp/only-runner-refused.sh" EXTC_RUN_DIR="$dir/build" EXTC_COMPTIME_CACHE_DIR="$dir/cache"             "$EXTC" --build -o "$dir/big2.bin" "$src" 2>"$dir/build2.err"; then
        bad "pos_big -> 缓存命中时仍编译构建期程序：$(head -2 "$dir/build2.err" | tr '
' ' ')"
    elif cmp -s "$dir/big.bin" "$dir/big2.bin"; then
        ok "pos_big -> 缓存命中重建侧文件，二进制逐字节相同"
    else
        bad "pos_big -> 缓存命中后二进制不同"
    fi
    if ! "$EXTC" -w --no-line-map -o "$dir/inline.c" "$src" 2>"$dir/inline.err"; then
        bad "pos_big -> -o 模式失败：$(head -1 "$dir/inline.err")"
        return
    fi
    if grep -q 'extern const union' "$dir/inline.c"; then
        bad "pos_big -> -o 模式产出了外部 blob（应当自包含）"
    elif grep -q 'written inline into the generated C' "$dir/inline.err"; then
        ok "pos_big -> -o 模式内联并提示体积"
    else
        bad "pos_big -> -o 模式没有体积提示"
    fi
    if ! "$CC" -std=c11 -fwrapv -O2 -pthread -o "$dir/inline" "$dir/inline.c" 2>"$dir/inline.cerr"; then
        bad "pos_big -> 内联产物编不过：$(head -1 "$dir/inline.cerr")"
        return
    fi
    got=$(timeout 20 "$dir/inline" 2>"$dir/inline.runerr")
    if [ "$got" = "$want" ]; then
        ok "pos_big -> 内联产物运行结果相同"
    else
        bad "pos_big -> 内联运行输出 [$got]"
    fi
}
big_checks

echo
echo "$pass 通过 / $fail 失败"
[ "$fail" = 0 ]
