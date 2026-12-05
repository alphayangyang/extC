#!/usr/bin/env python3
"""Run the built concurrency binaries interleaved and write concurrency.tsv.

Usage: measure.py <build-dir> <out.tsv>

Each (benchmark, language) pair runs REPS times in a round-robin order, so a
transient slowdown lands on all implementations.  The minimum is reported, which
is the standard choice for a stable lower bound.  Cross-language invariants
(got, sum, check) are compared; a mismatch fails the run.
"""
import os
import re
import subprocess
import sys

REPS = 5
REPS_SPEEDUP = 3
PIN_ONE = ["taskset", "-c", "2"]
PIN_FOUR = ["taskset", "-c", "2-5"]
LANGS = ["extc", "c", "go", "rust"]
SPAWN_ROUNDS = 2000
CHAN_TOTAL = 1000000


def run(cmd, timeout=900):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    if p.returncode != 0:
        raise RuntimeError("%s exited %d: %s" % (" ".join(cmd), p.returncode, p.stderr[-400:]))
    return p.stdout


def num(pat, out, cast=float):
    m = re.search(pat, out)
    if not m:
        raise RuntimeError("no %r in %r" % (pat, out))
    return cast(m.group(1))


def parse_spawn(out):
    if "spawn_us=" in out:
        return num("spawn_us=([0-9.]+)", out)
    return num("total_ns=(\\d+)", out, int) / SPAWN_ROUNDS / 1000.0


def parse_chan(out):
    total_ns = num("total_ns=(\\d+)", out, int)
    return {"ms": total_ns / 1e6, "sum": num("sum=(-?\\d+)", out, int),
            "got": num("got=(\\d+)", out, int)}


def parse_pingpong(out):
    return num("rtt_ns=([0-9.]+)", out)


def parse_speedup(out):
    d = {"ms": {}, "check": {}}
    d["serial"] = num("serial_check=(-?\\d+)", out, int)
    for t, ms, ck in re.findall("tasks=(\\d+) ms=(\\d+) check=(-?\\d+)", out):
        d["ms"][int(t)] = int(ms)
        d["check"][int(t)] = int(ck)
    return d


PARSERS = {"spawn": parse_spawn, "chan": parse_chan,
           "pingpong": parse_pingpong, "speedup": parse_speedup}


def main():
    build, out_path = sys.argv[1], sys.argv[2]
    results = {}
    order = []
    for bench in ["spawn", "chan", "pingpong", "speedup"]:
        for lang in LANGS:
            path = os.path.join(build, "%s.%s.exe" % (bench, lang))
            if not os.path.exists(path):
                raise SystemExit("missing %s" % path)
            order.append((bench, lang, path))
    reps = {b: (REPS_SPEEDUP if b == "speedup" else REPS) for b in ["spawn", "chan", "pingpong", "speedup"]}
    for rep in range(max(reps.values())):
        for bench, lang, path in order:
            if rep >= reps[bench]:
                continue
            pin = PIN_FOUR if bench == "speedup" else PIN_ONE
            results.setdefault((bench, lang), []).append(PARSERS[bench](run(pin + [path])))

    rows = []
    ok = True

    def add(bench, lang, metric, value, unit):
        rows.append((bench, lang, metric, value, unit))

    for bench in ["spawn", "pingpong"]:
        unit = "us" if bench == "spawn" else "ns"
        for lang in LANGS:
            add(bench, lang, unit, "%.3f" % min(results[(bench, lang)]), unit)

    chans = {lang: results[("chan", lang)] for lang in LANGS}
    got = {lang: min(v["got"] for v in vs) for lang, vs in chans.items()}
    sums = {lang: min(v["sum"] for v in vs) for lang, vs in chans.items()}
    if len(set(got.values())) != 1 or got[LANGS[0]] != CHAN_TOTAL:
        print("FAIL chan got mismatch: %r" % got)
        ok = False
    if len(set(sums.values())) != 1:
        print("FAIL chan sum mismatch: %r" % sums)
        ok = False
    for lang in LANGS:
        ms = min(v["ms"] for v in chans[lang])
        add("chan", lang, "ms", "%.2f" % ms, "ms")
        add("chan", lang, "mops", "%.2f" % (CHAN_TOTAL / ms / 1000.0), "Mmsg/s")

    sp = {lang: results[("speedup", lang)] for lang in LANGS}
    serial = {lang: vs[0]["serial"] for lang, vs in sp.items()}
    if len(set(serial.values())) != 1:
        print("FAIL speedup serial_check mismatch: %r" % serial)
        ok = False
    for t in sorted(sp[LANGS[0]][0]["ms"]):
        checks = {lang: sp[lang][0]["check"].get(t) for lang in LANGS}
        if len(set(checks.values())) != 1:
            print("FAIL speedup tasks=%d check mismatch: %r" % (t, checks))
            ok = False
        for lang in LANGS:
            ms = min(v["ms"].get(t, 10**18) for v in sp[lang])
            add("speedup%d" % t, lang, "ms", "%d" % ms, "ms")

    lines = ["bench\tlang\tmetric\tvalue\tunit"]
    lines += ["%s\t%s\t%s\t%s\t%s" % r for r in rows]
    with open(out_path, "w") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote %s (%d rows), invariants %s" % (out_path, len(rows), "ok" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
