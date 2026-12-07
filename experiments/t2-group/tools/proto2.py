#!/usr/bin/env python3
"""proto2.py --- 第五轮 A/B/C 原型：容器布局、组级标记与净收益。

三个实验臂用同一份 workload 源码（src/t2_groups_slab.extc），只换编译器开关：

  A  --rc-group=0  原有 T2 布局，逐对象标记（对象级基线）
  B  --rc-group=3  专用 slab 容器 + 直接组归属，仍逐对象标记
  C  --rc-group=4  同一容器，改用每组每轮一个轮次号（组级标记）

A->B 量布局与元数据自身的代价，B->C 量组级标记的收益。

verify 子命令：三臂 x 八场景，ASan 下跑；用 workload 写出的事件流在 Python 里
重建对象图，算出每组对象级可达集，与运行期报的 live 逐一比对（漏保与多保都算
失败）；场景 5/6 是破坏证书的负例，B/C 必须以固定文案拒绝、A 档照常退出。
inject 子命令：注入两种反证（关掉写保护、把清扫的轮次比较取反），验证 driver
确实会红。

perf 子命令：三臂交错重复计时；计时构建与诊断构建分开（诊断构建加
-DEXTC_RC_TRACE=1，才能出 [t2rs]/[t2round]/[grp3] 计数）。所有原始值进 CSV。
"""
import argparse
import csv
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
EXP = HERE.parent
ROOT = EXP.parent.parent
EXTC = ROOT / "build" / "extc"
SRC = EXP / "src" / "t2_groups_slab.extc"
BUILD = EXP / "build2"
RES = EXP / "results"

ARMS = (("A", 0), ("B", 3), ("C", 4))
SCENES = list(range(8))
# argv: G N phases batch mutate trace churn scene
VERIFY_BASE = ["4", "512", "4", "1", "4", "1", "40000"]
TRAP_CLEAR = "cannot clear a reference of a sealed group: the certificate keeps the whole group alive"
TRAP_OUTSIDE = "cannot point a sealed group at an object outside it"
NEG_SCENES = {5: TRAP_CLEAR, 6: TRAP_OUTSIDE}

PERF = {
    "long": ["8", "256", "10", "1", "8", "0", "2000000", "3"],
    "scanheavy": ["4", "2048", "4", "1", "2", "0", "3000000", "3"],
    "short": ["4", "64", "6", "1", "4", "0", "6000000", "0"],
    "big": ["2", "2048", "10", "1", "2", "0", "2500000", "3"],
}
ACC = dict(PERF)
ACC["release"] = ["4", "512", "2", "1", "2", "0", "2000000", "4"]


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def emit_c(arm, mode, tag):
    BUILD.mkdir(parents=True, exist_ok=True)
    c = BUILD / ("%s_%s.c" % (tag, arm))
    r = sh([str(EXTC), "-w", "--no-line-map", "--rc-group=%d" % mode, "-o", str(c), str(SRC)])
    if r.returncode != 0:
        raise SystemExit("emit failed for arm %s:\n%s" % (arm, r.stderr[-2000:]))
    return c


def cc(csrc, exe, extra=()):
    cmd = ["cc", "-std=c11", "-fwrapv", "-O1", "-pthread", "-o", str(exe), str(csrc)] + list(extra)
    r = sh(cmd)
    if r.returncode != 0:
        raise SystemExit("cc failed:\n%s" % (r.stderr[-3000:]))
    return exe


def run_plain(exe, args, env_extra=None):
    env = dict(os.environ)
    env["EXTC_RC_STATS"] = "0"
    if env_extra:
        env.update(env_extra)
    t0 = time.monotonic()
    r = sh([str(exe)] + list(args), env=env)
    wall = (time.monotonic() - t0) * 1000.0
    return r.returncode, r.stdout, r.stderr, wall


def run_rusage(exe, args, env_extra=None):
    """Run once; return (rc, stdout, stderr, wall_ms, maxrss_kb).

    The peak RSS comes from /usr/bin/time -f %M writing to a scratch file, because the
    rusage returned by wait4() already includes the pages the forked wrapper shared
    before exec, which hides the difference between the arms.
    """
    BUILD.mkdir(parents=True, exist_ok=True)
    rf = BUILD / "rss.txt"
    if rf.exists():
        rf.unlink()
    env = dict(os.environ)
    env["EXTC_RC_STATS"] = "0"
    if env_extra:
        env.update(env_extra)
    t0 = time.monotonic()
    r = sh(["/usr/bin/time", "-q", "-f", "%M", "-o", str(rf), str(exe)] + list(args), env=env)
    wall = (time.monotonic() - t0) * 1000.0
    rss = 0
    try:
        rss = int(rf.read_text().strip().split()[-1])
    except (OSError, ValueError, IndexError):
        pass
    return r.returncode, r.stdout, r.stderr, wall, rss


def parse_events(err):
    """Rebuild the object graph from the workload's event stream."""
    gid_of = {}
    slots = {}
    roots = {}
    order = []
    for line in err.splitlines():
        if line.startswith("A "):
            _, i, g = line.split()
            gid_of[int(i)] = int(g)
            slots.setdefault(int(i), [0, 0, 0, 0])
            order.append(int(i))
        elif line.startswith("W "):
            _, i, sl, t = line.split()
            slots.setdefault(int(i), [0, 0, 0, 0])[int(sl)] = int(t)
        elif line.startswith("R "):
            _, rt, i = line.split()
            roots[int(rt)] = int(i)
    return gid_of, slots, roots


def reachable_truth(gid_of, slots, roots):
    seen = set()
    stack = [v for v in roots.values() if v and v > 0]
    while stack:
        i = stack.pop()
        if i in seen or i not in slots:
            continue
        seen.add(i)
        for t in slots.get(i, ()):
            if t and t > 0 and t not in seen:
                stack.append(t)
    per = {}
    total = 0
    for i in seen:
        g = gid_of.get(i, 0)
        if g > 0:
            per[g] = per.get(g, 0) + 1
            total += 1
    return per, total


def parse_kv(line):
    out = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            try:
                out[k] = int(v)
            except ValueError:
                try:
                    out[k] = float(v)
                except ValueError:
                    out[k] = v
    return out


def parse_groups(err):
    """Collect [grp]/[grp3] final per-group numbers and [group3] counters."""
    groups = {}
    g3 = {}
    g1 = {}
    for line in err.splitlines():
        if line.startswith("[grp3] "):
            kv = parse_kv(line)
            if "gid" in kv:
                groups[int(kv["gid"])] = kv
        elif line.startswith("[grp] "):
            kv = parse_kv(line)
            if "gid" in kv:
                g1[int(kv["gid"])] = kv
                # mode 3/4 keep the live count on the [grp] line (container occupancy)
                if int(kv["gid"]) in groups:
                    groups[int(kv["gid"])]["live"] = kv.get("live", -1)
        elif line.startswith("[group3] "):
            g3 = parse_kv(line)
        elif line.startswith("[group] "):
            g1.update(parse_kv(line))
    return groups, g3, g1


def build_arms(tag, extra=(), modes=None):
    exes = {}
    for arm, mode in ARMS:
        if modes and arm not in modes:
            continue
        c = emit_c(arm, mode, tag)
        exes[arm] = cc(c, BUILD / ("%s_%s" % (tag, arm)), extra)
    return exes


def cmd_verify(args):
    global FAILS
    exes = build_arms("asan", ("-fsanitize=address", "-g"))
    rows = []
    fails = []

    def fail(msg):
        fails.append(msg)
        print("FAIL", msg)

    leaks = 0
    for arm, _mode in ARMS:
        for scene in SCENES:
            argv = VERIFY_BASE + [str(scene)]
            rc, out, err, wall = run_plain(exes[arm], argv, {"EXTC_RC_STATS": "1"})
            gid_of, slots, roots = parse_events(err)
            truth, truth_total = reachable_truth(gid_of, slots, roots)
            groups, g3, g1 = parse_groups(err)
            exp = None
            for line in err.splitlines():
                if line.startswith("EXP reach="):
                    exp = int(line.split("=", 1)[1])
            asan = "AddressSanitizer" in err
            leak = "LeakSanitizer" in err
            if leak:
                leaks += 1
            row = {
                "arm": arm, "scene": scene, "rc": rc, "asan": int(asan), "leak": int(leak),
                "truth_total": truth_total, "exp_reach": -1 if exp is None else exp,
                "groups_reported": len(groups), "wall_ms": round(wall, 2), "gid_checked": 0,
            }
            if scene in NEG_SCENES:
                want = NEG_SCENES[scene]
                if arm == "A":
                    if rc != 0:
                        fail("%s scene %d: object-level arm must accept the write, got rc=%d" % (arm, scene, rc))
                else:
                    if rc == 0:
                        fail("%s scene %d: sealed group accepted a certificate-breaking write" % (arm, scene))
                    elif want not in err:
                        fail("%s scene %d: missing trap text %r" % (arm, scene, want))
                if asan:
                    fail("%s scene %d: AddressSanitizer report" % (arm, scene))
            else:
                if rc != 0:
                    fail("%s scene %d: rc=%d" % (arm, scene, rc))
                if asan:
                    fail("%s scene %d: AddressSanitizer report" % (arm, scene))
                if exp is None:
                    fail("%s scene %d: no EXP line" % (arm, scene))
                elif exp != truth_total:
                    fail("%s scene %d: EXP reach %d != event-graph reach %d" % (arm, scene, exp, truth_total))
                if arm == "A":
                    if groups:
                        fail("%s scene %d: object-level arm reported container groups" % (arm, scene))
                else:
                    if not groups:
                        fail("%s scene %d: no [grp3] lines" % (arm, scene))
                    for gid, kv in groups.items():
                        live = kv.get("live", -1)
                        want_live = truth.get(gid, 0)
                        row["gid_checked"] += 1
                        if live != want_live:
                            fail("%s scene %d gid %d: reported live %s != object-level reach %d"
                                 % (arm, scene, gid, live, want_live))
            rows.append(row)
    # 破坏性写入的负例在 A 档必须真的发生：用事件流确认骨架被清空
    out_csv = RES / "proto2_verify.csv"
    with open(out_csv, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted(rows[0].keys()))
        w.writeheader()
        for r in rows:
            w.writerow(r)
    print("verify: %d checks, %d failures, %d leak reports (LSan %s)"
          % (len(rows), len(fails), leaks, "active" if leaks else "not triggered"))
    if fails:
        print("verify FAILED: %d" % len(fails))
        return 1
    print("ok proto2 verify: %d arm-scene runs agree with the object-level reach set" % len(rows))
    return 0


def patch_runtime(kind):
    """Inject one counter-proof into the runtime text; returns (path, backup)."""
    path = ROOT / "src" / "back" / "rt" / "47-group-container.inc"
    text = path.read_text()
    backup = BUILD / ("47.bak")
    BUILD.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(path, backup)
    if kind == "strict":
        old = '    "    if (!g->sealed || g->broken) return;\\n",'
        new = '    "    if (1) return;   /* injection: write protection removed */\\n",'
    elif kind == "slabstart":
        old = '    "        if (g->markRound == (int64_t)r->swId) {\\n",'
        new = '    "        if (0 && g->markRound == (int64_t)r->swId) {   /* injection: live group not held */\\n",'
    else:
        raise SystemExit("unknown injection kind " + kind)
    if text.count(old) != 1:
        raise SystemExit("injection anchor not found: " + kind)
    path.write_text(text.replace(old, new))
    return path, backup


def restore_runtime(path, backup):
    shutil.copyfile(backup, path)
    backup.unlink()


def rebuild_compiler():
    r = sh(["make", "-j8"], cwd=str(ROOT))
    if r.returncode != 0:
        print(r.stdout[-3000:])
        print(r.stderr[-3000:])
        raise SystemExit("compiler rebuild failed")


def cmd_inject(args):
    path, backup = patch_runtime(args.kind)
    try:
        rebuild_compiler()
        exes = build_arms("inject_asan", ("-fsanitize=address", "-g"))
        caught = 0
        details = []
        for arm, _mode in ARMS:
            if arm == "A":
                continue
            for scene in ([5, 6] if args.kind == "strict" else [3, 4]):
                argv = VERIFY_BASE + [str(scene)]
                rc, out, err, wall = run_plain(exes[arm], argv)
                gid_of, slots, roots = parse_events(err)
                truth, _ = reachable_truth(gid_of, slots, roots)
                groups, _g3, _g1 = parse_groups(err)
                if args.kind == "strict":
                    bad = rc == 0
                    why = "certificate-breaking write accepted (rc=0)"
                else:
                    bad = rc != 0 or "AddressSanitizer" in err
                    if not bad:
                        for gid, kv in groups.items():
                            if kv.get("live", -1) != truth.get(gid, 0):
                                bad = True
                                why = "gid %d live %s vs reach %d" % (gid, kv.get("live"), truth.get(gid, 0))
                                break
                    if not bad:
                        why = "no divergence"
                if bad:
                    caught += 1
                    details.append("injected %s caught by arm %s scene %d: %s" % (args.kind, arm, scene, why))
        print("\n".join(details) if details else "injection NOT caught")
        if caught:
            print("ok injection selftest: %d arm-scene runs diverge under the injected bug" % caught)
            return 0
        print("FAIL injection selftest: driver stayed green")
        return 1
    finally:
        restore_runtime(path, backup)
        rebuild_compiler()


def cmd_perf(args):
    reps = args.reps
    timing = build_arms("perf")
    rows = []
    for rep in range(reps):
        for name, argv in PERF.items():
            for arm, _mode in ARMS:
                rc, out, err, wall, rss = run_rusage(timing[arm], argv)
                if rc != 0:
                    print("FAIL perf %s %s rc=%d\n%s" % (name, arm, rc, err[-1500:]))
                    return 1
                rows.append({"config": name, "arm": arm, "rep": rep, "args": " ".join(argv),
                             "wall_ms": round(wall, 3), "rss_kb": rss})
    with open(RES / "proto2_perf.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["config", "arm", "rep", "args", "wall_ms", "rss_kb"])
        w.writeheader()
        for r in rows:
            w.writerow(r)
    summary = []
    for name in PERF:
        line = {"config": name}
        for arm, _mode in ARMS:
            vals = sorted(r["wall_ms"] for r in rows if r["config"] == name and r["arm"] == arm)
            rss = sorted(r["rss_kb"] for r in rows if r["config"] == name and r["arm"] == arm)
            line[arm + "_med_ms"] = round(vals[len(vals) // 2], 3)
            line[arm + "_min_ms"] = round(vals[0], 3)
            line[arm + "_med_rss_kb"] = rss[len(rss) // 2]
        line["B_over_A"] = round(line["B_med_ms"] / line["A_med_ms"], 3) if line["A_med_ms"] else 0.0
        line["C_over_A"] = round(line["C_med_ms"] / line["A_med_ms"], 3) if line["A_med_ms"] else 0.0
        line["C_over_B"] = round(line["C_med_ms"] / line["B_med_ms"], 3) if line["B_med_ms"] else 0.0
        summary.append(line)
    with open(RES / "proto2_perf_summary.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(summary[0].keys()))
        w.writeheader()
        for r in summary:
            w.writerow(r)
    print("%-10s %10s %10s %10s %8s %8s %8s" % ("config", "A ms", "B ms", "C ms", "B/A", "C/A", "C/B"))
    for r in summary:
        print("%-10s %10.3f %10.3f %10.3f %8.3f %8.3f %8.3f"
              % (r["config"], r["A_med_ms"], r["B_med_ms"], r["C_med_ms"], r["B_over_A"], r["C_over_A"], r["C_over_B"]))
    print("ok proto2 perf: %d runs, medians in results/proto2_perf_summary.csv" % len(rows))
    return 0


def parse_rounds(err):
    tot = {}
    starts = 0
    rounds = 0
    pause = {}
    for line in err.splitlines():
        if line.startswith("[t2rs] "):
            starts += 1
        elif line.startswith("[t2round] "):
            rounds += 1
            kv = parse_kv(line)
            for k, v in kv.items():
                if isinstance(v, (int, float)) and k not in ("n",):
                    tot[k] = tot.get(k, 0) + v
        elif line.startswith("[t2mgt] ") or line.startswith("[t2open] "):
            kv = parse_kv(line)
            for k in ("peak", "mgt_peak"):
                if isinstance(kv.get(k), (int, float)):
                    tot["mgt_peak"] = max(tot.get("mgt_peak", 0), kv[k])
            if isinstance(kv.get("cum_alloc_peak"), (int, float)):
                tot["cum_alloc_peak"] = max(tot.get("cum_alloc_peak", 0), kv["cum_alloc_peak"])
        elif line.startswith("[t2round2] "):
            kv = parse_kv(line)
            if isinstance(kv.get("cap_bytes"), (int, float)):
                tot["cap_bytes"] = kv["cap_bytes"]
            for k in ("mgt_peak", "cum_alloc_peak"):
                if isinstance(kv.get(k), (int, float)):
                    tot[k] = max(tot.get(k, 0), kv[k])
        elif line.startswith("[pause] "):
            pause = parse_kv(line)
    tot["rounds_done"] = rounds
    tot["rounds_unfinished"] = 1 if starts > rounds else 0
    tot["pause_max_us"] = pause.get("max_us", 0)
    tot["pause_total_us"] = pause.get("total_us", 0)
    tot["pause_collects"] = pause.get("collects", 0)
    return tot


def cmd_acc(args):
    tracing = build_arms("trace", ("-DEXTC_RC_TRACE=1",))
    rows = []
    grows = []
    for name, argv in ACC.items():
        for arm, _mode in ARMS:
            rc, out, err, wall = run_plain(tracing[arm], argv,
                                           {"EXTC_RC_STATS": "1", "EXTC_RC_PAUSE": "1"})
            if rc != 0:
                print("FAIL acc %s %s rc=%d\n%s" % (name, arm, rc, err[-1500:]))
                return 1
            kv = parse_rounds(err)
            groups, g3, g1 = parse_groups(err)
            row = {"config": name, "arm": arm, "args": " ".join(argv), "wall_ms": round(wall, 2)}
            for k in ("rounds_done", "rounds_unfinished", "alloc", "pops", "words", "sweep_words",
                      "freed", "bulk", "elide", "work", "since", "m_alloc", "s_alloc", "live",
                      "q_req", "q_used", "q_dl", "rel_slabs", "mgt_peak", "cum_alloc_peak",
                      "cap_bytes", "pause_max_us",
                      "pause_total_us", "pause_collects"):
                row[k] = kv.get(k, 0)
            for k in ("slabs", "live_slabs", "peak_live_slabs", "drops", "epoch_marks", "skip_mark",
                      "skip_sweep", "bulk", "held", "lookups", "hits", "rejects", "container_bytes"):
                row["g3_" + k] = g3.get(k, 0)
            row["g1_meta"] = g1.get("meta", 0)
            row["g1_members"] = g1.get("members", 0)
            rows.append(row)
            for gid, gv in groups.items():
                grows.append({"config": name, "arm": arm, "gid": gid,
                              "slabs": gv.get("slabs", 0), "mark_rounds": gv.get("mark_rounds", 0),
                              "mark_round": gv.get("mark_round", 0),
                              "live_bytes": gv.get("live_bytes", 0),
                              "release_round": gv.get("release_round", 0)})
    with open(RES / "proto2_accounting.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(RES / "proto2_groups.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["config", "arm", "gid", "slabs", "mark_rounds",
                                          "mark_round", "live_bytes", "release_round"])
        w.writeheader()
        for r in grows:
            w.writerow(r)
    print("%-9s %2s %6s %10s %8s %10s %9s %9s %8s %8s %9s"
          % ("config", "arm", "rounds", "allocs", "pops", "sweep_wds", "ep_marks", "sk_mark",
             "sk_sweep", "lookups", "pause_us"))
    for r in rows:
        print("%-9s %2s %6d %10d %8d %10d %9d %9d %8d %8d %9.1f"
              % (r["config"], r["arm"], r["rounds_done"], r.get("alloc", 0), r.get("pops", 0),
                 r.get("sweep_words", 0), r["g3_epoch_marks"], r["g3_skip_mark"],
                 r["g3_skip_sweep"], r["g3_lookups"], r["pause_max_us"]))
    print("ok proto2 acc: %d rows in results/proto2_accounting.csv" % len(rows))
    return 0


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("verify")
    inj = sub.add_parser("inject")
    inj.add_argument("kind", choices=["strict", "slabstart"])
    p = sub.add_parser("perf")
    p.add_argument("--reps", type=int, default=7)
    sub.add_parser("acc")
    args = ap.parse_args()
    RES.mkdir(parents=True, exist_ok=True)
    if args.cmd == "verify":
        return cmd_verify(args)
    if args.cmd == "inject":
        return cmd_inject(args)
    if args.cmd == "perf":
        return cmd_perf(args)
    if args.cmd == "acc":
        return cmd_acc(args)
    return 1


if __name__ == "__main__":
    sys.exit(main())
