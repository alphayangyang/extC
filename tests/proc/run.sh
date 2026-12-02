#!/usr/bin/env bash
# tests/proc/run.sh —— **子进程**的常设验收：`std::proc` 拉起一个真程序、双向说话、收尸。
#
# 判据四条（每条都是一次真的 fork + pipe + execv）：
#   ① `/bin/echo`：从子进程的 stdout 读到它真正打印的那一行，退出码 0；
#   ② `/bin/cat`：写一行进子进程的 stdin、读回同样一行；`closeInput` 发 EOF 让它收尾，
#      否则 `wait` 会一直等一个永远等不到输入的孩子（`cat` 真的会等）；
#   ③ `/bin/sleep`：`waitTimeout` 到点返回 `none`，`terminate` 之后 `wait` 给出
#      128 + 15（被 SIGTERM 终止的退出码，与 shell 一致）；
#   ④ `/bin/true`：子进程退出后写它的 stdin ⇒ EPIPE 变成 -1，**父进程不被 SIGPIPE 带走**
#      （生成物在父进程里忽略了 SIGPIPE，这正是那层垫片的意义）；
#   ⑤ `dynamic`：命令名来自 `env::getenv`、参数是运行时拼的 `string`（都**没有** NUL
#      结尾）⇒ spawn 自己拷贝补 0，仍能起子进程。
set -u
cd "$(dirname "$0")/../.."
EXTC=${EXTC:-./build/extc}
CC=${CC:-cc}
export CC
# dynamic 用例的命令名从环境变量读，走「运行时拼出来的字符串」这条路径。
export EXTC_PROC_PATH=/bin/echo
fail=0

# check <名字> <期望 stdout>：跑一次 --run，逐字节比 stdout。
check() {
    local name="$1" want="$2" got
    if ! got=$("$EXTC" --run "tests/proc/$name.extc" 2>build/proc_$name.err); then
        echo "  FAIL $name  ->  跑不起来"
        sed 's/^/        /' "build/proc_$name.err" | head -6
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

mkdir -p build

check echo    "$(printf 'line:hello\ncode:0')"
check cat     "$(printf 'back:abc\nwrote:4 code:0')"
check timeout "$(printf 'still:true\ncode:143')"
check closed  "$(printf 'out:<none>\neof:true\nwrite:-1\ncode:0')"
check dynamic "$(printf 'out:dyn:amic\ncode:0')"

if [ "$fail" = 0 ]; then echo "tests/proc: 全过"; else echo "tests/proc: 有失败"; fi
exit "$fail"
