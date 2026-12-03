#!/usr/bin/env bash
# 通用并发（任务并行）的判据：nursery + spawn + task<T> + chan<T>（设计见文档仓的并发设计页）。
#
# 判据：
#   ① 正例：nursery / spawn / join / 通道方法都能通过类型检查；
#   ② 拒绝：R0、R1、R2、R4、R6、R7、R8 与两条运行期禁忌各一个用例，必须失败且文案稳定；
#   ③ 真跑：spawn/join 的返回值、任务 arena 在 join 时并入父帧、trap 传播、反复 spawn、
#      join 按调用顺序取结果——编译、运行、比 stdout / stderr / 退出码；
#   ④ 真跑：通道的收发、有界背压、结构体消息、关闭语义、eventfd 供 epoll 用（唤醒不丢）；
#      拥有存储的容器与 @value 串按值过通道（一搬一拷，两个主人各一个）；
#   ⑤ 块形态 spawn { ... }：捕获按值变成参数、嵌套 nursery、trap 之后其余任务照样跑完；
#   ⑥ 快照发布：shared<T> 的 publish / snapshot / generation，旧快照在最后一个读者离开时才归还，
#      元素必须是纯数据（快照只 free 字节，不跑元素钩子），
#      读者任务与写者任务并行。
#   ⑦ 分片容器：partitionedMap<K,V> 的 8 片各交给一个任务填、join 后装回，通道报回条数、
#      快照发布汇总每片大小——容器按片搬家，任何时刻一片只有一个主人。
set -u
cd "$(dirname "$0")/../.."
EXTC=${EXTC:-./build/extc}
CC=${CC:-cc}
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

# build <name> <source>  -> 编 C + 编可执行；失败时打印前两行并返回 1
build() {
    local name=$1 src=$2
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

# run <name> <source> <期望 stdout>：退出码 0 且 stdout 逐字节相等
run() {
    local name=$1 src=$2 want=$3
    build "$name" "$src" || return
    # 20 s 上限：死锁的用例必须报红，不能把整档挂住。
    local got; got=$(timeout 20 "$tmp/$name" 2>"$tmp/$name.runerr"); local rc=$?
    if [ "$rc" = 0 ] && [ "$got" = "$want" ]; then
        ok "$name -> $got"
    else
        bad "$name -> 退出码 $rc，stdout [$got]，stderr [$(head -1 "$tmp/$name.runerr")]"
    fi
}

# run_trap <name> <source> <期望 stderr 片段>：退出码 1、stdout 为空、stderr 有那段文字
run_trap() {
    local name=$1 src=$2 want=$3
    build "$name" "$src" || return
    # 20 s 上限：死锁的用例必须报红，不能把整档挂住。
    local got; got=$(timeout 20 "$tmp/$name" 2>"$tmp/$name.runerr"); local rc=$?
    if [ "$rc" = 1 ] && [ -z "$got" ] && grep -qF -- "$want" "$tmp/$name.runerr"; then
        ok "$name -> 退出 1，stderr 有「$want」"
    else
        bad "$name -> 退出码 $rc，stdout [$got]，stderr [$(head -1 "$tmp/$name.runerr")]"
    fi
}

# run_trap_cont <name> <source> <期望 stdout> <期望 stderr 片段>：v1 不取消 —— 一个任务 trap 后其余任务跑完，
# 进程退出码非零、stdout 有那条任务的输出。
run_trap_cont() {
    local name=$1 src=$2 wantOut=$3 wantErr=$4
    build "$name" "$src" || return
    # 20 s 上限：死锁的用例必须报红，不能把整档挂住。
    local got; got=$(timeout 20 "$tmp/$name" 2>"$tmp/$name.runerr"); local rc=$?
    if [ "$rc" = 1 ] && [ "$got" = "$wantOut" ] && grep -qF -- "$wantErr" "$tmp/$name.runerr"; then
        ok "$name -> 退出 1，先跑的仍在 [$got]，stderr 有「$wantErr」"
    else
        bad "$name -> 退出码 $rc，stdout [$got]，stderr [$(head -1 "$tmp/$name.runerr")]"
    fi
}
# run_clean <name> <source> <期望 stdout>：在 ASan/LSan 下跑 —— stdout 正确、退出码 0、没有任何泄漏
# 或越界报告。快照句柄「块结束时自动归还」只有这一档判据看得见：忘了写 release 的读者在普通构建
# 里只是慢一点，在这里是 56 字节的泄漏。
run_clean() {
    local name=$1 src=$2 want=$3
    if ! "$EXTC" -w --no-line-map -o "$tmp/$name.c" "$src" >"$tmp/$name.err" 2>&1; then
        bad "$name -> 编译失败：$(head -2 "$tmp/$name.err" | tr '\n' ' ')"
        return
    fi
    if ! "$CC" -std=c11 -fwrapv -O1 -g -pthread -fsanitize=address -o "$tmp/$name" "$tmp/$name.c" 2>"$tmp/$name.cerr"; then
        bad "$name -> ASan 编译失败：$(head -2 "$tmp/$name.cerr" | tr '\n' ' ')"
        return
    fi
    local got; got=$(timeout 60 "$tmp/$name" 2>"$tmp/$name.runerr"); local rc=$?
    if [ "$rc" = 0 ] && [ "$got" = "$want" ] && ! grep -q "LeakSanitizer\|AddressSanitizer" "$tmp/$name.runerr"; then
        ok "$name -> ASan 干净，$got"
    else
        bad "$name -> 退出码 $rc，stdout [$got]，stderr [$(head -1 "$tmp/$name.runerr")]"
    fi
}

# ---- ① 正例：语法与类型 ----------------
accept pos_two_tasks      # 两个任务、各自 join、结果相加
accept pos_chan           # 通道：任务里 send、父线程 recv
accept pos_void_task      # 无返回值的任务、裸 spawn 语句
accept pos_lend_after     # R3 随块结束：nursery 退出后同一片存储又能写了

# ---- ② 拒绝：每条规则一个 ----------------
reject neg_outside          '`spawn` is only legal inside a `nursery { ... }` block'
reject neg_thread_effects   'spawn target has thread effects'
reject neg_lend_mut         'cannot lend a mutable view to a task'
reject neg_shared_state     'this function cannot run on a task'
reject neg_task_escapes     'task handle escapes its nursery'
reject neg_chan_ref         'cannot cross a channel'
reject neg_spawn_coro       'cannot spawn a coroutine'
reject neg_spawn_recursive_global 'this function cannot run on a task'  # 环检测只放行递归本身，不放行 R1/R4
reject neg_nursery_return   'cannot leave a nursery early'
reject neg_rc_cross        'the reclamation layer cannot cross tasks'  # 发射期任务门禁在 --check-only 下也要报
reject neg_pool_target      'a task cannot make a place of its own yet'
reject neg_task_result_ref  'cannot come back from a task'
# 协程创建在任务里合法（M3：帧表/任务表/地方表都按线程分开），所以没有对应的反例；
# 被调函数有函数体时走查会进到它体内（没有 effects 行也一样）。
reject neg_lend_frozen      'it is lent to a nursery'
reject neg_lend_nested      'it is lent to a nursery'          # 内层结束不解冻外层的借出

# ---- ③ 真跑：发射与运行时 ----------------
run      run_slice      tests/threads/run_slice.extc      "15"
run      run_many       tests/threads/run_many.extc       "20100"
run      run_coro       tests/threads/run_coro.extc       "10"   # 任务里驱动协程：表是线程本地的
run      run_order      tests/threads/run_order.extc      "$(printf '3000000\n2000000\n1000000')"
run_trap run_trap       tests/threads/run_trap.extc       "trap: boom happened"
run      run_spawn_recursive tests/threads/run_spawn_recursive.extc "500500"  # 递归函数可以是 spawn 目标
run_trap run_trap_recursion tests/threads/run_trap_recursion.extc "trap: recursion too deep"  # 任务的 512 KB 栈到头时 trap 而不是 SIGSEGV
# 文件名不带 run_ 前缀：这条用例故意在 256 个活任务还没收尾时结束进程，TSan 的线程泄漏报告
# 是那个事实的正确记录、不是竞争，所以不进 gate_tsan 的语料。
run_trap run_trap_spawn_limit tests/threads/trap_spawn_limit.extc "trap: too many live tasks (the limit is 256)"  # 活任务上限是运行期 C 体里的闸门

# ---- ④ 真跑：通道 ----------------
run      run_chan_basic   tests/threads/run_chan_basic.extc   "$(printf -- '10\nfalse\n-1')"
run      run_chan_handoff tests/threads/run_chan_handoff.extc "10"
run      run_chan_many    tests/threads/run_chan_many.extc    "499500"
run      run_chan_struct  tests/threads/run_chan_struct.extc  "66"
run      run_chan_fd      tests/threads/run_chan_fd.extc      "$(printf -- '-1\n8\n7')"
run      run_chan_wakeup  tests/threads/run_chan_wakeup.extc  "199990000"   # 1 槽环 + epoll 等 fd：2 万条唤醒一条都不能丢
# 容器与 @value 串过通道：send 对具名 @noCopy 绑定标 move（调用方不再 drop），对带 clone 的 @value 元素发射 clone。
run      run_chan_map     tests/threads/run_chan_map.extc    "rounds=200 sum=12800 last=19963"
run      run_chan_string  tests/threads/run_chan_string.extc "msgs=5 total=205 len=41"

# ---- ⑤ 块形态：spawn { ... }（捕获按值进入任务） ----
accept pos_spawn_block      # 块里读外层局部：读变成合成函数的参数
reject neg_block_mut        'cannot lend a mutable view to a task'          # 捕获可变视图
reject neg_block_global     'a task block cannot use the module-level binding'  # R4 对块同样成立
reject neg_block_lambda     'a task block cannot take a lambda'             # lambda 带着外层帧
run      run_block_chan     tests/threads/run_block_chan.extc   "7"
run      run_block_copy     tests/threads/run_block_copy.extc   "$(printf -- '6\n5')"
run      run_nested         tests/threads/run_nested.extc       "$(printf -- '3\n4')"
run_trap_cont run_trap_continues tests/threads/run_trap_continues.extc "7" "trap: boom happened"

# ---- ⑥ 快照发布：shared<T> / snapshot<T> ----
accept pos_cell             # publish 收 slice、snapshot 交出只读快照，类型都对
reject neg_cell_slice       'cannot be published in a snapshot'   # 元素必须自包含（与 R7 同一条规则）
reject neg_cell_string      'has a `@drop` and cannot be published'  # 快照只拷字节、不跑元素钩子
reject neg_snap_cross       'cannot cross a thread'              # 快照句柄是一份读者的，复制会双重 release
run      run_cell           tests/threads/run_cell.extc           "$(printf -- '42\n1')"
run      run_cell_swap      tests/threads/run_cell_swap.extc      "$(printf -- '1\n3\n7\n2')"
run      run_cell_tasks     tests/threads/run_cell_tasks.extc     "$(printf -- '9\n9')"
run      run_cell_race      tests/threads/run_cell_race.extc      "$(printf -- '1000\nok')"   # 1000 代 + 两个读者各至少 2000 次快照
# 快照句柄的所有权协议：@noCopy 一个主人、块结束自动归还、clone 加一个主人、release 幂等且清空句柄。
reject   neg_snap_copy      'was moved into'                 # 句柄只有一个主人：按名字绑定到新名字是转移
run_clean run_snap_auto      tests/threads/run_snap_auto.extc      "15"          # 忘了 release 也不泄漏
run_clean run_snap_temp      tests/threads/run_snap_temp.extc      "$(printf -- '1\n7')"  # 临时句柄也在退出前收走
run      run_snap_clone      tests/threads/run_snap_clone.extc     "$(printf -- '2\n3')"
run      run_snap_release_twice tests/threads/run_snap_release_twice.extc "0"   # release 幂等、块尾自动释放是空操作
run_trap run_snap_released   tests/threads/run_snap_released.extc  "trap: read a snapshot that was released"

# ---- ⑦ 分片容器：8 个 handler 各领一片，按条数走通道，按片大小走快照 ----
run      run_partitioned   tests/threads/run_partitioned.extc   "$(printf -- 'handled=800\nlen=800\nsnap=800\nval=798\ngen=1')"
echo "threads：通过 $pass，失败 $fail"
[ "$fail" = 0 ]