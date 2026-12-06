#!/usr/bin/env python3
"""Manual group certificate prototype: verification, timing, and the A/B/C ledger.

Three arms are cut from the same workload source, each emitted with --rc-group=0/1/2 (the
prototype's runtime text is only emitted when the flag asks for it, so an ordinary build carries
none of it):
  A=0 object-level baseline; nothing of the prototype is compiled.
  B=1 group metadata plus the address-to-group lookups and the store checks; marking and
      sweeping stay object-level.
  C=2 the same metadata, and a sealed group is marked alive as a unit: its members are not
      scanned. A broken certificate falls back to object-level marking from that point.

Verification (scenes 0-4, see src/t2_groups_proto.extc) is a separate build with
-DEXTC_RC_GROUP_VERIFY=1 -fsanitize=address: the runtime cross-checks every member's
references against the mark bits right after the group is marked alive, so a field that
the certificate skipped shows up as [groupverify]. The injected-bug run removes the store
guard from the emitted C and must produce those lines; that is the red side of the check.

Performance builds turn the trace off. Accounting builds turn it on and are not timed.

Usage: python3 experiments/t2-group/tools/proto.py [--reps N] [--only verify|perf]
"""
import csv
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
EXP = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(EXP))
EXTC = os.path.join(ROOT, "build", "extc")
SRC = os.path.join(EXP, "src", "t2_groups_proto.extc")
BIN = os.path.join(EXP, "build")
OUT = os.path.join(EXP, "results")

ARMS = [0, 1, 2]
BASE = ["8", "256", "6", "1", "4", "1", "40000", "0"]
SCENES = [0, 1, 2, 3, 4]
SCENE_NAMES = {0: "steady", 1: "half_built", 2: "root_middle", 3: "all_dead", 4: "break_cert"}

# name, argv tail after BASE[:8] (trace flag replaced per run)
CONFIGS = [
    ("short", ["8", "256", "10", "4", "8", "0", "60000", "0", "0"]),
    ("long", ["8", "256", "16", "1", "8", "0", "60000", "0", "0"]),
    ("lowreuse", ["8", "256", "8", "8", "8", "0", "60000", "0", "0"]),
    ("scanheavy", ["8", "2048", "8", "1", "8", "0", "20000", "0", "0"]),
]

M = re.M
APP_RE = re.compile(r"^(G|A|W|R|X|S|C|TG) ", M)
GR_RE = re.compile(r"^GR (\d+) live=(\d+) reused=(\d+) marked=(\d+)$", M)
GS_RE = re.compile(r"^GS (\d+) live=(\d+) reused=(\d+)$", M)
PG_RE = re.compile(r"^PG scene=(\d+) .* built=(\d+) sealfail=(\d+) sum=(\d+)$", M)
GROUP_RE = re.compile(r"^\[group\] mode=(\d+) groups=(\d+) members=(\d+) allocs=(\d+) stores=(\d+) lookups=(\d+) hits=(\d+) skips=(\d+) bits=(\d+) breaks=(\d+) lost=(\d+) meta=(\d+)$", M)
GRP_RE = re.compile(r"^\[grp\] gid=(\d+) live=(\d+) reused=(\d+) sealed=(\d+) broken=(\d+)$", M)
ROUND_GRP_RE = re.compile(r"^\[grpr\] round=(\d+) gid=(\d+) live=(\d+) reused=(\d+) sealed=(\d+) broken=(\d+)$", M)
ROUND_RE = re.compile(r"^\[t2round\] (.*)$", M)
ROUND2_RE = re.compile(r"^\[t2round2\] (.*)$", M)
MGT_RE = re.compile(r"^\[t2mgt\] (.*)$", M)
KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=([-0-9.]+)")


def run(cmd, env=None, timeout=900, cwd=None):
    t0 = time.time()
    p = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout, cwd=cwd)
    return p, time.time() - t0


def emit_c(tag="proto", mode=0):
    os.makedirs(BIN, exist_ok=True)
    cpath = os.path.join(BIN, tag + ".c")
    p, _ = run([EXTC, "-w", "--no-line-map", "--rc-group=%d" % mode, "-o", cpath, SRC], cwd=ROOT)
    if p.returncode != 0:
        raise SystemExit("extc failed:\n" + p.stderr[-3000:])
    return cpath


def compile_arm(cpath, mode, out, trace=False, verify=False, asan=False, extra=None):
    cc = os.environ.get("CC", "cc")
    cmd = [cc, "-std=c11", "-fwrapv", "-O2", "-pthread", "-o", out, cpath]
    if trace:
        cmd.insert(1, "-DEXTC_RC_TRACE=1")
    if verify:
        cmd.insert(1, "-DEXTC_RC_GROUP_VERIFY=1")
    if asan:
        cmd[1:1] = ["-g", "-fsanitize=address"]
    for e in extra or []:
        cmd.insert(1, e)
    p, _ = run(cmd)
    if p.returncode != 0:
        raise SystemExit("cc failed:\n" + p.stderr[-3000:])
    return out


def app_stream(err):
    return [ln for ln in err.splitlines() if APP_RE.match(ln)]


def settle(err):
    g = GROUP_RE.search(err)
    pg = PG_RE.search(err)
    gr = {int(m.group(1)): (int(m.group(2)), int(m.group(3))) for m in GR_RE.finditer(err)}
    gs = {int(m.group(1)): (int(m.group(2)), int(m.group(3))) for m in GS_RE.finditer(err)}
    return (
        dict(mode=int(g.group(1)), groups=int(g.group(2)), members=int(g.group(3)),
             allocs=int(g.group(4)), stores=int(g.group(5)), lookups=int(g.group(6)),
             hits=int(g.group(7)), skips=int(g.group(8)), bits=int(g.group(9)),
             breaks=int(g.group(10)), lost=int(g.group(11)), meta=int(g.group(12))) if g else {},
        dict(scene=int(pg.group(1)), built=int(pg.group(2)), sealfail=int(pg.group(3)),
             total_sum=int(pg.group(4))) if pg else {},
        gr, gs,
    )


def verify(reps, inject=True):
    rows = []
    base_dir = os.path.join(BIN, "verify")
    os.makedirs(base_dir, exist_ok=True)
    bins = {}
    for m in ARMS:
        bins[m] = compile_arm(emit_c("v%d" % m, m), m, os.path.join(base_dir, "v%d" % m),
                              trace=True, verify=True, asan=True)
    app_ref = {}
    for sc in SCENES:
        ref = None
        for m in ARMS:
            env = dict(os.environ)
            env["ASAN_OPTIONS"] = "detect_leaks=1"
            env["EXTC_RC_STATS"] = "1"
            p, _ = run([bins[m], "8", "256", "6", "1", "4", "1", "40000", "0", str(sc)], env=env)
            agg, pg, gr, gs = settle(p.stderr)
            app = app_stream(p.stderr)
            if ref is None:
                ref = app
            checks = {
                "rc": p.returncode,
                "asan_errors": p.stderr.count("AddressSanitizer") + p.stderr.count("LeakSanitizer"),
                "groupverify": p.stderr.count("[groupverify]"),
                "sealfail": pg.get("sealfail", -1),
                "app_matches_A": int(app == ref),
                "grp_meta_lost": agg.get("lost", 0),
            }
            if sc in (0, 1, 2, 4):
                checks["grp_all_live"] = int(all(v[0] == 256 for v in gr.values())) if gr else 0
            if sc == 3:
                checks["grp_all_dead"] = int(all(v[0] == 0 for v in gr.values())) if gr else 0
                checks["grp_reused"] = int(all(v[1] == 256 for v in gr.values())) if gr else 0
            checks["breaks"] = agg.get("breaks", 0)
            rows.append(dict(stage="verify", scene=sc, scene_name=SCENE_NAMES[sc], arm=m, **checks))
            print("verify scene=%-10s arm=%d rc=%d asan=%d groupverify=%d app_A=%d breaks=%d" % (
                SCENE_NAMES[sc], m, checks["rc"], checks["asan_errors"], checks["groupverify"],
                checks["app_matches_A"], checks["breaks"]))
    if inject:
        bad = os.path.join(base_dir, "proto_bug.c")
        text = open(emit_c("v2", 2), "r", errors="replace").read()
        anchor = "static void extc_rc_groupCheckStore(ExtcRcGroup *g, void *v) {\n"
        if text.count(anchor) != 1:
            raise SystemExit("cannot inject: anchor count %d" % text.count(anchor))
        open(bad, "w").write(text.replace(anchor, anchor + "    return;   /* injected: guard removed */\n"))
        binbug = compile_arm(bad, 2, os.path.join(base_dir, "bug2"), trace=True, verify=True)
        benv = dict(os.environ)
        benv["EXTC_RC_STATS"] = "1"
        p, _ = run([binbug, "8", "256", "6", "1", "4", "1", "40000", "0", "4"], env=benv)
        n = p.stderr.count("[groupverify]")
        rows.append(dict(stage="inject", scene=4, scene_name="guard_removed", arm=2, rc=p.returncode,
                         asan_errors=0, groupverify=n, sealfail=0, app_matches_A=1,
                         grp_meta_lost=0, breaks=int(settle(p.stderr)[0].get("breaks", 0))))
        print("inject  guard_removed: [groupverify] lines = %d (must be > 0)" % n)
        if n == 0:
            raise SystemExit("the injected bug was not caught")
    path = os.path.join(OUT, "proto_verify.csv")
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted({k for r in rows for k in r}))
        w.writeheader()
        w.writerows(rows)
    print("wrote", path)
    return rows


def rounds_of(err):
    out = []
    pending = None
    for line in err.splitlines():
        m1 = ROUND_RE.match(line)
        m2 = ROUND2_RE.match(line)
        if m1:
            pending = {k: int(float(v)) for k, v in KV_RE.findall(m1.group(1))}
        elif m2 and pending is not None:
            pending.update({k: int(float(v)) for k, v in KV_RE.findall(m2.group(1))})
            out.append(pending)
            pending = None
    return out


def rss_of(text):
    m = re.search(r"RSSMAX=(\d+)", text)
    return int(m.group(1)) if m else -1


def acct_row(name, m, err, wall):
    agg, pg, gr, gs = settle(err)
    rr = rounds_of(err)
    per = {}
    for mm in ROUND_GRP_RE.finditer(err):
        per.setdefault(int(mm.group(2)), []).append((int(mm.group(1)), int(mm.group(3)), int(mm.group(4))))
    deaths = {}
    reuses = {}
    full = {}
    for gid, seq in per.items():
        for rnd, live, reused in seq:
            if live == 0 and gid not in deaths:
                deaths[gid] = rnd
            if reused > 0 and gid not in reuses:
                reuses[gid] = rnd
    for gid in deaths:
        if gid in reuses:
            full[gid] = reuses[gid] - deaths[gid]
    delta = list(full.values())
    row = dict(config=name, arm=m, rounds=len(rr),
               pops=sum(r.get("pops", 0) for r in rr),
               words=sum(r.get("words", 0) for r in rr),
               sweep_words=sum(r.get("sweep_words", 0) for r in rr),
               work=sum(r.get("work", 0) for r in rr),
               round_adm_bytes=sum(r.get("round_adm", 0) for r in rr),
               allocs_cnt=sum(r.get("allocs", 0) for r in rr),
               q_req=sum(r.get("q_req", 0) for r in rr),
               q_used=sum(r.get("q_used", 0) for r in rr),
               q_dl=sum(r.get("q_dl", 0) for r in rr),
               mgt_peak=max([r.get("mgt_peak", 0) for r in rr] + [0]),
               cap_bytes=max([r.get("cap_bytes", 0) for r in rr] + [0]),
               groups_died=len(deaths), groups_reused=len(reuses), groups_full_reused=len(full),
               reuse_rounds_min=min(delta) if delta else -1,
               reuse_rounds_max=max(delta) if delta else -1,
               trace_wall_s=round(wall, 4), total_sum=pg.get("total_sum", -1))
    for k, v in agg.items():
        row["g_" + k] = v
    return row


def perf(reps):
    tdir = os.path.join(BIN, "timing")
    adir = os.path.join(BIN, "acct")
    os.makedirs(tdir, exist_ok=True)
    os.makedirs(adir, exist_ok=True)
    timing, acct = [], []
    for name, argv in CONFIGS:
        tb = {m: compile_arm(emit_c("t%s%d" % (name, m), m), m,
                            os.path.join(tdir, "%s-%d" % (name, m))) for m in ARMS}
        ab = {m: compile_arm(emit_c("a%s%d" % (name, m), m), m,
                            os.path.join(adir, "%s-%d" % (name, m)), trace=True) for m in ARMS}
        sums = {}
        for rep in range(reps):
            for m in ARMS:
                env = dict(os.environ)
                p, wall = run(["/usr/bin/time", "-f", "RSSMAX=%M", tb[m]] + argv, env=env)
                agg, pg, gr, gs = settle(p.stderr)
                sums.setdefault(m, set()).add(pg.get("total_sum", -1))
                timing.append(dict(config=name, arm=m, rep=rep, wall_s=round(wall, 4),
                                   rss_kb=rss_of(p.stderr), rc=p.returncode,
                                   total_sum=pg.get("total_sum", -1),
                                   app_lines=len(app_stream(p.stderr))))
                print("timing %-9s arm=%d rep=%d wall=%.4fs rss=%d rc=%d sum=%d" % (
                    name, m, rep, wall, rss_of(p.stderr), p.returncode, pg.get("total_sum", -1)))
        for m in ARMS:
            if len(sums[m]) != 1:
                raise SystemExit("%s: arm %d produced different work between runs: %s" % (name, m, sums[m]))
        for m in ARMS:
            env = dict(os.environ)
            env["EXTC_RC_STATS"] = "1"
            p, wall = run([ab[m]] + argv, env=env)
            row = acct_row(name, m, p.stderr, wall)
            acct.append(row)
            print("acct   %-9s arm=%d rounds=%d pops=%d words=%d sweep=%d lookups=%d hits=%d skips=%d bits=%d meta=%d died=%d reused=%d" % (
                name, m, row["rounds"], row["pops"], row["words"], row["sweep_words"],
                row.get("g_lookups", 0), row.get("g_hits", 0), row.get("g_skips", 0),
                row.get("g_bits", 0), row.get("g_meta", 0), row["groups_died"], row["groups_reused"]))
    for rows, fn in ((timing, "proto_timing.csv"), (acct, "proto_accounting.csv")):
        path = os.path.join(OUT, fn)
        with open(path, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=sorted({k for r in rows for k in r}))
            w.writeheader()
            w.writerows(rows)
        print("wrote", path)
    return timing, acct


def main():
    args = sys.argv[1:]
    reps = 5
    only = None
    i = 0
    while i < len(args):
        if args[i] == "--reps":
            reps = int(args[i + 1]); i += 2
        elif args[i] == "--only":
            only = args[i + 1]; i += 2
        else:
            raise SystemExit("unknown argument " + args[i])
    os.makedirs(OUT, exist_ok=True)
    rc = 0
    if only in (None, "verify"):
        verify(reps)
    if only in (None, "perf"):
        perf(reps)
    return rc


if __name__ == "__main__":
    sys.exit(main())
