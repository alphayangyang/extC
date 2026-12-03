#!/usr/bin/env bash
# 内联 C（inline_c）的判据：语法、边界、发射，以及第一个真正的标准库站点。
#
# 判据：
#   ① 正例：函数体是整段 C、文件级前言放 include 与 static helper、C 体互调（原型先发）、
#      slice 形参拆成两个 C 参数、effects noeffects；
#   ② 真跑：--run 的输出逐字节对；生成的 C 在 -Wall -Wextra -Werror 下能编，
#      EXTC_C_TRAP 走到 trap 路径并指向 .extC 的行号；
#   ③ 拒绝：非标准库（无 -fallow-c）、泛型、方法、混排、嵌套、未闭合、noeffects 混写、
#      @export、返回 view、结构体按值 —— 每条一个用例，文案稳定；
#   ④ --dump-c-bodies：函数体带签名、前言块带空签名，两种记录都有长度字段。
set -u
cd "$(dirname "$0")/../.."
EXTC=$(printenv EXTC)
[ -z "$EXTC" ] && EXTC=./build/extc
CC=$(printenv CC)
[ -z "$CC" ] && CC=cc
pass=0; fail=0
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

ok()  { echo "  ok   $1"; pass=$((pass+1)); }
bad() { echo "  FAIL $1"; fail=$((fail+1)); }

# accept <name>：只过类型检查（夹具用 -fallow-c 打开标准库之外的门）
accept() {
    local name=$1
    if "$EXTC" -fallow-c --check-only "tests/inline-c/$name.extc" >"$tmp/$name.out" 2>&1; then
        ok "$name -> 通过类型检查"
    else
        bad "$name -> 应通过却失败：$(grep -m1 error "$tmp/$name.out" | sed 's/^ *//')"
    fi
}

# reject <name> <文案片段> [noc]：必须失败且诊断里有这段文字；第三参数为 noc 时不加 -fallow-c
reject() {
    local name=$1 want=$2 mode=withc
    [ $# -ge 3 ] && mode=$3
    if [ "$mode" = noc ]; then
        "$EXTC" --check-only "tests/inline-c/$name.extc" >"$tmp/$name.out" 2>&1
    else
        "$EXTC" -fallow-c --check-only "tests/inline-c/$name.extc" >"$tmp/$name.out" 2>&1
    fi
    if [ $? = 0 ]; then
        bad "$name -> 应被拒绝却通过"
        return
    fi
    if grep -qF "$want" "$tmp/$name.out"; then
        ok "$name -> 拒绝：$(grep -m1 -F "$want" "$tmp/$name.out" | sed 's/^[^:]*:[0-9]*:[0-9]*: //')"
    else
        bad "$name -> 诊断里没有「$want」：$(head -1 "$tmp/$name.out")"
    fi
}

# run_out <name> <期望 stdout>：--run 的整段输出
run_out() {
    local name=$1 want=$2 got
    "$EXTC" -fallow-c --run "tests/inline-c/$name.extc" >"$tmp/$name.out" 2>"$tmp/$name.err"
    got=$(cat "$tmp/$name.out")
    if [ "$got" = "$want" ]; then
        ok "$name -> 运行输出『$got』"
    else
        bad "$name -> 期望『$want』，得到『$got』"
    fi
}

# run_trap <name> <期望 stderr 片段>：程序自己 trap，退出码 1
run_trap() {
    local name=$1 want=$2 rc
    "$EXTC" -fallow-c --run "tests/inline-c/$name.extc" >"$tmp/$name.out" 2>"$tmp/$name.err"
    rc=$?
    if [ "$rc" = 1 ] && grep -qF "$want" "$tmp/$name.err"; then
        ok "$name -> trap 且指向 .extC 行"
    else
        bad "$name -> 期望 rc=1 与「$want」，得到 rc=$rc：$(head -1 "$tmp/$name.err")"
    fi
}

# strict_c <name>：生成的 C 在 -Werror 下干净，编出的程序输出与 --run 相同
strict_c() {
    local name=$1
    if ! "$EXTC" -fallow-c -w --no-line-map -o "$tmp/$name.c" "tests/inline-c/$name.extc" >"$tmp/$name.gen" 2>&1; then
        bad "$name -> 生成 C 失败：$(head -1 "$tmp/$name.gen")"
        return
    fi
    if ! "$CC" -std=c11 -Wall -Wextra -Werror -fwrapv -O2 -pthread \
         -o "$tmp/$name" "$tmp/$name.c" 2>"$tmp/$name.cerr"; then
        bad "$name -> 生成 C 在 -Werror 下编不过：$(grep -m1 error "$tmp/$name.cerr")"
        return
    fi
    "$tmp/$name" >"$tmp/$name.wexc" 2>&1
    "$EXTC" -fallow-c --run "tests/inline-c/$name.extc" >"$tmp/$name.run" 2>&1
    if cmp -s "$tmp/$name.wexc" "$tmp/$name.run"; then
        ok "$name -> 生成 C 干净编过，输出与 --run 相同"
    else
        bad "$name -> 生成 C 的运行输出与 --run 不同"
    fi
}

echo "== ① 正例：语法、前言、互调、slice、noeffects"
accept pos_body
accept pos_prologue
accept pos_chain
accept pos_slice

echo "== ② 真跑：输出、trap、-Werror 下的生成 C"
run_out pos_body "42"
run_out pos_prologue "42 5"
run_out pos_chain "19"
run_out pos_slice "10 101"
run_out pos_chan "7"
run_out pos_spawn "42"
run_trap pos_trap "tests/inline-c/pos_trap.extc:4: trap: pick: negative index"
strict_c pos_prologue
strict_c pos_chain
strict_c pos_slice

echo "== ③ 拒绝：边界逐条"
reject neg_nostdlib "a C body is only allowed in the standard library" noc
reject neg_generic "a C body cannot be generic"
reject neg_method "a C body cannot be a method"
reject neg_mixed "a C body is the whole body"
reject neg_nested "a C body must be the whole body of a function"
reject neg_unclosed "body never closes"
reject neg_noeffects_mix "is the whole clause"
reject neg_export "a C body cannot be @exported"
reject neg_ret_view "a C body cannot use the caller arena"
reject neg_struct "which cannot be written in C"

echo "== ④ --dump-c-bodies：函数体带签名、前言块空签名"
"$EXTC" -fallow-c --dump-c-bodies tests/inline-c/pos_prologue.extc >"$tmp/dump.txt" 2>&1
if [ "$(grep -c '^##### body tests/inline-c/pos_prologue.extc:' "$tmp/dump.txt")" = 3 ]; then
    ok "dump -> 三条记录（两段正文 + 一段前言）"
else
    bad "dump -> 期望 3 条记录，得到 $(grep -c '^##### body ' "$tmp/dump.txt")"
fi
if grep -q 'prologue - 0 ' "$tmp/dump.txt"; then
    ok "dump -> 前言块用空签名的形状"
else
    bad "dump -> 没有前言块记录"
fi
if grep -q ' function twice ' "$tmp/dump.txt" && grep -q ' function length ' "$tmp/dump.txt"; then
    ok "dump -> 函数体记录带名字与签名长度"
else
    bad "dump -> 函数体记录缺失"
fi

echo "== ⑤ 编译器被复制走：标准库仍依 -I 认得出来"
mkdir -p "$tmp/bin" && cp "$EXTC" "$tmp/bin/extc"
if "$tmp/bin/extc" -I "$PWD/stdlib" --run tests/inline-c/pos_stdlib.extc >"$tmp/dup.out" 2>"$tmp/dup.err" \
   && [ "$(cat "$tmp/dup.out")" = "hi" ]; then
    ok "copied -> 复制到临时目录后，标准库的 C 体仍被接受"
else
    bad "copied -> 复制后失败：$(head -1 "$tmp/dup.err")"
fi


echo "== ⑥ 并发运行期模块按需装入：有 chan 才发 eventfd 的 C 体"
if "$EXTC" -w --no-line-map -o "$tmp/chan.c" tests/inline-c/pos_chan.extc 2>"$tmp/chan.gen"; then
    if grep -q "static inline int32_t extc_eventfdRaise" "$tmp/chan.c" \
       && grep -q "extc_eventfdRaise(c->efd)" "$tmp/chan.c"; then
        ok "chan -> 生成 C 里带运行期的 eventfd 辅助函数"
    else
        bad "chan -> 生成 C 里没有 eventfd 辅助函数"
    fi
    if "$CC" -std=c11 -Wall -Wextra -Werror -fwrapv -O2 -pthread -o "$tmp/chan" "$tmp/chan.c" 2>"$tmp/chan.cerr"; then
        ok "chan -> 带 C 体的生成 C 在 -Werror 下编过"
    else
        bad "chan -> 带 C 体的生成 C 编不过：$(grep -m1 error "$tmp/chan.cerr")"
    fi
else
    bad "chan -> 生成 C 失败：$(head -1 "$tmp/chan.gen")"
fi
if "$EXTC" -fallow-c -w --no-line-map -o "$tmp/nobody.c" tests/inline-c/pos_body.extc 2>/dev/null \
   && ! grep -q "extc_eventfd" "$tmp/nobody.c"; then
    ok "no chan -> 单线程程序的生成 C 里没有并发运行期"
else
    bad "no chan -> 单线程程序被拖进了并发运行期"
fi
# snapshot 也是 string / vector 的方法名：裸词不能把并发运行期拖进来。
if "$EXTC" -w --no-line-map -o "$tmp/stlsnap.c" examples/stl-string.extc 2>"$tmp/stlsnap.gen" \
   && ! grep -q "extc_eventfdRaise" "$tmp/stlsnap.c" \
   && ! grep -q "extc_cellPublish" "$tmp/stlsnap.c"; then
    ok "string.snapshot() -> 方法名不触发运行期装入"
else
    bad "string.snapshot() -> 方法名把并发运行期拖进了单线程程序"
fi
# 用 shared 的程序要装运行期模块：发布那条路径的 C 体得在。
if "$EXTC" -w --no-line-map -o "$tmp/cell.c" tests/threads/run_cell.extc 2>"$tmp/cell.gen" \
   && grep -q "static inline void extc_cellPublish" "$tmp/cell.c"; then
    ok "shared -> 生成 C 里带快照运行期的 C 体"
else
    bad "shared -> 生成 C 里没有快照运行期"
fi

echo "== ⑦ 线程运行期模块按需装入：有 spawn 才发线程的 C 体"
if "$EXTC" -w --no-line-map -o "$tmp/thr.c" tests/inline-c/pos_spawn.extc 2>"$tmp/thr.gen"; then
    if grep -q "static inline void extc_thrDieTask" "$tmp/thr.c" \
       && grep -q "extc_thrLiveEnter(EXTC_THR_MAX)" "$tmp/thr.c"; then
        ok "spawn -> 生成 C 里带线程运行期的 C 体"
    else
        bad "spawn -> 生成 C 里没有线程运行期的 C 体"
    fi
    if "$CC" -std=c11 -Wall -Wextra -Werror -fwrapv -O2 -pthread -o "$tmp/thr" "$tmp/thr.c" 2>"$tmp/thr.cerr"; then
        ok "spawn -> 带线程 C 体的生成 C 在 -Werror 下编过"
    else
        bad "spawn -> 带线程 C 体的生成 C 编不过：$(grep -m1 error "$tmp/thr.cerr")"
    fi
else
    bad "spawn -> 生成 C 失败：$(head -1 "$tmp/thr.gen")"
fi
if "$EXTC" -fallow-c -w --no-line-map -o "$tmp/nothr.c" tests/inline-c/pos_body.extc 2>/dev/null \
   && ! grep -q "extc_thrLiveEnter" "$tmp/nothr.c"; then
    ok "no task -> 不启动任务的生成 C 里没有线程运行期"
else
    bad "no task -> 不启动任务的程序被拖进了线程运行期"
fi

echo
echo "inline-c: 通过 $pass，失败 $fail"
[ "$fail" = 0 ]
