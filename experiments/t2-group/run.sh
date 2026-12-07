#!/usr/bin/env bash
# Reproduce the whole T2 group-tracing experiment.
#
# Builds nothing except the generated programs: the compiler must already be built with
#   make -j8
# Every output lands in results/ and every script is deterministic (replay seed 20261206).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
cd "$root"

if [ ! -x build/extc ]; then
  echo "build/extc is missing; run make -j8 first" >&2
  exit 1
fi

echo "== HEAD: $(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
echo "== extc: $(./build/extc --version | head -1)"

echo
echo "== existing programs (T0 / T2 without a round / applicable)"
python3 "$here/tools/scenarios.py"

echo
echo "== T2 baseline, default deadline (800 us)"
python3 "$here/tools/baseline.py"

echo
echo "== T2 baseline, 50 us deadline control arm"
python3 "$here/tools/baseline.py" --deadline-us 50

echo
echo "== replay validator: the two counterexamples the fix must catch"
python3 "$here/tools/replay.py" --selftest-bug

echo
echo "== snapshot/event replay (eight shapes, certificate validator)"
python3 "$here/tools/replay.py"

echo
echo "== hidden reference slots (exhaustive, k = 0..14)"
python3 "$here/tools/hidden_slots.py"

echo
echo "== pd_bigobj under both quota clocks, three repeats per arm"
python3 "$here/tools/rerun_bigobj.py" --shape pd_bigobj --reps 3

echo
echo "== a real T2 program: hand-written group certificate over its event stream"
python3 "$here/tools/real_trace.py"

echo
echo "== reuse across real marking rounds: three phased configs (short, long, control)"
python3 "$here/tools/t2_reuse.py"

echo
echo "== A/B/C: metadata, skipping and the wall clock (three arms, five scenes, injected bug)"
python3 "$here/tools/proto.py"

echo
echo "== dedicated-slab container: correctness over eight scenes, three arms"
python3 "$here/tools/proto2.py" verify

echo
echo "== dedicated-slab container: injected counter-proofs (must turn red, then restore)"
python3 "$here/tools/proto2.py" inject strict
python3 "$here/tools/proto2.py" inject slabstart

echo
echo "== dedicated-slab container: A/B/C wall clock, seven interleaved repeats"
python3 "$here/tools/proto2.py" perf --reps 7

echo
echo "== dedicated-slab container: accounting (trace build, separate from timing)"
python3 "$here/tools/proto2.py" acc

echo
echo "== results"
ls -l "$here/results"
