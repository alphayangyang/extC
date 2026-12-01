#!/usr/bin/env bash
# tests/map/run.sh —— **有序 map<K, V> 的常设验收**（POOLS.md §11：B 树；第一步是单节点有序表）
#
# 判据：
#   ① 正例：乱序插入后**按序**遍历正确 · 覆盖返回真 · 删中间键后仍有序 ✓
#   ② lowerBound 四个边界：空表 · 比最小还小 · 比最大还大 · 命中 ✓
#   ③ ASan 干净 ✓
#   （RSS churn 与 canary 两条判据要等节点搬进池之后再加：今天的实现是单个有序数组，
#     插入是 O(n) 搬移，1e6 轮的规模跑不动 —— 不是省略，是这一步还没有那个性质 ✓）
set -u
# LeakSanitizer 对这套内存模型没有意义（arena 到进程结束才释放），它在最小发行版里还会偶尔
# 在退出扫描时挂住 ⇒ 这里只抓越界与 use-after-free。
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}"
# gcc<=12 的 libasan 遇到 vm.mmap_rnd_bits=32 的新内核会**偶发**在启动阶段自己 SEGV
# （stderr 只有 DEADLYSIGNAL，然后挂住）；实测 32 路并发 9/32 次，关掉地址随机化后 0/32。
# 原因与三条出路见 tests/asan-probe.sh。这里只对本套件关随机化。
if [ -z "${EXTC_ASAN_NO_SETARCH:-}" ] && command -v setarch >/dev/null 2>&1 \
   && setarch "$(uname -m)" -R true >/dev/null 2>&1; then
    EXTC_ASAN_NO_SETARCH=1 exec setarch "$(uname -m)" -R bash "$0" "$@"
fi
cd "$(dirname "$0")/../.."
EXTC=./build/extc
CC=${CC:-cc}
fail=0
mkdir -p build

run_case() {
    local t=$1 out want ok=1 p
    if ! out=$("$EXTC" --run "tests/map/$t.extc" 2>&1); then
        echo "  FAIL $t  ->  编不过 / 跑不起来"; echo "$out" | sed 's/^/        /' | head -6; fail=1; return
    fi
    want=$(grep -o '// expect:.*' "tests/map/$t.extc" | sed 's|// expect: *||' | head -1)
    IFS='|' read -ra parts <<< "$want"
    for p in "${parts[@]}"; do echo "$out" | grep -qF -- "$p" || ok=0; done
    if [ "$ok" = 1 ]; then echo "  ok   $t  ->  $(echo "$out" | tr '\n' '|')"
    else echo "  FAIL $t  ->  输出里缺「$want」（$(echo "$out" | tr '\n' '|')）"; fail=1; fi
}

echo "== 正例：乱序插入 ⇒ 按序遍历 · 覆盖 · 删中间键 =="
run_case sorted

echo "== lowerBound 四边界 + 缺失路径 =="
run_case bounds

echo "== 压力：4001 键乱序插入（多层分裂）⇒ 按序遍历 · get · lowerBound · 删除后复核 =="
run_case stress

echo "== churn：5 轮「插满 2000 → 全删」⇒ 节点回收（nodeCount 不得随轮数线性增长）=="
run_case churn

echo "== shrink：2 万键插满后删到 100 ⇒ 活节点压实（水印下降），且压实后仍可插入 =="
run_case shrink

echo "== release：容器与运行期池一起活、一起还 =="
run_case release

echo "== 下标语法 m[k]（③ 第一步：只做读）=="
run_case index

echo "== 有序容器的最小/最大键（map 的 firstKey/lastKey、set 的 first/last）=="
run_case ends

echo "== 键只要求 <：结构体键的有序表（相等由 !(a<b) && !(b<a) 派生）=="
run_case structkey

echo "== churn（RSS）：1e6 轮与 1e5 轮的峰值 RSS 必须相当 =="
build_one() { "$EXTC" "tests/map/$2.extc" -o "build/$1.c" >/dev/null 2>&1 \
    && "$CC" -fwrapv -O1 -std=c11 "build/$1.c" -o "build/$1" >/dev/null 2>&1; }
peak() { /usr/bin/time -f %M "./build/$1" "$2" 2>&1 >/dev/null | tail -1; }
if build_one map-churn rss && build_one map-leak leak; then
    s=$(peak map-churn 100000); b=$(peak map-churn 1000000)
    if [ "$b" -le $(( s * 3 / 2 )) ]; then
        echo "  ok   churn    ->  1e5: ${s} KB · 1e6: ${b} KB ⇒ **平** ✓（节点回收链在起作用）"
    else
        echo "  FAIL churn    ->  1e5: ${s} KB · 1e6: ${b} KB ⇒ 涨了 ✗（节点没回收？）"; fail=1
    fi
    ls=$(peak map-leak 100000); lb=$(peak map-leak 1000000)
    if [ "$lb" -gt $(( ls * 2 )) ]; then
        echo "  ok   canary   ->  只 put 不 remove：${ls} KB → ${lb} KB ⇒ **判据会响** ✓"
    else
        echo "  FAIL canary   ->  没涨（${ls} → ${lb} KB）⇒ 上面那条没有牙 ✗"; fail=1
    fi
else
    echo "  FAIL churn  ->  编不过"; fail=1
fi

echo "== 反例：只有读侧 [] 而没有写侧 []= ⇒ 写侧必须给可读的诊断 =="
check_err() {
    local f=$1 want=$2 out
    if out=$("$EXTC" "$f" -o /dev/null 2>&1); then
        echo "  FAIL $(basename "$f")  ->  **编过了**（应该报错）"; fail=1; return
    fi
    echo "$out" | grep -qF -- "$want" || { echo "  FAIL $(basename "$f")  ->  消息里没有「$want」"; fail=1; return; }
    echo "  ok   $(basename "$f")  ->  $(echo "$out" | grep -m1 'error:' | cut -c1-84)"
}
check_err tests/map/errors/index_assign.extc 'defines `[]` but not `[]=`'

echo "== 增长不留历代副本：增量那版的 bytes 不高于预留那版，且 arena 里多出的存活字节 == bytes =="
# **判据（2026-11-30）**：map 的七块平坦列是 `dense::block<T>`（拥有的块），增长是把元素搬进
# 新块、旧块当场还掉 ⇒ 任何时刻 arena 里只有**一代**存储。判据因此不再比「每节点字节相等」
# （块的 size class 会把容量取整到 2 MiB 量子，两个不同 cap 的商本来就不等），而是直接量
# **arena 的存活字节**：它必须逐字节等于容器自己报的 bytes。旧存储若留了一代，这个差立刻
# 多出几十 MB；`release` 之后它必须回到 0（见 tests/map/release.extc）。
# 次要判据：增量那版的末代容量（1.5 倍增长 ⇒ ~177k 节点）比预留（2 的幂 ⇒ 262,144）小，
# 所以 bytes 只低不高。RSS 仍打出来当参考。
if build_one map-inc grow_rss && build_one map-res grow_rss_reserved; then
    oi=$(./build/map-inc 0); orv=$(./build/map-res 0)
    bi=$(echo "$oi"  | sed -n 's/.*bytes=\([0-9]*\).*/\1/p')
    ci=$(echo "$oi"  | sed -n 's/.*cap=\([0-9]*\).*/\1/p')
    li=$(echo "$oi"  | sed -n 's/.*live=\([0-9]*\).*/\1/p')
    br=$(echo "$orv" | sed -n 's/.*bytes=\([0-9]*\).*/\1/p')
    cr=$(echo "$orv" | sed -n 's/.*cap=\([0-9]*\).*/\1/p')
    lr=$(echo "$orv" | sed -n 's/.*live=\([0-9]*\).*/\1/p')
    gi=$(peak map-inc 0); gr=$(peak map-res 0)
    if [ -n "$bi" ] && [ -n "$br" ] && [ -n "$li" ] && [ -n "$lr" ] && [ "$bi" -le "$br" ] && [ "$li" = "$bi" ] && [ "$lr" = "$br" ]; then
        echo "  ok   grow bytes ->  增量 cap=$ci bytes=$bi live=$li · 预留 cap=$cr bytes=$br live=$lr ⇒ arena 里只有一代 ✓ · 峰值 RSS ${gi} / ${gr} KB（参考）"
    else
        echo "  FAIL grow bytes ->  增量 cap=$ci bytes=$bi live=$li vs 预留 cap=$cr bytes=$br live=$lr ⇒ 要么 bytes 更大、要么 arena 里存着历代副本 ✗"; fail=1
    fi
else
    echo "  FAIL grow bytes ->  编不过"; fail=1
fi

echo "== 复杂度：n 与 2n 的**指令数**比值必须仍是 O(n log n)（优化不许让某种输入退化）=="
# 作者 2026-09-26 的口径：任何优化都不许带来时间复杂度退化（"这会很惨烈"）。
# 判据用 callgrind 的**指令数**而不是墙钟 —— 指令数确定、可复现，2.09 = n log n、4 ≈ n²。
# 四种形状各跑 n=20000 与 n=40000（阈值 2.6：给常数因子留余量，二次形状必红）：
#   i 顺序插入 + 查一遍 · d 顺序插入 + 全删 · r 随机插入 + 全删 · c churn 四轮
if command -v valgrind >/dev/null 2>&1 && build_one map-cx cx_app; then
    TMPX=$(mktemp -d)
    cx_ok=1
    for mode in i d r c; do
        a=$(valgrind --tool=callgrind --callgrind-out-file="$TMPX.cg" ./build/map-cx 20000 $mode >/dev/null 2>&1; sed -n 's/^summary: *\([0-9]*\).*/\1/p' "$TMPX.cg")
        b=$(valgrind --tool=callgrind --callgrind-out-file="$TMPX.cg" ./build/map-cx 40000 $mode >/dev/null 2>&1; sed -n 's/^summary: *\([0-9]*\).*/\1/p' "$TMPX.cg")
        if [ -z "$a" ] || [ -z "$b" ] || [ "$a" = "0" ]; then
            echo "  FAIL 复杂度 $mode  ->  callgrind 没给出指令数"; cx_ok=0; continue
        fi
        # 比值放大 100 倍比较，避开 bash 没有浮点的麻烦
        r=$(( b * 100 / a ))
        if [ "$r" -le 260 ]; then
            echo "  ok   复杂度 $mode  ->  n=20000: $a 条指令 · n=40000: $b 条 ⇒ 比值 $((r / 100)).$(printf "%02d" $((r % 100)))（O(n log n) ≈ 2.1）✓"
        else
            echo "  FAIL 复杂度 $mode  ->  比值 $((r / 100)).$(printf "%02d" $((r % 100))) > 2.60 ⇒ 某种输入退化了 ✗"; cx_ok=0
        fi
    done
    rm -rf "$TMPX"
    [ "$cx_ok" = 1 ] || fail=1
else
    echo "  --  跳过：没有 valgrind"
fi

echo "== ASan =="
TMP=$(mktemp -d)
printf 'int main(void){return 0;}\n' > "$TMP/p.c"
if gcc -fwrapv -fsanitize=address -o "$TMP/p" "$TMP/p.c" >/dev/null 2>&1; then
    ok=1
    for t in sorted bounds stress churn shrink release index ends structkey; do
        "$EXTC" "tests/map/$t.extc" -o "$TMP/$t.c" >/dev/null 2>&1 \
          && gcc -fwrapv -O1 -g -fsanitize=address -o "$TMP/$t" "$TMP/$t.c" >/dev/null 2>&1 \
          && "$TMP/$t" >/dev/null 2>&1 || { echo "  FAIL $t -> ASan 报错"; fail=1; ok=0; }
    done
    [ "$ok" = 1 ] && echo "  ok   sorted · bounds · stress · churn · shrink · release · index · ends · structkey  ->  ASan 干净"
else
    echo "  skip  gcc 不支持 -fsanitize=address"
fi
rm -rf "$TMP"
echo "失败 $fail 个（0 = 全过）"
[ "$fail" = 0 ]
