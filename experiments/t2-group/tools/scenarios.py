#!/usr/bin/env python3
"""Probe existing programs outside the gc-p0 suite for a completed T2 round.

A program is applicable only if its generated C contains the reclamation runtime and a run
under EXTC_RC_PAUSE=1 reports at least one collection. Everything else is recorded as not
applicable, with the reason (no runtime emitted, or runtime emitted but no round completed).
The gc-p0 shapes are the positive controls; a real application that emits no runtime is the
expected outcome of the tier decision, not a failure.

Usage: python3 experiments/t2-group/tools/scenarios.py
Writes results/scenarios.csv.
"""
import csv
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXP = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(EXP))
EXTC = os.path.join(ROOT, "build", "extc")
RESULTS = os.path.join(EXP, "results")
TMP = os.path.join(EXP, "tmp")
PAUSE_RE = re.compile(r"^\[pause\] collects=(\d+)")

CANDIDATES = [
    ("bench/app/log.extc", "app benchmark: structured log line builder"),
    ("bench/app/route.extc", "app benchmark: request router"),
    ("bench/app/session.extc", "app benchmark: session store"),
    ("bench/containers/m2_churn.extc", "container benchmark: map churn"),
    ("bench/containers/h3_churn.extc", "container benchmark: hash churn"),
    ("examples/fenwick.extc", "example: Fenwick tree over a heap array"),
    ("examples/gomoku-board.extc", "example: gomoku board evaluation"),
    ("examples/newSlice.extc", "example: heap slice growth"),
    ("tests/reclaim-acyclic/acyclic_heapref.extc", "test: acyclic heap references"),
    ("tests/lambda/rc_closures.extc", "test: closures over counted environments"),
    ("tests/gc-p0/src/leak_copy_rc_churn.extc", "test: counted churn (positive control)"),
]


def run(cmd, env=None, timeout=120):
    return subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, text=True, timeout=timeout)


def main():
    os.makedirs(RESULTS, exist_ok=True)
    os.makedirs(TMP, exist_ok=True)
    rows = []
    for src, note in CANDIDATES:
        name = os.path.basename(src)[:-5]
        cpath = os.path.join(TMP, name + ".c")
        p = run([EXTC, "-w", "--no-line-map", "-o", cpath, src])
        if p.returncode != 0:
            rows.append({"program": src, "note": note, "rc_refs": -1, "collects": -1,
                         "verdict": "compile failed", "detail": p.stderr.strip()[:160]})
            continue
        text = open(cpath).read()
        rc_refs = text.count("extc_rc_")
        sweep = any(sym in text for sym in ("extc_rc_sweepBegin", "extc_rc_shouldSweep", "extc_rc_markAdvance"))
        env = dict(os.environ, EXTC_RC_STATS="1", EXTC_RC_PAUSE="1")
        r = run([EXTC, "--run", src], env=env)
        collects = None
        for line in r.stderr.splitlines():
            m = PAUSE_RE.match(line)
            if m:
                collects = int(m.group(1))
        if rc_refs == 0:
            verdict, detail = "not applicable", "T0: no reclamation runtime in the emitted C"
        elif collects == 0 and sweep:
            verdict, detail = "not applicable", "T2 runtime emitted, no round completed (no pressure)"
        elif collects == 0:
            verdict, detail = "not applicable", "T1: counting only, no round exists"
        elif collects is None:
            verdict, detail = "not applicable", "runtime emitted, no pause report"
        else:
            verdict, detail = "applicable", "T2 with completed rounds"
        rows.append({"program": src, "note": note, "rc_refs": rc_refs,
                     "collects": -1 if collects is None else collects,
                     "verdict": verdict, "detail": detail})
        print("%-46s rc_refs=%-5d collects=%-4s %s" % (src, rc_refs, collects, verdict))
    out = os.path.join(RESULTS, "scenarios.csv")
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["program", "note", "rc_refs", "collects", "verdict", "detail"])
        w.writeheader()
        w.writerows(rows)
    print("wrote " + out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
