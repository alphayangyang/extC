#!/usr/bin/env bash
# Concurrency experiments for the paper (v2): task start/join cost, channel
# throughput, unbuffered round-trip latency, and shard speedup, against
# pthreads, Go and Rust.
#
#   bash paper/v2/experiments/concurrency/run.sh
#
# Writes paper/v2/data/concurrency.tsv.  One machine, one session: absolute
# times are comparable inside the file only.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
EXTC=${EXTC:-$ROOT/build/extc}
CC=${CC:-cc}
GO=${GO:-go}
RUSTC=${RUSTC:-rustc}
OUT=${OUT:-$ROOT/paper/v2/data}
B=$HERE/build
rm -rf "$B"; mkdir -p "$B" "$OUT"
fail=0

extc_build() {
  local src=$1 name=$2
  "$EXTC" -w --no-line-map -o "$B/$name.c" "$src" || { echo "extc compile $name failed"; return 1; }
  "$CC" -std=c11 -fwrapv -O2 -pthread -o "$B/$name.extc.exe" "$B/$name.c" || { echo "cc $name failed"; return 1; }
}

# extC: spawn/chan reuse the repository's own concurrency benchmarks, pingpong
# and speedup are written for this experiment.
extc_build "$ROOT/bench/threads/spawn.extc" spawn || fail=1
extc_build "$ROOT/bench/threads/chan.extc" chan || fail=1
extc_build "$HERE/src/pingpong.extc" pingpong || fail=1
extc_build "$HERE/src/speedup.extc" speedup || fail=1

for f in spawn chan pingpong speedup; do
  "$CC" -O2 -std=c11 -pthread -o "$B/$f.c.exe" "$HERE/c/$f.c" || { echo "c $f failed"; fail=1; }
done
for f in spawn chan pingpong speedup; do
  ( cd "$HERE/go" && "$GO" build -o "$B/$f.go.exe" "$f.go" ) || { echo "go $f failed"; fail=1; }
done
for f in spawn chan pingpong speedup; do
  "$RUSTC" -O -o "$B/$f.rust.exe" "$HERE/rust/$f.rs" || { echo "rust $f failed"; fail=1; }
done

if [ "$fail" != 0 ]; then echo "FAIL  building concurrency experiments"; exit 1; fi
python3 "$HERE/measure.py" "$B" "$OUT/concurrency.tsv" || fail=1
exit "$fail"
