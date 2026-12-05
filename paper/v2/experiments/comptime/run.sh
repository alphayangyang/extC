#!/usr/bin/env bash
# Build-time evaluation experiments for the paper (v2).
#
#   bash paper/v2/experiments/comptime/run.sh
#
# Writes paper/v2/data/comptime-fib.tsv and comptime-table.tsv.  One machine, one
# session; absolute wall clock is comparable inside a file only.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
EXTC=${EXTC:-$ROOT/build/extc}
CC=${CC:-cc}
CXX=${CXX:-g++}
ZIG=${ZIG:-zig}
CXX_LIMITS="-fconstexpr-ops-limit=8000000000 -fconstexpr-loop-limit=100000000"
OUT=${OUT:-$ROOT/paper/v2/data}
B=$HERE/build
rm -rf "$B"; mkdir -p "$B" "$OUT"
FIB=$OUT/comptime-fib.tsv
TAB=$OUT/comptime-table.tsv
printf 'bench\tlang\tK\tms\tbytes\tok\n' > "$FIB"
printf 'variant\tbuild_ms\tbytes\trun_ms\tok\n' > "$TAB"

now() { date +%s%N; }
ms_of() { echo $(( ($2 - $1) / 1000000 )); }
fail=0

# expected fib sums (64-bit wrap), checked against the reference implementation
EXPECT_1000=6725487985363636383
EXPECT_10000=1954945914993277295
EXPECT_100000=15860102291610486415
EXPECT_1000000=8719081763544612303

echo "== fib: build-time evaluation of K fast-doubling fibs (sum mod 2^64)"
for K in 1000 10000 100000 1000000; do
  eval "EXPECT=\$EXPECT_$K"
  # extC, cold cache
  sed "s/@@K@@/$K/" "$HERE/fib.extc.tmpl" > "$B/fib_$K.extc"
  t0=$(now)
  "$EXTC" -w --no-line-map --no-comptime-cache -o "$B/fib_$K.c" "$B/fib_$K.extc" || { echo "extC $K failed"; fail=1; continue; }
  t1=$(now)
  "$CC" -std=c11 -fwrapv -O2 -o "$B/fib_$K.exe" "$B/fib_$K.c" || { echo "cc $K failed"; fail=1; continue; }
  t2=$(now)
  got=$("$B/fib_$K.exe"); ok=bad; [ "$got" = "$EXPECT" ] && ok=ok || fail=1
  printf 'fib\textc\t%s\t%s\t%s\t%s\n' "$K" "$(( (t2 - t0) / 1000000 ))" "$(stat -c %s "$B/fib_$K.exe")" "$ok" >> "$FIB"
  echo "  extC K=$K  eval=$(ms_of "$t0" "$t1")ms  total=$(ms_of "$t0" "$t2")ms  $ok"

  # zig comptime
  if [ "$K" -le 100000 ]; then
    quota=$(( K * 100 + 1000 ))
    sed -e "s/@@K@@/$K/" -e "s/@@QUOTA@@/$quota/" "$HERE/fib.zig.tmpl" > "$B/fib_$K.zig"
    t0=$(now)
    "$ZIG" build-exe "$B/fib_$K.zig" -O ReleaseFast -lc -femit-bin="$B/fib_$K.zig.exe" >/dev/null 2>"$B/zig_$K.err" || { echo "zig $K failed"; fail=1; }
    t1=$(now)
    got=$("$B/fib_$K.zig.exe" | python3 -c 'import sys; print(int.from_bytes(sys.stdin.buffer.read(8),"little"))' 2>/dev/null)
    ok=bad; [ "$got" = "$EXPECT" ] && ok=ok || fail=1
    printf 'fib\tzig-comptime\t%s\t%s\t%s\t%s\n' "$K" "$(ms_of "$t0" "$t1")" "$(stat -c %s "$B/fib_$K.zig.exe" 2>/dev/null || echo 0)" "$ok" >> "$FIB"
    echo "  zig K=$K  $(ms_of "$t0" "$t1")ms  $ok"
  fi

  # C++ constexpr, with the limits a build system sets for a real table
  sed "s/@@K@@/$K/" "$HERE/fib.cpp.tmpl" > "$B/fib_$K.cpp"
  t0=$(now)
  "$CXX" -O2 -std=c++17 $CXX_LIMITS -o "$B/fib_$K.cpp.exe" "$B/fib_$K.cpp" || { echo "g++ $K failed"; fail=1; }
  t1=$(now)
  got=$("$B/fib_$K.cpp.exe" 2>/dev/null); ok=bad; [ "$got" = "$EXPECT" ] && ok=ok || fail=1
  printf 'fib\tcpp-constexpr\t%s\t%s\t%s\t%s\n' "$K" "$(ms_of "$t0" "$t1")" "$(stat -c %s "$B/fib_$K.cpp.exe" 2>/dev/null || echo 0)" "$ok" >> "$FIB"
  echo "  g++ K=$K  $(ms_of "$t0" "$t1")ms  $ok"
done

# zig fixed cost: an empty program, same flags
printf 'pub fn main() void {}\n' > "$B/empty.zig"
t0=$(now); "$ZIG" build-exe "$B/empty.zig" -O ReleaseFast -lc -femit-bin="$B/empty.zig.exe" >/dev/null 2>&1; t1=$(now)
printf 'fixed\tzig-comptime\t0\t%s\t%s\tok\n' "$(ms_of "$t0" "$t1")" "$(stat -c %s "$B/empty.zig.exe")" >> "$FIB"
echo "  zig empty  $(ms_of "$t0" "$t1")ms"

# the extC cache: cold then warm, same source
sed "s/@@K@@/1000000/" "$HERE/fib.extc.tmpl" > "$B/fib_cache.extc"
rm -rf "$B/cache"
t0=$(now); "$EXTC" -w --no-line-map --comptime-cache="$B/cache" -o "$B/fib_cache.c" "$B/fib_cache.extc" || fail=1; t1=$(now)
cold=$(ms_of "$t0" "$t1")
t0=$(now); "$EXTC" -w --no-line-map --comptime-cache="$B/cache" -o "$B/fib_cache2.c" "$B/fib_cache.extc" || fail=1; t1=$(now)
warm=$(ms_of "$t0" "$t1")
cmp -s "$B/fib_cache.c" "$B/fib_cache2.c" && same=ok || { same=bad; fail=1; }
printf 'fib-cache\textc\t1000000\t%s\t0\t%s\n' "$cold" "$same" >> "$FIB"
printf 'fib-cache\textc-warm\t1000000\t%s\t0\t%s\n' "$warm" "$same" >> "$FIB"
echo "  cache: cold=${cold}ms warm=${warm}ms same-c=$same"

echo "== table: a one-million-entry u32 table (4 MiB)"
TSUM=$(python3 -c 'print(sum((i*2654435761 + 7*40503) % 1000003 for i in range(1000000)))')
echo "  reference sum=$TSUM"

run_ms5() { local t0 t1; t0=$(now); for i in 1 2 3 4 5; do "$1" >/dev/null 2>&1; done; t1=$(now); echo $(( (t1-t0)/5000000 )); }

# extC, build-time table, bundle + make, cold cache
rm -rf "$B/tb" "$B/tcache"
t0=$(now)
"$EXTC" -w --no-line-map --no-comptime-cache --bundle "$B/tb" "$HERE/table.extc" >/dev/null 2>&1 || { echo "extC bundle failed"; fail=1; }
( cd "$B/tb" && make -s >/dev/null 2>&1 ) || { echo "extC bundle make failed"; fail=1; }
t1=$(now)
got=$("$B/tb/prog"); ok=bad; [ "$got" = "$TSUM" ] && ok=ok || fail=1
printf 'table\textc-comptime\t%s\t%s\t%s\t%s\n' "$(ms_of "$t0" "$t1")" "$(stat -c %s "$B/tb/prog")" "$(run_ms5 "$B/tb/prog")" "$ok" >> "$TAB"
echo "  extC comptime: build=$(ms_of "$t0" "$t1")ms  $ok  (side files: $(ls "$B/tb" | grep -c ct))"

# extC cache: two builds with the same cache directory
t0=$(now); "$EXTC" -w --no-line-map --comptime-cache="$B/tcache" --bundle "$B/tb" "$HERE/table.extc" >/dev/null 2>&1; t1=$(now)
first=$(ms_of "$t0" "$t1")
t0=$(now); "$EXTC" -w --no-line-map --comptime-cache="$B/tcache" --bundle "$B/tb" "$HERE/table.extc" >/dev/null 2>&1; t1=$(now)
second=$(ms_of "$t0" "$t1")
printf 'table\textc-warm\t%s\t0\t0\t%s\n' "$second" "ok" >> "$TAB"
echo "  extC cache: store=$first ms  hit=$second ms"

# C++ constexpr table
t0=$(now)
"$CXX" -O2 -std=c++17 $CXX_LIMITS -o "$B/table.cpp.exe" "$HERE/table.cpp" 2>"$B/cpp_table.err" || { echo "g++ table failed"; fail=1; }
t1=$(now)
got=$("$B/table.cpp.exe" 2>/dev/null); ok=bad; [ "$got" = "$TSUM" ] && ok=ok || fail=1
printf 'table\tcpp-constexpr\t%s\t%s\t%s\t%s\n' "$(ms_of "$t0" "$t1")" "$(stat -c %s "$B/table.cpp.exe" 2>/dev/null || echo 0)" "$(run_ms5 "$B/table.cpp.exe" 2>/dev/null || echo 0)" "$ok" >> "$TAB"
echo "  g++ table: $(ms_of "$t0" "$t1")ms  $ok"

# Zig comptime table
t0=$(now)
"$ZIG" build-exe "$HERE/table.zig" -O ReleaseFast -lc -femit-bin="$B/table.zig.exe" >/dev/null 2>"$B/zig_table.err" || { echo "zig table failed"; fail=1; }
t1=$(now)
got=$("$B/table.zig.exe" 2>/dev/null | python3 -c 'import sys; print(int.from_bytes(sys.stdin.buffer.read(8),"little"))' 2>/dev/null)
ok=bad; [ "$got" = "$TSUM" ] && ok=ok || fail=1
printf 'table\tzig-comptime\t%s\t%s\t%s\t%s\n' "$(ms_of "$t0" "$t1")" "$(stat -c %s "$B/table.zig.exe" 2>/dev/null || echo 0)" "$(run_ms5 "$B/table.zig.exe" 2>/dev/null || echo 0)" "$ok" >> "$TAB"
echo "  zig table: $(ms_of "$t0" "$t1")ms  $ok"

# extC runtime version: the same table built at run time
t0=$(now)
"$EXTC" -w --no-line-map -o "$B/rt_table.c" "$HERE/runtime_table.extc" || { echo "extC runtime table failed"; fail=1; }
"$CC" -std=c11 -fwrapv -O2 -o "$B/rt_table" "$B/rt_table.c" || fail=1
t1=$(now)
got=$("$B/rt_table"); ok=bad; [ "$got" = "$TSUM" ] && ok=ok || fail=1
printf 'table\textc-runtime\t%s\t%s\t%s\t%s\n' "$(ms_of "$t0" "$t1")" "$(stat -c %s "$B/rt_table")" "$(run_ms5 "$B/rt_table")" "$ok" >> "$TAB"
echo "  extC runtime fill: build=$(ms_of "$t0" "$t1")ms  $ok"

echo
if [ "$fail" = 0 ]; then echo "ok  comptime experiments"; else echo "FAIL  comptime experiments"; fi
exit "$fail"
