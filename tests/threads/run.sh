#!/usr/bin/env bash
# 通用并发（任务并行）的**检查器**判据：nursery + spawn + task<T> + chan<T>（设计见文档仓的并发设计页）。
#
# 这一档只跑类型检查（`--check-only`）：线程运行时要到 M2 才落地，所以正例"能过检查"、
# 负例"被拒绝且文案稳定"；发射本身另外测（M1 期间必须诚实报错，M2 起改成成功）。
#
# 判据：
#   ① 正例：nursery / spawn / join / 通道方法都能通过类型检查；
#   ② 拒绝：R0、R1、R2、R4、R6、R7、R8 各一个用例，必须失败且文案稳定；
#   ③ 诚实：M1 期间编译一个合法的 nursery 程序必须失败在"运行时未落地"那条上，不许静默生成错代码。
set -u
cd "$(dirname "$0")/../.."
EXTC=${EXTC:-./build/extc}
pass=0; fail=0
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

ok()  { echo "  ok   $1"; pass=$((pass+1)); }
bad() { echo "  FAIL $1"; fail=$((fail+1)); }

# accept <name>：正例，类型检查必须通过
accept() {
    local name=$1 src=tests/threads/$1.extc
    if "$EXTC" --check-only "$src" >"$tmp/$name.out" 2>&1; then
        ok "$name -> 通过类型检查"
    else
        bad "$name -> 应通过却失败：$(grep -m1 error "$tmp/$name.out" | sed 's/^ *//')"
    fi
}

# reject <name> <文案片段>：负例，必须失败且诊断里有这段文字
reject() {
    local name=$1 want=$2 src=tests/threads/$1.extc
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

# ---- ① 正例：语法与类型 ----------------
accept pos_two_tasks      # 两个任务、各自 join、结果相加
accept pos_chan           # 通道：任务里 send、父线程 recv
accept pos_void_task      # 无返回值的任务、裸 spawn 语句

# ---- ② 拒绝：每条规则一个 ----------------
reject neg_outside          '`spawn` is only legal inside a `nursery { ... }` block'
reject neg_thread_effects   'spawn target has thread effects'
reject neg_lend_mut         'cannot lend a mutable view to a task'
reject neg_shared_state     'this function cannot run on a task'
reject neg_task_escapes     'task handle escapes its nursery'
reject neg_chan_ref         'cannot cross a channel'
reject neg_spawn_coro       'cannot spawn a coroutine'
reject neg_nursery_return   'cannot leave a nursery early'

# ---- ③ 诚实：M2 之前发射必须报错，不静默 ----------------
if "$EXTC" -w --no-line-map -o "$tmp/emit.c" tests/threads/pos_two_tasks.extc >"$tmp/emit.out" 2>&1; then
    bad "emit -> 运行时还没落地，却生成了 C"
else
    if grep -qF 'not yet generated' "$tmp/emit.out"; then
        ok "emit -> 报"未落地"（M2 换成真发射）"
    else
        bad "emit -> 失败得不对：$(grep -m1 error "$tmp/emit.out" | sed 's/^ *//')"
    fi
fi

echo "threads：通过 $pass，失败 $fail"
[ "$fail" = 0 ]
