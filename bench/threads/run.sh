#!/usr/bin/env bash
# bench/threads/run.sh —— 通用并发的两条性能下限与无泄漏、确定性判据（口径见同目录 SPEC.md）。
#
# 用法：
#   bash bench/threads/run.sh           完整一轮，写 bench/threads/RESULTS.md
#   RUNS=1 bash bench/threads/run.sh    快速跑一遍
#
# 可覆盖：EXTC、CC、RUNS、PIN_ONE（单任务臂绑的核）、PIN_FOUR（4 生产者臂绑的核）。
set -uo pipefail
cd "$(dirname "$0")/../.."

EXTC=${EXTC:-./build/extc}
CC=${CC:-cc}
RUNS=${RUNS:-5}
PIN_ONE=${PIN_ONE:-2}
PIN_FOUR=${PIN_FOUR:-2-5}
B=build/threads
RAW=$B/raw.txt
mkdir -p "$B"
: > "$RAW"

fail=0
PASS_SPAWN=FAIL
PASS_CHAN=FAIL
PASS_LEAK=FAIL
PASS_DET=FAIL
note() { printf "  %-5s %s\n" "$1" "$2"; }
bad()  { note FAIL "$1"; fail=1; }

command -v taskset >/dev/null 2>&1 || { echo "FAIL: 找不到 taskset（绑核是口径的一部分）" >&2; exit 1; }
command -v /usr/bin/time >/dev/null 2>&1 || { echo "FAIL: 找不到 /usr/bin/time" >&2; exit 1; }
[ -x "$EXTC" ] || { echo "FAIL: 找不到前端 $EXTC（先 make -j8）" >&2; exit 1; }

echo "== 构建三个臂"
for t in spawn chan leak; do
    "$EXTC" -w --no-line-map -o "$B/$t.c" "bench/threads/$t.extc" || { echo "FAIL: extC 编 $t 失败" >&2; exit 1; }
    "$CC" -std=c11 -fwrapv -O2 -pthread -o "$B/$t" "$B/$t.c" || { echo "FAIL: cc 编 $t 失败" >&2; exit 1; }
done

# ---- 1. spawn + join 往返 ----
echo "== spawn + join：每轮 2000 次，取 $RUNS 轮里的 best"
best=0
r=0
while [ "$r" -lt "$RUNS" ]; do
    out=$(taskset -c "$PIN_ONE" "$B/spawn") || { bad "spawn 跑失败"; break; }
    grep -qx "acc=2021100" <<<"$out" || { bad "spawn 校验和不对：$(head -1 <<<"$out")"; break; }
    ns=$(awk -F= '$1=="total_ns"{print $2}' <<<"$out")
    echo "spawn run=$r total_ns=$ns" >> "$RAW"
    if [ "$r" -eq 0 ] || [ "$ns" -lt "$best" ]; then best=$ns; fi
    r=$((r+1))
done
SPAWN_US=$(awk -v ns="$best" 'BEGIN{printf "%.2f", ns/2000/1000}')
if [ "$(awk -v v="$SPAWN_US" 'BEGIN{print (v < 100) ? 1 : 0}')" = 1 ]; then
    PASS_SPAWN=PASS
    note ok "spawn+join ${SPAWN_US} µs/个（下限 100）"
else
    bad "spawn+join ${SPAWN_US} µs/个，超过下限 100"
fi

# ---- 2. 4 生产者 1M 条 i64 ----
echo "== 通道吞吐：4 个任务各 25 万条，取 $RUNS 轮里的 best"
best=0
r=0
while [ "$r" -lt "$RUNS" ]; do
    out=$(taskset -c "$PIN_FOUR" "$B/chan") || { bad "chan 跑失败"; break; }
    grep -qx "sum=499999500000" <<<"$out" && grep -qx "got=1000000" <<<"$out" \
        || { bad "chan 校验和不对：$(head -1 <<<"$out")"; break; }
    ns=$(awk -F= '$1=="total_ns"{print $2}' <<<"$out")
    echo "chan run=$r total_ns=$ns" >> "$RAW"
    if [ "$r" -eq 0 ] || [ "$ns" -lt "$best" ]; then best=$ns; fi
    r=$((r+1))
done
CHAN_MS=$(awk -v ns="$best" 'BEGIN{printf "%.1f", ns/1000000}')
CHAN_RATE=$(awk -v ns="$best" 'BEGIN{printf "%.2f", 1000000.0/(ns/1000000000.0)/1000000.0}')
if [ "$(awk -v v="$CHAN_RATE" 'BEGIN{print (v > 1) ? 1 : 0}')" = 1 ]; then
    PASS_CHAN=PASS
    note ok "1M 条 ${CHAN_MS} ms = ${CHAN_RATE} M/s（下限 1 M/s）"
else
    bad "通道吞吐 ${CHAN_RATE} M/s，低于下限 1 M/s"
fi

# ---- 3. 确定性：同一程序 20 次，stdout 逐字节相同 ----
echo "== 确定性：chan 连跑 20 次，前两行必须逐字节相同"
ref=$("$B/chan" | head -2)
REF_LINE=$(head -1 <<<"$ref")
bad_runs=0
i=0
while [ "$i" -lt 20 ]; do
    cur=$("$B/chan" | head -2)
    [ "$cur" = "$ref" ] || bad_runs=$((bad_runs+1))
    i=$((i+1))
done
if [ "$bad_runs" = 0 ]; then
    PASS_DET=PASS
    note ok "20 次 stdout 相同（$REF_LINE）"
else
    bad "有 $bad_runs 次 stdout 不同"
fi

# ---- 4. 无泄漏：LSan 下 10,000 次 spawn/join + 1,000,000 条消息 ----
echo "== 无泄漏：10,000 次 spawn/join + 1,000,000 条消息（LSan 判定退出码）"
out=$(taskset -c "$PIN_FOUR" "$B/leak") || { bad "leak 跑失败"; out=""; }
grep -qx "tasks=10000" <<<"$out" && grep -qx "msgs=1000000" <<<"$out" \
    && grep -qx "sum=499999500000" <<<"$out" \
    || bad "leak 校验和不对：$(head -1 <<<"$out")"
RSS_KB=$(/usr/bin/time -f "%M" taskset -c "$PIN_FOUR" "$B/leak" 2>&1 >/dev/null | tail -1)
echo "leak_rss_kb=$RSS_KB" >> "$RAW"
if "$CC" -O1 -g -std=c11 -fwrapv -pthread -fsanitize=address -o "$B/leak_asan" "$B/leak.c" \
        && ASAN_OPTIONS=detect_leaks=1 setarch -R "$B/leak_asan" >/dev/null 2>"$B/asan.err"; then
    PASS_LEAK=PASS
    note ok "LSan 干净（峰值 RSS ${RSS_KB} KB）"
else
    bad "LSan 报了泄漏或错误：$(head -3 "$B/asan.err" | tr "\n" " ")"
fi

# ---- 报告 ----
MACHINE=$(grep -m1 "model name" /proc/cpuinfo | cut -d: -f2- | sed "s/^ *//")
KERNEL=$(uname -r)
NPROC=$(nproc)
CCV=$("$CC" --version | head -1)
BT='`'

{
    echo "# bench/threads —— 通用并发（nursery / spawn / chan）的下限"
    echo
    echo "> 本文件由 ${BT}bench/threads/run.sh${BT} 生成，**别手改**；重跑写数字请跑它。"
    echo
    echo "## 机器与口径"
    echo
    echo "| 项 | 值 |"
    echo "|---|---|"
    echo "| CPU | ${BT}$MACHINE${BT} |"
    echo "| 内核 | ${BT}$KERNEL${BT} |"
    echo "| nproc | ${BT}$NPROC${BT} |"
    echo "| C 编译器 | ${BT}$CCV${BT} |"
    echo "| extC 前端 | ${BT}$EXTC${BT} |"
    echo "| 钉核 | 单任务臂 ${BT}$PIN_ONE${BT} · 4 生产者臂 ${BT}$PIN_FOUR${BT} |"
    echo "| RUNS（取 best） | ${BT}$RUNS${BT} |"
    echo
    echo "形状与判据见 SPEC.md：spawn+join 是一个空任务的往返；通道是 4 个任务各 25 万条进同一个"
    echo "容量 1024 的通道、主线程全部取走；计时是程序内的单调钟，只包住要量的那段。"
    echo
    echo "## 结果"
    echo
    echo "| 判据 | 下限 | 实测 | 判定 |"
    echo "|---|---:|---:|---|"
    echo "| spawn + join 往返 | < 100 µs | $SPAWN_US µs | $PASS_SPAWN |"
    echo "| 4 线程 1M 条 i64 消息 | > 1 M/s | $CHAN_RATE M/s（$CHAN_MS ms） | $PASS_CHAN |"
    echo "| 无泄漏（10,000 任务 + 1,000,000 条消息） | LSan 干净 | 峰值 RSS $RSS_KB KB | $PASS_LEAK |"
    echo "| 确定性 | 20 次 stdout 逐字节相同 | $REF_LINE | $PASS_DET |"
    echo
    echo "原始输出（每轮的 total_ns 与 RSS）在 ${BT}build/threads/raw.txt${BT}，不入库。"
} > bench/threads/RESULTS.md

echo
echo "results: bench/threads/RESULTS.md"
if [ "$fail" = 0 ]; then echo "bench/threads: ok"; else echo "bench/threads: FAIL"; fi
exit "$fail"
