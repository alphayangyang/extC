#!/usr/bin/env python3
"""Repeat the pd_bigobj run under both quota clocks, three times per arm.

Two binaries are built from the same emitted C: the diagnostic one defines
EXTC_RC_TRACE=1 and supplies the work counters, the plain one does not and supplies the wall
clock and peak RSS. The two are reported side by side so a counter can never be mistaken for
a timing; the median over the repeats is printed as well as every raw value.

Usage: python3 experiments/t2-group/tools/rerun_bigobj.py [--shape NAME] [--reps N] [--out DIR]
"""
import csv
import os
import statistics
import sys

import baseline as B

REPS = 3
OUT = os.path.join(B.EXP, "results")


def parse(text):
    """Return (rounds, open, mgt) from a run's stderr."""
    rounds, pending = [], None
    for line in text.splitlines():
        m1 = B.ROUND_RE.match(line)
        m2 = B.ROUND2_RE.match(line)
        if m1:
            pending = B.kv(m1.group(1))
        elif m2 and pending is not None:
            rec = dict(pending)
            rec.update(B.kv(m2.group(1)))
            rounds.append(rec)
            pending = None
    opens = [B.kv(x) for x in B.OPEN_RE.findall(text)]
    mgts = [B.kv(x) for x in B.MGT_RE.findall(text)]
    return rounds, opens, mgts


def measure(shape, deadline_us, rep):
    """Run one arm once; return a row dict with both the counters and the timing."""
    name, src, argv, _ = shape
    src_abs = src if os.path.isabs(src) else os.path.join(B.ROOT, src)
    trace_bin, _, _ = B.build(shape, src_abs, True, deadline_us)
    plain_bin, _, _ = B.build(shape, src_abs, False, deadline_us)
    env = dict(os.environ)
    env["EXTC_RC_STATS"] = "1"
    env["EXTC_RC_PAUSE"] = "1"
    p, _ = B.run([trace_bin] + argv, cwd=os.path.join(B.EXP, "tmp"), env=env)
    if p.returncode != 0:
        raise SystemExit("trace arm exit %d\n%s" % (p.returncode, p.stderr[-2000:]))
    pt, wall = B.run([plain_bin] + argv, cwd=os.path.join(B.EXP, "tmp"), env=env)
    if pt.returncode != 0:
        raise SystemExit("plain arm exit %d\n%s" % (pt.returncode, pt.stderr[-2000:]))
    rounds, opens, _ = parse(p.stderr)
    sums = {}
    for key in ("work", "allocs", "round_adm", "q_req", "q_used", "q_over", "q_gap",
                "q_gap_n", "q_pend", "q_dl_gap", "freed_total", "freed_word",
                "freed_slot", "freed_bulk", "since"):
        sums[key] = sum(int(r.get(key, 0)) for r in rounds)
    row = {
        "shape": name, "deadline_us": "default" if deadline_us is None else deadline_us,
        "rep": rep, "kind": "trace", "rounds": len(rounds),
        "open_round": 1 if opens else 0, "rc_refs": p.stdout.count("extc_rc_"),
        "mgt_peak_max": max([int(r.get("mgt_peak", 0)) for r in rounds] or [0]),
        "adm_diff_worst": max([abs(int(r.get("adm_diff", 0))) for r in rounds] or [0]),
        "q_debt_worst": max([int(r.get("q_debt_worst", 0)) for r in rounds] or [0]),
    }
    for k, v in sums.items():
        row["t_" + k] = v
    if row["t_allocs"]:
        row["work_per_alloc"] = round(row["t_work"] / row["t_allocs"], 3)
    if row["t_round_adm"]:
        row["work_per_adm_mb"] = round(row["t_work"] / (row["t_round_adm"] / 1048576.0), 1)
    # the plain arm: the same program, one build without the counters
    row["wall_s"] = round(wall, 4)
    row["rss_kb"] = None
    row["stdout_sha"] = __import__("hashlib").sha256(pt.stdout.encode()).hexdigest()[:16]
    tcmd = ["/usr/bin/time", "-f", "rss_kb=%M wall_s=%e", plain_bin] + argv
    pt2, _ = B.run(tcmd, cwd=os.path.join(B.EXP, "tmp"), env=env)
    m = B.re.search(r"rss_kb=(\d+)", pt2.stderr)
    if m:
        row["rss_kb"] = int(m.group(1))
    return row


def main():
    args = sys.argv[1:]
    only, reps, outdir = None, REPS, OUT
    i = 0
    while i < len(args):
        if args[i] == "--shape":
            only = args[i + 1]; i += 2
        elif args[i] == "--reps":
            reps = int(args[i + 1]); i += 2
        elif args[i] == "--out":
            outdir = args[i + 1]; i += 2
        else:
            raise SystemExit("unknown argument %s" % args[i])
    os.makedirs(outdir, exist_ok=True)
    shapes = [s for s in B.SHAPES if only is None or s[0] == only]
    rows = []
    for shape in shapes:
        for deadline_us in (None, 50):
            for rep in range(1, reps + 1):
                row = measure(shape, deadline_us, rep)
                rows.append(row)
                print("%-12s deadline=%-7s rep=%d rounds=%-3d work=%-10d q_gap=%-8d q_dl=%-3d wall=%.4fs rss=%s kB"
                      % (row["shape"], row["deadline_us"], rep, row["rounds"], row["t_work"],
                         row["t_q_gap"], row["t_q_dl_gap"], row["wall_s"], row["rss_kb"]))
    path = os.path.join(outdir, "rerun_%s.csv" % (only or "all"))
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted({k for r in rows for k in r}))
        w.writeheader()
        for r in rows:
            w.writerow(r)
    # medians, per arm; the wall clock comes from the plain build only
    print()
    print("%-12s %-8s %-6s %-10s %-10s %-8s %-8s" % ("shape", "deadline", "reps", "rounds", "wall_s", "rss_kb", "q_gap"))
    for shape in shapes:
        for deadline_us in (None, 50):
            sel = [r for r in rows if r["shape"] == shape[0] and r["deadline_us"] == ("default" if deadline_us is None else deadline_us)]
            walls = [r["wall_s"] for r in sel]
            rss = [r["rss_kb"] for r in sel if r["rss_kb"] is not None]
            print("%-12s %-8s %-6d %-10d %-10s %-8s %-8d" % (
                shape[0], "default" if deadline_us is None else deadline_us, len(sel),
                statistics.median([r["rounds"] for r in sel]),
                "%.4f" % statistics.median(walls),
                statistics.median(rss) if rss else "missing",
                statistics.median([r["t_q_gap"] for r in sel])))
    print("wrote", path)


if __name__ == "__main__":
    main()
