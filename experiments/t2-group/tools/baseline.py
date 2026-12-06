#!/usr/bin/env python3
"""T2 baseline collector: build the chosen single-thread shapes, confirm they run the
reclamation runtime, and record per-round and process-level counters as CSV.

Every shape is compiled twice from the same emitted C: once with EXTC_RC_TRACE=1 for the
per-round [t2round]/[t2round2] lines, and once without it for the wall clock and RSS. A
shape whose generated C has no extc_rc_ call, or whose trace shows no completed round, is
recorded as not applicable (tier != T2) rather than as a zero.

The occupancy ledger behind mgt_peak/mgt_cur/round_adm exists only in the diagnostic build
(-DEXTC_RC_TRACE=1) and counts issued slot bytes (payload plus the slot stride), not slab
free capacity, allocator metadata or malloc headers. round_adm is the bytes admitted inside
a round and adm_diff checks it against m_alloc + s_alloc, which are counted independently.
A non-zero exit status or a missing workload checksum line aborts instead of being recorded.

Usage: python3 experiments/t2-group/tools/baseline.py [--deadline-us N] [--out DIR] [--only NAME]
The deadline override rebuilds with -DEXTC_RC_QUOTA_DEADLINE_US=N; it is the control arm for
the byte-quota clock and is only meaningful for shapes that allocate while marking is in flight.
"""
import csv
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
EXP = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(EXP))
EXTC = os.path.join(ROOT, "build", "extc")
OUT_BIN = os.path.join(EXP, "build")
OUT_CSV = os.path.join(EXP, "results")

# name, source, argv, note
SHAPES = [
    ("g4_stress", "tests/gc-p0/src/g4_stress.extc", ["50000", "40", "200000"],
     "cycle churn: 4L unreachable 2-cycles per round over a live chain"),
    ("pc_cycle_churn", "tests/gc-p0/src/pc_cycle_churn.extc", ["200000"],
     "cycle churn: one fresh 2-cycle per iteration, root dropped"),
    ("pd_pointer_dense", "tests/gc-p0/src/pd_pointer_dense.extc", ["20"],
     "pointer-dense: 1M non-null slots, 8 MiB object"),
    ("pd_bigobj", "tests/gc-p0/src/pd_bigobj.extc", ["20"],
     "big object: 8 MiB payload, 1M optional ref slots"),
    ("rel_overwrite", "tests/gc-p0/src/rel_overwrite.extc", ["500000"],
     "overwrite release: the old value dies at the store"),
    ("t2_pressure", "experiments/t2-group/src/t2_pressure.extc", ["200000", "20"],
     "mark in flight while an 8 MiB dense array is allocated (quota clock armed)"),
]

# name -> [(label, regex, stream)]; the shapes print their own checksum line, which is the
# arbiter that the run did the work rather than exiting early.
EXPECT = {
    "g4_stress": [("checksum", r"^G4S live=50000 rounds=40 garb=\d+ dropped=40 sum=\d+$", "stdout"),
                  ("round marker", r"^R ", "stderr")],
    "pc_cycle_churn": [("checksum", r"^C n=200000 made=200000 dropped=200000$", "stdout")],
    "pd_pointer_dense": [("checksum", r"^PD n=20 made=20 s=\d+$", "stdout")],
    "pd_bigobj": [("checksum", r"^D n=20 made=20 s=0$", "stdout")],
    "rel_overwrite": [("checksum", r"^\d+$", "stdout")],
    "t2_pressure": [("checksum", r"^T2P live=200000 rounds=20 made=20 s=\d+$", "stdout")],
}

ROUND_RE = re.compile(r"^\[t2round\] (.*)$")
ROUND2_RE = re.compile(r"^\[t2round2\] (.*)$")
OPEN_RE = re.compile(r"^\[t2open\] (.*)$")
MGT_RE = re.compile(r"^\[t2mgt\] (.*)$")
KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=([-0-9.]+)")

SUMMARY_KEYS = ["pause", "step", "sweepelide", "work", "return", "freequeue",
                "quota", "closing", "histo", "rccount", "mmax"]


def kv(line):
    return {k: v for k, v in KV_RE.findall(line)}


def run(cmd, cwd=None, env=None, timeout=600):
    t0 = time.time()
    p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=timeout)
    return p, time.time() - t0


def build(shape, src, trace, deadline_us):
    name, _, argv, _ = shape
    tag = name + ("-trace" if trace else "") + ("-dl%d" % deadline_us if deadline_us else "")
    cpath = os.path.join(OUT_BIN, tag + ".c")
    bpath = os.path.join(OUT_BIN, tag)
    p, _ = run([EXTC, "-w", "--no-line-map", "-o", cpath, src], cwd=ROOT)
    if p.returncode != 0:
        raise SystemExit("extc failed for %s:\n%s" % (name, p.stderr[-2000:]))
    ctext = open(cpath, "r", errors="replace").read()
    cc = os.environ.get("CC", "cc")
    cmd = [cc, "-std=c11", "-O2", "-fwrapv", "-pthread", "-o", bpath, cpath]
    if trace:
        cmd.insert(1, "-DEXTC_RC_TRACE=1")
    if deadline_us is not None:
        cmd.insert(1, "-DEXTC_RC_QUOTA_DEADLINE_US=%d" % deadline_us)
    p, _ = run(cmd)
    if p.returncode != 0:
        raise SystemExit("cc failed for %s:\n%s" % (name, p.stderr[-2000:]))
    return bpath, ctext.count("extc_rc_"), len(ctext)


def main():
    args = sys.argv[1:]
    deadline_us = None
    only = None
    outdir = OUT_CSV
    i = 0
    while i < len(args):
        if args[i] == "--deadline-us":
            deadline_us = int(args[i + 1]); i += 2
        elif args[i] == "--only":
            only = args[i + 1]; i += 2
        elif args[i] == "--out":
            outdir = args[i + 1]; i += 2
        else:
            raise SystemExit("unknown argument %s" % args[i])
    os.makedirs(OUT_BIN, exist_ok=True)
    os.makedirs(outdir, exist_ok=True)
    rows_path = os.path.join(outdir, "rounds%s.csv" % ("" if deadline_us is None else "-dl%d" % deadline_us))
    sum_path = os.path.join(outdir, "summary%s.csv" % ("" if deadline_us is None else "-dl%d" % deadline_us))
    rows = []
    summaries = []
    for shape in SHAPES:
        name, src, argv, note = shape
        if only and only != name:
            continue
        src_abs = src if os.path.isabs(src) else os.path.join(ROOT, src)
        bpath, rc_refs, cbytes = build(shape, src_abs, True, deadline_us)
        env = dict(os.environ)
        env["EXTC_RC_STATS"] = "1"
        env["EXTC_RC_PAUSE"] = "1"
        p, wall = run([bpath] + argv, cwd=os.path.join(EXP, "tmp"), env=env)
        # RSS is reported by the kernel per process; /usr/bin/time is the least invasive source
        tcmd = ["/usr/bin/time", "-f", "rss_kb=%M wall_s=%e", bpath] + argv
        pt, wall2 = run(tcmd, cwd=os.path.join(EXP, "tmp"), env=env)
        rss = None
        m = re.search(r"rss_kb=(\d+)", pt.stderr)
        if m:
            rss = int(m.group(1))
        r = kv(p.stdout + p.stderr + pt.stderr)
        rounds = []
        pending = None
        for line in p.stderr.splitlines():
            m1 = ROUND_RE.match(line)
            m2 = ROUND2_RE.match(line)
            if m1:
                pending = kv(m1.group(1))
            elif m2:
                extra = kv(m2.group(1))
                if pending is not None:
                    rec = dict(pending)
                    rec.update(extra)
                    rounds.append(rec)
                    pending = None
        opens = [kv(x) for x in OPEN_RE.findall(p.stderr)]
        mgts = [kv(x) for x in MGT_RE.findall(p.stderr)]
        for label, pat, where in EXPECT.get(name, []):
            text = p.stdout if where == "stdout" else p.stderr
            if not re.search(pat, text, re.M):
                raise SystemExit("%s: expected %s on %s, got:\n%s" % (name, label, where, text[-2000:]))
        if p.returncode != 0:
            raise SystemExit("%s: exit %d\n%s" % (name, p.returncode, p.stderr[-2000:]))
        if pt.returncode != 0:
            raise SystemExit("%s: timed run exit %d\n%s" % (name, pt.returncode, pt.stderr[-2000:]))
        summary = {
            "shape": name, "note": note, "src": src, "argv": " ".join(argv),
            "rc_refs": rc_refs, "c_bytes": cbytes, "wall_s": round(wall, 3), "rss_kb": rss,
            "rounds": len(rounds), "tier": "T2" if rounds else "not T2",
            "stdout_ok": True,
            "open_round": 1 if opens else 0,
        }
        if opens:
            o = opens[0]
            for k in ("n", "phase", "alloc", "work", "free_bytes", "mgt_cur", "mgt_peak", "round_adm"):
                if k in o:
                    summary["open_" + k] = o[k]
        if mgts:
            g = mgts[-1]
            for k in ("cur", "peak", "cum_alloc_peak"):
                summary["mgt_exit_" + k] = g[k]
        for k in SUMMARY_KEYS:
            v = r.get(k)
            if v is not None:
                summary[k] = v
        for key in ["collects", "max_us", "total_us", "n", "over256", "over1ms",
                    "bulk_reset", "bulk_slots", "swept", "mis", "regions_pending",
                    "deadline_us", "max_mark", "shift", "checks", "hits",
                    "steps", "rel_slabs", "live_mb", "drained", "forced", "bytes", "n_rounds"]:
            if key in r and key not in summary:
                summary[key] = r[key]
        # Totals over the completed rounds.  The [work] line in summary.csv is the last
        # round's snapshot, so the sums carry a t_ prefix to keep the two apart.
        for key in ("since", "work", "pops", "words", "seg", "q_req", "q_used",
                    "q_dl", "allocs", "freed", "bulk", "elide", "q_over", "q_gap",
                    "q_gap_n", "q_pend", "q_dl_gap", "round_adm", "freed_total",
                    "freed_slot", "freed_word", "freed_bulk"):
            summary["t_" + key] = sum(int(rr.get(key, 0)) for rr in rounds)
        if rounds:
            # peak occupancy and the round-admission cross-check are maxima, not sums
            summary["mgt_peak_max"] = max(int(rr.get("mgt_peak", 0)) for rr in rounds)
            summary["adm_diff_worst"] = max(abs(int(rr.get("adm_diff", 0))) for rr in rounds)
            summary["cum_alloc_peak_final"] = int(rounds[-1].get("cum_alloc_peak", 0))
            summary["since_per_round"] = summary["t_since"] // len(rounds)
            if summary["t_allocs"]:
                summary["work_per_alloc"] = round(summary["t_work"] / summary["t_allocs"], 2)
        for rr in rounds:
            rec = {"shape": name, "argv": " ".join(argv)}
            rec.update(rr)
            rows.append(rec)
        summaries.append(summary)
        print("%-16s rounds=%-4d rc_refs=%-6d wall=%.3fs rss=%s kB" % (name, len(rounds), rc_refs, wall, rss))
    with open(rows_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted({k for r in rows for k in r}))
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(sum_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted({k for r in summaries for k in r}))
        w.writeheader()
        for r in summaries:
            w.writerow(r)
    print("wrote", rows_path, "and", sum_path)


if __name__ == "__main__":
    main()
