#!/usr/bin/env python3
"""Hidden-reference-slot validation for the group-retention policy (small k, exhaustive).

Model (only for this small experiment): the unit of counting is one slot read. A core of
L0 bytes is covered by k reference slots, and each slot controls s bytes of payload, so
L0 = k * s. One checkpoint may keep delta = (alpha - 1) * L0 + B bytes of garbage alive.
The policy keeps m = min(k, floor(delta / s)) payload slots cached without reading them and
reads the other k - m slots at the checkpoint to learn which of their payloads are live.

For every state of the k slots (each slot's payload live or dead) the script checks
  (1) every live payload is retained (nothing live is missed),
  (2) retained garbage bytes <= delta,
  (3) observations = k - m, and the worst-case observation formula
      obs(k) = k - min(k, floor(((alpha - 1) * k * s + B) / s)) matches the enumeration,
  (4) the garbage bound holds at its tightest state (all cached slots dead).

The numbers are slot reads in a model, not a runtime speedup. Results go to results/hidden_slots.csv.
"""
import csv
import itertools
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXP = os.path.dirname(HERE)
RESULTS = os.path.join(EXP, "results")

CONFIGS = [
    {"alpha": 1.10, "B": 0, "s": 64},
    {"alpha": 1.25, "B": 0, "s": 64},
    {"alpha": 1.10, "B": 1024, "s": 64},
    {"alpha": 1.50, "B": 0, "s": 32},
]


def run_config(cfg, ks, writer):
    alpha, B, s = cfg["alpha"], cfg["B"], cfg["s"]
    rows = []
    for k in ks:
        L0 = k * s
        delta = (alpha - 1.0) * L0 + B
        m = min(k, int(delta // s))
        obs = k - m
        formula = k - min(k, int(((alpha - 1.0) * k * s + B) // s))
        worst_obs = 0
        worst_garbage = 0
        live_ok = True
        for state in itertools.product([0, 1], repeat=k):   # 1 = live payload
            live = {i for i, v in enumerate(state) if v}
            cached = set(range(m))
            retained = cached | live
            if not live <= retained:
                live_ok = False
            garbage = s * len(cached - live)
            worst_garbage = max(worst_garbage, garbage)
            worst_obs = max(worst_obs, k - m)
        ok = (worst_obs == formula) and (worst_garbage <= delta + 1e-9) and live_ok
        row = {"alpha": alpha, "B": B, "s": s, "k": k, "L0": L0, "delta": round(delta, 3),
               "m": m, "obs": obs, "formula": formula, "worst_obs": worst_obs,
               "worst_garbage": worst_garbage, "garbage_le_delta": 1 if worst_garbage <= delta + 1e-9 else 0,
               "live_kept": 1 if live_ok else 0, "ok": 1 if ok else 0}
        rows.append(row)
        writer.writerow(row)
    return rows


def main():
    out = os.path.join(RESULTS, "hidden_slots.csv")
    ks = range(0, 15)
    allrows = []
    for cfg in CONFIGS:
        run_config(cfg, ks, _Sink(allrows))
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted({k for r in allrows for k in r}))
        w.writeheader()
        for r in allrows:
            w.writerow(r)
    bad = [r for r in allrows if not r["ok"]]
    print("rows=%d configs=%d ks=0..14 bad=%d" % (len(allrows), len(CONFIGS), len(bad)))
    for cfg in CONFIGS:
        rs = [r for r in allrows if r["alpha"] == cfg["alpha"] and r["B"] == cfg["B"] and r["s"] == cfg["s"]]
        print("alpha=%.2f B=%-4d s=%-2d k=0..14: delta(range %s..%s) m(range %s..%s) obs(range %s..%s) garbage<=delta %s" % (
            cfg["alpha"], cfg["B"], cfg["s"],
            rs[0]["delta"], rs[-1]["delta"], min(r["m"] for r in rs), max(r["m"] for r in rs),
            min(r["worst_obs"] for r in rs), max(r["worst_obs"] for r in rs),
            all(r["garbage_le_delta"] for r in rs)))
    return 1 if bad else 0


class _Sink:
    def __init__(self, rows):
        self.rows = rows

    def writerow(self, row):
        self.rows.append(row)


if __name__ == "__main__":
    sys.exit(main())
