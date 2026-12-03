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
#   ⑧ 构建期 I/O：读入的文件进缓存依赖（内容一变就失效），写构建目录之外 trap、
#      stdin 读即 EOF、时钟与环境变量默认 trap 且 --comptime-allow 放行后不缓存、
#      入口文件的 extern! 调用允许但不进缓存。
#   ⑨ 设计判据：一张表的两个站点共用一份常量对象且与运行期逐位相同、读入文件改/删
#      分别让产物变化和构建失败（并指出路径）、构建目录里的溯源清单列出摘要、
#      --check-only 不执行求值、8 MiB 结果走侧文件且生成的 C 仍很小。
#   ⑩ 缓存的键与完整性：相对路径读到哪个文件由工作目录决定，所以工作目录进键；
#      缓存负载带摘要，翻一个字节就不再命中；
#   ⑪ 库模块里的 extern!：标准库之外的 extern 是黑盒，每次构建都警告并不进缓存。
#   ⑫ 缓存的管理开关：清空报告回收量、关掉不写缓存、换目录、坏文件不读进内存、
#      超出预算按最近使用淘汰（命中算使用）。
#   ⑬ 发布形态：--bundle 写出的目录能整体搬走、换一个 C 编译器也能构建，运行结果与
#      --run 逐字节相同；小值不进侧文件；与 --run/--build/-o 组合当场拒绝。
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
accept pos_bump       # 构建期可变状态：站点按源码顺序求值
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
run pos_bump   "1 2 0"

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
build_fail run_nonfinite 'comptime result contains a non-finite float' 'build-time evaluation failed'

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
# 外套只拒绝"构建期求值程序"的那一次编译，其余参数原样交给**同一个** C 编译器。
# 交回 cc 而不是 $CC 会让 clang 矩阵里的冷路径（clang）与热路径（cc -> gcc）用不同编译器，
# 两个二进制本来就不同 —— 那判的就不是缓存，是编译器差异。
real_cc=$CC
cat >"$tmp/only-runner-refused.sh" <<WRAP
#!/bin/sh
for a in "\$@"; do
  case "\$a" in
    *extc-comptime-*) echo "runner compile refused" >&2; exit 1 ;;
  esac
done
exec "$real_cc" "\$@"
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
# ---- ⑧ 构建期 I/O：读记账、写限制、stdin、时间与环境守卫 ----------------
io_checks() {
    local dir="$tmp/io"
    mkdir -p "$dir" || return
    local data="$dir/dep.txt" cache="$dir/cache" got
    printf 'ABCD' >"$data"
    sed "s|@DEP@|$data|" tests/comptime/tmpl_read.extc >"$dir/read.extc"

    # 读入的文件是缓存依赖：第一次构建写下缓存，命中时连 C 编译器都不起
    if ! EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --no-line-map -o "$dir/r1.c" "$dir/read.extc" 2>"$dir/r1.err"; then
        bad "read -> 构建期读文件失败：$(head -1 "$dir/r1.err")"
        return
    fi
    if ! "$CC" -std=c11 -fwrapv -O2 -pthread -o "$dir/r1" "$dir/r1.c" 2>"$dir/r1.cerr"; then
        bad "read -> 产物编不过：$(head -1 "$dir/r1.cerr")"
        return
    fi
    got=$(timeout 20 "$dir/r1")
    if [ "$got" = 65 ]; then
        ok "read -> 构建期读到文件内容（$got）"
    else
        bad "read -> 运行输出 [$got]"
    fi
    if ! CC=/bin/false EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --no-line-map -o "$dir/r2.c" "$dir/read.extc" 2>"$dir/r2.err"; then
        bad "read -> 读文件的结果没进缓存：$(head -1 "$dir/r2.err")"
        return
    fi
    if cmp -s "$dir/r1.c" "$dir/r2.c"; then
        ok "read -> 命中缓存，CC=/bin/false 仍构建且产物相同"
    else
        bad "read -> 命中与未命中的产物不同"
    fi
    printf 'ZZZZ' >"$data"
    if CC=/bin/false EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --no-line-map -o "$dir/r3.c" "$dir/read.extc" 2>"$dir/r3.err"; then
        bad "read -> 依赖文件变了还命中旧值"
    else
        ok "read -> 依赖文件的摘要变了，缓存失效"
    fi
    printf 'ABCD' >"$data"
    if CC=/bin/false EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --no-line-map -o "$dir/r4.c" "$dir/read.extc" 2>"$dir/r4.err" && cmp -s "$dir/r1.c" "$dir/r4.c"; then
        ok "read -> 文件恢复后重新命中"
    else
        bad "read -> 文件恢复后没有命中"
    fi

    # 写构建目录之外必须 trap，而且不能先把文件建出来（O_CREAT 之前就要拦）
    sed "s|@OUT@|$dir/outside.txt|" tests/comptime/tmpl_write.extc >"$dir/write.extc"
    if timeout 30 "$EXTC" -o "$dir/w.c" "$dir/write.extc" >"$dir/w.out" 2>"$dir/w.err"; then
        bad "write -> 构建期往构建目录之外写文件竟然成功"
    elif grep -q "build-time code cannot write" "$dir/w.err"; then
        if [ -e "$dir/outside.txt" ]; then
            bad "write -> trap 之前文件已经被建出来了"
        else
            ok "write -> 写构造目录之外被 trap，文件没建出来"
        fi
    else
        bad "write -> 文案不符：$(head -1 "$dir/w.err")"
    fi

    # stdin 必须是 EOF，不能挂住构建
    if ! "$EXTC" -w --no-line-map -o "$dir/stdin.c" tests/comptime/pos_stdin.extc 2>"$dir/stdin.err"; then
        bad "stdin -> 构建失败：$(head -1 "$dir/stdin.err")"
    elif ! "$CC" -std=c11 -fwrapv -O2 -pthread -o "$dir/stdin" "$dir/stdin.c" 2>"$dir/stdin.cerr"; then
        bad "stdin -> 产物编不过：$(head -1 "$dir/stdin.cerr")"
    else
        got=$(timeout 20 "$dir/stdin")
        if [ "$got" = -1 ]; then
            ok "stdin -> 构建期读 stdin 得到 EOF"
        else
            bad "stdin -> 读到 [$got]"
        fi
    fi

    # 时钟与环境变量默认 trap；显式放行后可以求值，但结果不进缓存
    if "$EXTC" -o "$dir/t.c" tests/comptime/fail_time.extc 2>"$dir/t.err"; then
        bad "time -> 构建期读时钟没被拦"
    elif grep -q "build-time code cannot read the clock" "$dir/t.err"; then
        ok "time -> 默认 trap"
    else
        bad "time -> 文案不符：$(head -1 "$dir/t.err")"
    fi
    rm -rf "$dir/allowtime"
    if ! EXTC_COMPTIME_CACHE_DIR="$dir/allowtime" "$EXTC" --comptime-allow=time -o "$dir/t2.c" tests/comptime/fail_time.extc 2>"$dir/t2.err"; then
        bad "time -> --comptime-allow=time 没放行：$(head -1 "$dir/t2.err")"
    elif [ -n "$(find "$dir/allowtime" -name "*.bin" 2>/dev/null)" ]; then
        bad "time -> 放行不确定调用之后仍然写了缓存"
    else
        ok "time -> --comptime-allow=time 放行且不缓存"
    fi
    if "$EXTC" -o "$dir/ev.c" tests/comptime/fail_env.extc 2>"$dir/ev.err"; then
        bad "env -> 构建期读环境变量没被拦"
    elif grep -q "build-time code cannot read the environment" "$dir/ev.err"; then
        ok "env -> 默认 trap"
    else
        bad "env -> 文案不符：$(head -1 "$dir/ev.err")"
    fi
    rm -rf "$dir/allowenv"
    if ! EXTC_COMPTIME_CACHE_DIR="$dir/allowenv" "$EXTC" --comptime-allow=env -o "$dir/ev2.c" tests/comptime/fail_env.extc 2>"$dir/ev2.err"; then
        bad "env -> --comptime-allow=env 没放行：$(head -1 "$dir/ev2.err")"
    elif [ -n "$(find "$dir/allowenv" -name "*.bin" 2>/dev/null)" ]; then
        bad "env -> 放行不确定调用之后仍然写了缓存"
    else
        ok "env -> --comptime-allow=env 放行且不缓存"
    fi

    # 入口文件直接声明的 extern! 允许调用，但结果不可记账，所以不缓存
    rm -rf "$dir/extcache"
    if ! EXTC_COMPTIME_CACHE_DIR="$dir/extcache" "$EXTC" -o "$dir/e.c" tests/comptime/pos_extern.extc 2>"$dir/e.err"; then
        bad "extern -> 构建失败：$(head -1 "$dir/e.err")"
    elif grep -q "comptime code calls getpid; result is not cached" "$dir/e.err" && [ -z "$(find "$dir/extcache" -name "*.bin" 2>/dev/null)" ]; then
        ok "extern -> 警告并未缓存"
    else
        bad "extern -> 缺警告或仍写了缓存：$(head -1 "$dir/e.err")"
    fi

    # 内存预算量的是常驻内存：运行时预留大块地址空间（基质），不能算进预算
    if EXTC_COMPTIME_MEM=1 "$EXTC" --no-comptime-cache -o "$dir/mem.c" tests/comptime/pos_basic.extc 2>"$dir/mem.err"; then
        bad "mem -> 1 MiB 预算下竟然求值成功"
    elif grep -q "resident memory (EXTC_COMPTIME_MEM)" "$dir/mem.err"; then
        ok "mem -> 超预算被杀，文案说明是常驻内存"
    else
        bad "mem -> 文案不符：$(head -1 "$dir/mem.err")"
    fi
}
io_checks
big_checks

# ---- ⑨ 设计判据：表身份、溯源清单、读依赖的增删改、--check-only、8 MiB 侧文件 ----
criteria_checks() {
    local dir="$tmp/crit"
    mkdir -p "$dir" || return

    # 判据 1：一份常量对象、两个站点，值与运行期算出来的逐位相同
    if ! "$EXTC" -w --no-line-map -o "$dir/table.c" tests/comptime/pos_table.extc 2>"$dir/table.err"; then
        bad "table -> 编译失败：$(head -1 "$dir/table.err")"
    elif ! "$CC" -std=c11 -fwrapv -O2 -pthread -o "$dir/table" "$dir/table.c" 2>"$dir/table.cerr"; then
        bad "table -> 产物编不过：$(head -1 "$dir/table.cerr")"
    else
        local n uses got
        n=$(grep -c 'static EXTC_UNUSED const union' "$dir/table.c")
        uses=$(grep -o '__extc_ct_0.v' "$dir/table.c" | wc -l)
        got=$(timeout 20 "$dir/table")
        if [ "$n" = 1 ] && [ "$uses" -ge 2 ] && [ "$got" = "0 65025" ]; then
            ok "table -> 1 份常量对象、$uses 处读取，与运行期逐位相同"
        else
            bad "table -> 对象 $n 个、读取 $uses 处、输出 [$got]"
        fi
    fi

    # 判据 4/5：读入文件构建 -> 溯源清单记摘要；改一字节产物变化；删文件报出路径
    local data="$dir/weights.bin" cache="$dir/cache" sum
    printf 'ABCD' >"$data"
    sed "s|@DEP@|$data|" tests/comptime/tmpl_read.extc >"$dir/read.extc"
    if ! EXTC_RUN_DIR="$dir/build" EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --build -o "$dir/w1.bin" "$dir/read.extc" 2>"$dir/w1.err"; then
        bad "weights -> --build 失败：$(head -1 "$dir/w1.err")"
        return
    fi
    sum=$(sha256sum "$data" | cut -d' ' -f1)
    if [ -s "$dir/build/read.ct.deps" ] && grep -qF "$sum" "$dir/build/read.ct.deps" && grep -qF "$data" "$dir/build/read.ct.deps"; then
        ok "weights -> 溯源清单记录路径与摘要"
    else
        bad "weights -> 溯源清单缺摘要或路径"
    fi
    cp "$dir/build/read.c" "$dir/read_before.c"
    printf 'ZZZZ' >"$data"
    if ! EXTC_RUN_DIR="$dir/build" EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --build -o "$dir/w2.bin" "$dir/read.extc" 2>"$dir/w2.err"; then
        bad "weights -> 改一字节后构建失败：$(head -1 "$dir/w2.err")"
        return
    fi
    if cmp -s "$dir/read_before.c" "$dir/build/read.c"; then
        bad "weights -> 改一字节后产物没变"
    else
        ok "weights -> 改一字节后重建的产物不同"
    fi
    if [ "$(timeout 20 "$dir/w2.bin")" = 90 ]; then
        ok "weights -> 新值进产物（90）"
    else
        bad "weights -> 新值没进产物"
    fi
    rm -f "$data"
    if EXTC_RUN_DIR="$dir/build" EXTC_COMPTIME_CACHE_DIR="$cache" "$EXTC" -w --build -o "$dir/w3.bin" "$dir/read.extc" >"$dir/w3.out" 2>"$dir/w3.err"; then
        bad "weights -> 删掉读入文件竟然构建成功"
    elif grep -qF "$data" "$dir/w3.err"; then
        ok "weights -> 删掉读入文件时构建失败并指出路径"
    else
        bad "weights -> 失败消息没指出路径：$(head -1 "$dir/w3.err")"
    fi
    printf 'ABCD' >"$data"

    # 判据 10：--check-only 不执行（死循环 + 读不存在的文件）
    sed "s|@DEP@|$dir/absent.bin|" tests/comptime/pos_check_only.extc >"$dir/co.extc"
    rm -rf "$dir/co_cache"
    if timeout 10 env EXTC_COMPTIME_CACHE_DIR="$dir/co_cache" "$EXTC" --check-only "$dir/co.extc" 2>"$dir/co.err"; then
        if [ -z "$(find "$dir/co_cache" -name '*.bin' 2>/dev/null)" ]; then
            ok "check-only -> 不执行求值、无副作用"
        else
            bad "check-only -> 没执行却写了缓存"
        fi
    else
        bad "check-only -> 执行了求值：$(head -1 "$dir/co.err")"
    fi

    # 判据 9：8 MiB 值走侧文件，生成的 C 仍然很小
    local b8="$dir/big8" csize
    mkdir -p "$b8"
    if ! EXTC_RUN_DIR="$b8/build" EXTC_COMPTIME_CACHE_DIR="$b8/cache" "$EXTC" -w --build -o "$b8/big8.bin" tests/comptime/pos_big8.extc 2>"$b8/err"; then
        bad "big8 -> --build 失败：$(head -1 "$b8/err")"
        return
    fi
    csize=$(wc -c <"$b8/build/pos_big8.c")
    if [ "$csize" -lt 1048576 ] && [ "$(wc -c <"$b8/build/pos_big8.ct0.bin" 2>/dev/null || echo 0)" -eq 8388608 ]; then
        ok "big8 -> 8 MiB 值在侧文件里，生成的 C 只有 $csize 字节"
    else
        bad "big8 -> 生成 C $csize 字节或侧文件大小不对"
    fi
    if [ "$(timeout 20 "$b8/big8.bin")" = "9 48 63" ]; then
        ok "big8 -> 运行期读到的字节与构建期一致"
    else
        bad "big8 -> 运行输出 [$(timeout 20 "$b8/big8.bin")]"
    fi
}
# ---- ⑩ 缓存的键与完整性：相对路径随工作目录、负载摘要 ----
cache_integrity_checks() {
    local dir="$tmp/cacheint"
    mkdir -p "$dir/a" "$dir/b" "$dir/cache"
    printf 'ABCD' > "$dir/a/data.bin"
    printf 'ZZZZ' > "$dir/b/data.bin"
    cat > "$dir/rel.extc" <<'EOF'
use std::fs

@comptime fn firstByte() -> i64 {
    var f = fs::openRead("data.bin")!
    var buf: [4]u8
    let n = f.readAll(buf[..])!
    f.close()!
    return i64(buf[0])
}

fn main() {
    println(firstByte())
}
EOF
    local xabs=$EXTC
    case $xabs in /*) ;; *) xabs=$(pwd)/${xabs#./} ;; esac
    if ( cd "$dir/a" && EXTC_COMPTIME_CACHE_DIR="$dir/cache" "$xabs" -w --no-line-map -o "$dir/a.c" "$dir/rel.extc" >"$dir/a.log" 2>&1 && "$CC" -std=c11 -fwrapv -O2 -pthread -o "$dir/a.bin" "$dir/a.c" && [ "$("$dir/a.bin")" = 65 ] ); then
        ok "cwd -> 工作目录 a 读到 65"
    else
        bad "cwd -> 工作目录 a 的构建或结果不对：$(cat "$dir/a.log" 2>/dev/null | head -1)"
    fi
    if ( cd "$dir/b" && EXTC_COMPTIME_CACHE_DIR="$dir/cache" "$xabs" -w --no-line-map -o "$dir/b.c" "$dir/rel.extc" >"$dir/b.log" 2>&1 && "$CC" -std=c11 -fwrapv -O2 -pthread -o "$dir/b.bin" "$dir/b.c" && [ "$("$dir/b.bin")" = 90 ] ); then
        ok "cwd -> 工作目录 b 读到 90（没有复用 a 的值）"
    else
        bad "cwd -> 工作目录 b 的构建或结果不对：$(cat "$dir/b.log" 2>/dev/null | head -1)"
    fi
    local n
    n=$(ls "$dir/cache"/*.bin 2>/dev/null | wc -l)
    if [ "$n" = 2 ]; then
        ok "cwd -> 两个工作目录是两个缓存键"
    else
        bad "cwd -> 缓存键 $n 个，应为 2"
    fi
    local cdir="$dir/corrupt"
    mkdir -p "$cdir"
    if ! EXTC_COMPTIME_CACHE_DIR="$cdir" "$xabs" -w --no-line-map -o "$dir/basic.c" tests/comptime/pos_basic.extc >"$dir/basic.log" 2>&1; then
        bad "cache-int -> 首次构建失败：$(head -1 "$dir/basic.log")"
        return
    fi
    local f
    f=$(ls "$cdir"/*.bin 2>/dev/null | head -1)
    if [ -z "$f" ]; then
        bad "cache-int -> 首次构建没有写缓存"
        return
    fi
    cp "$f" "$dir/keep.bin"
    printf '\\xff' | dd of="$f" bs=1 seek=64 conv=notrunc status=none
    if EXTC_COMPTIME_CACHE_DIR="$cdir" CC=/bin/false "$xabs" -w --no-line-map -o "$dir/bad.c" tests/comptime/pos_basic.extc >"$dir/bad.log" 2>&1; then
        bad "cache-int -> 负载翻了一个字节仍被当成命中"
    else
        ok "cache-int -> 负载摘要不符时重新求值"
    fi
    cp "$dir/keep.bin" "$f"
    if EXTC_COMPTIME_CACHE_DIR="$cdir" CC=/bin/false "$xabs" -w --no-line-map -o "$dir/good.c" tests/comptime/pos_basic.extc >"$dir/good.log" 2>&1; then
        ok "cache-int -> 摘要恢复后重新命中"
    else
        bad "cache-int -> 恢复后的缓存没有命中"
    fi
}

# ---- ⑪ 库模块里的 extern! 是黑盒：结果不缓存（入口文件的 extern! 见 ⑧）
extern_checks() {
    local dir="$tmp/extern"
    mkdir -p "$dir"
    cat > "$dir/lib.extc" <<'EOF'
extern!("libc") fn getpid() -> i32 effects Thread=0 Addr=0 Cont=0 Ret=0

@comptime fn pid() -> i64 { return i64(getpid()) }
EOF
    cat > "$dir/main.extc" <<'EOF'
use lib

fn main() {
    println(lib::pid())
}
EOF
    local xabs=$EXTC
    case $xabs in /*) ;; *) xabs=$(pwd)/${xabs#./} ;; esac
    local i outp="" warn=0 differ=0
    for i in 1 2; do
        if ( cd "$dir" && EXTC_COMPTIME_CACHE_DIR="$dir/cache" "$xabs" --build -o "$dir/p$i.bin" main.extc >"$dir/p$i.log" 2>&1 ); then
            if grep -q 'comptime code calls getpid; result is not cached' "$dir/p$i.log"; then warn=$((warn+1)); fi
            local v
            v=$("$dir/p$i.bin")
            if [ -n "$outp" ] && [ "$v" != "$outp" ]; then differ=1; fi
            outp=$v
        else
            bad "library-extern -> 第 $i 次构建失败：$(head -1 "$dir/p$i.log")"
            return
        fi
    done
    if [ "$warn" = 2 ]; then
        ok "library-extern -> 库模块的 extern! 让两次构建都警告且不缓存"
    else
        bad "library-extern -> 没有每次都警告（$warn/2）"
    fi
    local n
    n=$(ls "$dir/cache"/*.bin 2>/dev/null | wc -l)
    if [ "$n" = 0 ]; then
        ok "library-extern -> 缓存目录是空的"
    else
        bad "library-extern -> 缓存目录有 $n 个文件"
    fi
    if [ "$differ" = 1 ]; then
        ok "library-extern -> 两次求值各自真跑（pid 不同）"
    else
        bad "library-extern -> 两次结果是同一个值"
    fi
}
# ---- ⑫ 缓存的管理开关：清空、关掉、换目录、预算淘汰，都是缓存自己的事
cache_management_checks() {
    local dir="$tmp/cachemgmt"
    mkdir -p "$dir"
    cp tests/comptime/pos_basic.extc "$dir/p.extc"
    local xabs=$EXTC
    case $xabs in /*) ;; *) xabs=$(pwd)/$xabs ;; esac
    local cdir=$dir/cache

    # 清空：有内容时报告回收量、目录消失；再清空一次说它本来就是空的
    if ( cd "$dir" && EXTC_COMPTIME_CACHE_DIR="$cdir" "$xabs" -w --no-line-map -o "$dir/p.c" p.extc >"$dir/p.log" 2>&1 ); then
        local n out
        n=$(ls "$cdir"/*.bin 2>/dev/null | wc -l)
        out=$( cd "$dir" && EXTC_COMPTIME_CACHE_DIR="$cdir" "$xabs" --comptime-cache=clear 2>&1 )
        if [ "$n" = 1 ] && printf '%s' "$out" | grep -q 'cleared 1 build-time cache entry' && [ ! -e "$cdir" ]; then
            ok "cache-mgmt -> 清空报告回收量并删掉目录"
        else
            bad "cache-mgmt -> 清空输出不对（条目 $n）：$out"
        fi
        out=$( cd "$dir" && EXTC_COMPTIME_CACHE_DIR="$cdir" "$xabs" --comptime-cache=clear 2>&1 )
        if printf '%s' "$out" | grep -q 'the build-time cache is empty'; then
            ok "cache-mgmt -> 空缓存也说清楚了"
        else
            bad "cache-mgmt -> 空缓存输出不对：$out"
        fi
    else
        bad "cache-mgmt -> 首次构建失败：$(head -1 "$dir/p.log")"
        return
    fi

    # off 与旧拼写：都不建立缓存目录，生成的 C 与正常构建相同
    rm -rf "$cdir"
    if ( cd "$dir" && "$xabs" -w --no-line-map -o "$dir/off1.c" --comptime-cache=off p.extc >"$dir/off1.log" 2>&1 \
         && "$xabs" -w --no-line-map -o "$dir/off2.c" --no-comptime-cache p.extc >"$dir/off2.log" 2>&1 \
         && "$xabs" -w --no-line-map -o "$dir/on.c" p.extc >"$dir/on.log" 2>&1 ); then
        if [ ! -e "$cdir" ] && cmp -s "$dir/off1.c" "$dir/on.c" && cmp -s "$dir/off2.c" "$dir/on.c"; then
            ok "cache-mgmt -> off 与旧拼写都不写缓存，产物相同"
        else
            bad "cache-mgmt -> off 仍写了缓存或产物不同"
        fi
    else
        bad "cache-mgmt -> off 构建失败：$(head -1 "$dir/off1.log" 2>/dev/null)"
    fi

    # 缺值必须当场拒绝，不能悄悄当成默认
    if "$xabs" --comptime-cache >"$dir/e1.log" 2>&1; then
        bad "cache-mgmt -> --comptime-cache 缺值却成功了"
    elif grep -qF -- '--comptime-cache needs a value' "$dir/e1.log"; then
        ok "cache-mgmt -> --comptime-cache 缺值报错"
    else
        bad "cache-mgmt -> 缺值文案不对：$(head -1 "$dir/e1.log")"
    fi
    if "$xabs" --comptime-cache= >"$dir/e2.log" 2>&1; then
        bad "cache-mgmt -> --comptime-cache= 空值却成功了"
    elif grep -qF -- '--comptime-cache= needs a value' "$dir/e2.log"; then
        ok "cache-mgmt -> 空值报错"
    else
        bad "cache-mgmt -> 空值文案不对：$(head -1 "$dir/e2.log")"
    fi

    # 换目录：条目落在给的那个目录里，而不是默认目录
    if ( cd "$dir" && "$xabs" -w --no-line-map -o "$dir/custom.c" --comptime-cache="$dir/custom" p.extc >"$dir/custom.log" 2>&1 ); then
        local m
        m=$(ls "$dir/custom"/*.bin 2>/dev/null | wc -l)
        if [ "$m" = 1 ]; then
            ok "cache-mgmt -> --comptime-cache=DIR 用了给定目录"
        else
            bad "cache-mgmt -> 给定目录里是 $m 个条目"
        fi
    else
        bad "cache-mgmt -> 换目录构建失败：$(head -1 "$dir/custom.log")"
    fi

    # 预算淘汰：容量正好装两条，第三条进来时最近使用的那条留下
    rm -rf "$cdir" "$dir/s"
    mkdir -p "$dir/s"
    cp tests/comptime/pos_basic.extc "$dir/s/p.extc"
    local size nameA nameB left cap
    if ( cd "$dir/s" && EXTC_COMPTIME_CACHE_DIR="$cdir" "$xabs" -w --no-line-map -o "$dir/s/a.c" p.extc >"$dir/s/a.log" 2>&1 ); then
        size=$(stat -c %s "$cdir"/*.bin | head -1)
        nameA=$(basename "$(ls "$cdir"/*.bin | head -1)")
        # 预算按 MiB 表达：取刚好装下两条的值（末位小数点后留一点余量，截断后正好是 2 条）
        cap=$(awk -v s="$size" 'BEGIN { printf "%.6f", (s * 2 + 0.5) / 1048576 }')
        sleep 0.05
        sed -i 's/double(21)/double(22)/' "$dir/s/p.extc"
        if ( cd "$dir/s" && EXTC_COMPTIME_CACHE_DIR="$cdir" EXTC_COMPTIME_CACHE_MAX=$cap \
                "$xabs" -w --no-line-map -o "$dir/s/b.c" p.extc >"$dir/s/b.log" 2>&1 ); then
            nameB=$(ls "$cdir"/*.bin | grep -v "$nameA" | head -1)
            nameB=$(basename "$nameB")
            # 把源改回第一条，命中 A 并让它成为最近使用的那条
            sed -i 's/double(22)/double(21)/' "$dir/s/p.extc"
            ( cd "$dir/s" && EXTC_COMPTIME_CACHE_DIR="$cdir" EXTC_COMPTIME_CACHE_MAX=$cap \
                "$xabs" -w --no-line-map -o "$dir/s/a2.c" p.extc >"$dir/s/a2.log" 2>&1 )
            sleep 0.05
            sed -i 's/double(21)/double(23)/' "$dir/s/p.extc"
            ( cd "$dir/s" && EXTC_COMPTIME_CACHE_DIR="$cdir" EXTC_COMPTIME_CACHE_MAX=$cap \
                "$xabs" -w --no-line-map -o "$dir/s/c.c" p.extc >"$dir/s/c.log" 2>&1 )
            left=$(ls "$cdir"/*.bin 2>/dev/null | wc -l)
            if [ "$left" = 2 ] && [ -e "$cdir/$nameA" ] && [ ! -e "$cdir/$nameB" ]; then
                ok "cache-mgmt -> 超预算时淘汰最久未用的条目（命中算使用）"
            else
                bad "cache-mgmt -> 淘汰结果不对：剩 $left 条，A=$([ -e "$cdir/$nameA" ] && echo 在 || echo 丢)，B=$([ -e "$cdir/$nameB" ] && echo 在 || echo 丢)"
            fi
        else
            bad "cache-mgmt -> 第二次构建失败：$(head -1 "$dir/s/b.log")"
        fi
    else
        bad "cache-mgmt -> 预算测试的首次构建失败：$(head -1 "$dir/s/a.log")"
    fi

    # 坏文件不读进内存：条目后面接 100 MiB 垃圾，仍必须重新求值
    rm -rf "$cdir" "$dir/h"
    mkdir -p "$dir/h"
    cp tests/comptime/pos_basic.extc "$dir/h/p.extc"
    if ( cd "$dir/h" && EXTC_COMPTIME_CACHE_DIR="$cdir" "$xabs" -w --no-line-map -o "$dir/h/ok.c" p.extc >"$dir/h/ok.log" 2>&1 ); then
        local big
        big=$(ls "$cdir"/*.bin | head -1)
        dd if=/dev/zero bs=1M count=100 status=none >> "$big"
        if ( cd "$dir/h" && EXTC_COMPTIME_CACHE_DIR="$cdir" CC=/bin/false "$xabs" -w --no-line-map -o "$dir/h/big.c" p.extc >"$dir/h/big.log" 2>&1 ); then
            bad "cache-mgmt -> 超大文件仍被当成命中"
        else
            ok "cache-mgmt -> 超出上限的条目不被读入内存（重新求值）"
        fi
        rm -rf "$cdir"
    else
        bad "cache-mgmt -> 坏文件测试的首次构建失败：$(head -1 "$dir/h/ok.log")"
    fi

    # 清空不动同目录里别人的文件
    rm -rf "$dir/mixed"
    mkdir -p "$dir/mixed"
    if ( cd "$dir" && EXTC_COMPTIME_CACHE_DIR="$dir/mixed" "$xabs" -w --no-line-map -o "$dir/m.c" p.extc >"$dir/m.log" 2>&1 ); then
        echo keep > "$dir/mixed/notes.txt"
        ( cd "$dir" && EXTC_COMPTIME_CACHE_DIR="$dir/mixed" "$xabs" --comptime-cache=clear >"$dir/m2.log" 2>&1 )
        if [ -f "$dir/mixed/notes.txt" ]; then
            ok "cache-mgmt -> 清空不碰同目录里别人的文件"
        else
            bad "cache-mgmt -> 清空删掉了别人的文件"
        fi
    else
        bad "cache-mgmt -> 混合目录的首次构建失败：$(head -1 "$dir/m.log")"
    fi
}

# ---- ⑬ 发布形态：--bundle 写出一个可搬走、只需要 C 编译器的目录 ----
bundle_checks() {
    local dir="$tmp/bundle"
    mkdir -p "$dir"
    local xabs=$EXTC
    case $xabs in /*) ;; *) xabs=$(pwd)/$xabs ;; esac

    # 参照：同一个程序用 --run 跑出来的 stdout，bundle 出来必须一样
    local ref
    if ! ref=$(EXTC_RUN_DIR="$dir/refbuild" "$xabs" --run tests/comptime/pos_bundle.extc 2>"$dir/ref.log" ); then
        bad "bundle -> 参照构建失败：$(head -1 "$dir/ref.log")"
        return
    fi

    # 大值（280 KB）进侧文件；目录里没有指向构建机的绝对路径
    if "$xabs" --bundle "$dir/b1" tests/comptime/pos_bundle.extc >"$dir/b1.log" 2>&1; then
        local blobs
        blobs=$(ls "$dir/b1"/*.ct0.bin 2>/dev/null | wc -l)
        if [ "$blobs" = 1 ] && [ "$(stat -c %s "$dir/b1"/*.ct0.bin)" = 280000 ]            && [ -f "$dir/b1/prog.c" ] && [ -f "$dir/b1/Makefile" ]; then
            ok "bundle -> 大值成为侧文件（*.ct.s + *.bin），目录里有 prog.c 与 Makefile"
        else
            bad "bundle -> 目录形状不对（侧文件 $blobs 个）"
        fi
        if grep -qF -- "$dir" "$dir/b1/Makefile" || grep -qF -- "$dir" "$dir/b1/prog.c"; then
            bad "bundle -> 目录里写了构建机的绝对路径"
        else
            ok "bundle -> 目录里没有绝对路径"
        fi
    else
        bad "bundle -> 构建失败：$(head -1 "$dir/b1.log")"
        return
    fi

    # 原地一条 make 就能构建，输出与参照相同
    if ( cd "$dir/b1" && make >"$dir/make1.log" 2>&1 && [ "$(./prog)" = "$ref" ] ); then
        ok "bundle -> 目录内一条 make 构建，输出与 --run 相同"
    else
        bad "bundle -> make 构建失败或输出不同：$(head -2 "$dir/make1.log" 2>/dev/null | tr '
' ' ')"
    fi

    # 整体搬走后仍然能构建；换一个 C 编译器也一样
    local cc2=clang
    command -v clang >/dev/null 2>&1 || cc2=$CC
    if mv "$dir/b1" "$dir/moved" && ( cd "$dir/moved" && make clean >/dev/null 2>&1; make CC=$cc2 >"$dir/make2.log" 2>&1 && [ "$(./prog)" = "$ref" ] ); then
        ok "bundle -> 搬走目录、换 $cc2 构建，输出仍然相同"
    else
        bad "bundle -> 搬走或换编译器后构建失败：$(head -2 "$dir/make2.log" 2>/dev/null | tr '
' ' ')"
    fi

    # 小值不进侧文件：目录里只有 prog.c 与 Makefile（外加溯源清单）
    if "$xabs" --bundle "$dir/small" tests/comptime/pos_basic.extc >"$dir/small.log" 2>&1        && ( cd "$dir/small" && make >"$dir/makes.log" 2>&1 && [ "$(./prog)" = 42 ] ); then
        if [ ! -e "$dir/small"/*.ct0.bin ] && [ -f "$dir/small/prog.c" ]; then
            ok "bundle -> 小值不进侧文件，构建后输出 42"
        else
            bad "bundle -> 小值也写了侧文件"
        fi
    else
        bad "bundle -> 小值 bundle 失败：$(head -2 "$dir/small.log" 2>/dev/null | tr '
' ' ')"
    fi

    # 与别的输出形态组合必须当场拒绝，缺值也要说清楚
    if "$xabs" --bundle "$dir/x" --build tests/comptime/pos_basic.extc >"$dir/c1.log" 2>&1; then
        bad "bundle -> 与 --build 组合却成功了"
    elif grep -qF -- 'cannot be combined with' "$dir/c1.log"; then
        ok "bundle -> 与 --build 组合被拒绝"
    else
        bad "bundle -> 组合拒绝的文案不对：$(head -1 "$dir/c1.log")"
    fi
    if "$xabs" --bundle "$dir/x" -o "$dir/x.c" tests/comptime/pos_basic.extc >"$dir/c2.log" 2>&1; then
        bad "bundle -> 与 -o 组合却成功了"
    elif grep -qF -- 'cannot be combined with' "$dir/c2.log"; then
        ok "bundle -> 与 -o 组合被拒绝"
    else
        bad "bundle -> 组合拒绝的文案不对：$(head -1 "$dir/c2.log")"
    fi
    if "$xabs" --bundle >"$dir/c3.log" 2>&1; then
        bad "bundle -> 缺目录却成功了"
    elif grep -qF -- 'needs a directory' "$dir/c3.log"; then
        ok "bundle -> 缺目录报错"
    else
        bad "bundle -> 缺目录的文案不对：$(head -1 "$dir/c3.log")"
    fi
}

criteria_checks
cache_integrity_checks
extern_checks
cache_management_checks
bundle_checks

echo
echo "$pass 通过 / $fail 失败"
[ "$fail" = 0 ]
