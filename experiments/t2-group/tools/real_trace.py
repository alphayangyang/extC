#!/usr/bin/env python3
"""Replay a real T2 execution with a hand-written group certificate.

The workload in src/t2_groups.extc is a set of ring groups. Construction writes the ring
(the skeleton: slots next/prev); afterwards the program only rewrites hot0/hot1, which stay
inside the group. Each epoch ends by clearing every entry, so whole groups die and only a
sweep can reclaim them (a ring defeats the acyclicity test, which is what makes the program
T2). The workload exports one line per allocation, reference write, root update and
checkpoint; this script replays that stream three ways and compares the work:

  exact    mark from the roots and read every slot of every live object; every store after
           the skeleton is built needs the deletion and insertion barriers (two slot reads).
  certify  trust the certificate after a one-time build walk over each group: at a
           checkpoint only the root slots are read, and a live group is one unit.
  verify   same certificate, but re-walk the group at every checkpoint instead of once
           (the conservative variant for traces where the certificate cannot be amortised).

The certificate itself is checked event by event: a skeleton write after construction, a
cross-group target, or a root pointing at a non-entry member all revoke it, after which the
replay falls back to exact for that checkpoint. Two negative controls below inject those
violations and must be caught.

Usage: python3 experiments/t2-group/tools/real_trace.py [--reps N] [--out DIR]
Writes results/real_trace_summary.csv, results/real_trace_checkpoints.csv and
results/traces/<config>.tsv (the event streams, kept so a reviewer can re-replay offline).
"""
import csv
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXP = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(EXP))
EXTC = os.path.join(ROOT, "build", "extc")
OUT = os.path.join(EXP, "results")
SRC = os.path.join(EXP, "src", "t2_groups.extc")

# groups, nodes per group, traced epochs, mutations per group per epoch
CONFIGS = [
    ("n256-d64", 8, 256, 3, 64),
    ("n256-d256", 8, 256, 3, 256),
    ("n768-d64", 8, 768, 3, 64),
    ("n768-d256", 8, 768, 3, 256),
]
BULK = 200   # untraced epochs after the traced prefix, to push allocation over the trigger


def run(cmd, cwd=None, env=None):
    p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit("%s failed (%d):\n%s" % (" ".join(cmd), p.returncode, p.stderr[-2000:]))
    return p


def build_workload():
    """Return (trace_bin, plain_bin); both from the same emitted C."""
    os.makedirs(os.path.join(EXP, "build"), exist_ok=True)
    cpath = os.path.join(EXP, "build", "t2_groups.c")
    run([EXTC, "-w", "--no-line-map", "-o", cpath, SRC], cwd=ROOT)
    bins = {}
    for kind, defines in (("trace", ["-DEXTC_RC_TRACE=1"]), ("plain", [])):
        bpath = os.path.join(EXP, "build", "t2_groups-" + kind)
        run(["cc", "-std=c11", "-O2", "-fwrapv", "-pthread"] + defines + ["-o", bpath, cpath])
        bins[kind] = bpath
    return bins["trace"], bins["plain"], cpath


def generate(bins, cfg, outdir):
    """Run one traced session; return (events_path, t2_rounds, checksum_line)."""
    name, groups, nodes, epochs, mutate = cfg
    os.makedirs(outdir, exist_ok=True)
    path = os.path.join(outdir, name + ".tsv")
    env = dict(os.environ)
    env["EXTC_RC_STATS"] = "1"
    env["EXTC_RC_PAUSE"] = "1"
    argv = [str(groups), str(nodes), str(epochs), str(mutate), "1", str(BULK)]
    p = run([bins[0]] + argv, cwd=os.path.join(EXP, "tmp"), env=env)
    with open(path, "w") as f:
        f.write(p.stdout)
    rounds = sum(1 for line in p.stderr.splitlines() if line.startswith("[t2round2]"))
    tail = [l for l in p.stdout.splitlines() if l.startswith("TG ")]
    if not tail:
        raise SystemExit("%s: workload printed no checksum line" % name)
    if rounds == 0:
        raise SystemExit("%s: no completed reclamation round, not a T2 run" % name)
    return path, rounds, tail[-1]


class Heap:
    """The application-semantic graph: objects, four slots each, roots by name."""

    def __init__(self):
        self.objs = {}        # id -> {"group": gid, "size": int, "slots": {0..3: id|None}}
        self.groups = {}      # gid -> {"entry": id, "members": set(ids), "bytes": int, "built": bool}
        self.roots = {}       # root id -> object id or None
        self.epoch = -1

    def alloc(self, oid, gid, size):
        rec = {"group": gid, "size": size, "slots": {0: None, 1: None, 2: None, 3: None}}
        self.objs[oid] = rec
        g = self.groups.setdefault(gid, {"entry": oid, "members": set(), "bytes": 0, "built": False})
        g["members"].add(oid)
        g["bytes"] += size
        return rec

    def write(self, oid, slot, target):
        self.objs[oid]["slots"][slot] = target

    def root(self, name, oid):
        if oid is None:
            self.roots.pop(name, None)
        else:
            self.roots[name] = oid

    def end_build(self):
        for g in self.groups.values():
            g["built"] = True


def reachable(heap, roots, read_slots=True):
    """BFS from the roots; return (read count, live objects, groups reached)."""
    reads = 0
    seen = set()
    order = []
    stack = [oid for oid in roots.values() if oid is not None]
    reads += len(roots)
    while stack:
        oid = stack.pop()
        if oid in seen:
            continue
        seen.add(oid)
        order.append(oid)
        if read_slots:
            for slot in range(4):
                reads += 1
                t = heap.objs[oid]["slots"][slot]
                if t is not None and t not in seen:
                    stack.append(t)
    groups = {heap.objs[oid]["group"] for oid in seen}
    bytes_ = sum(heap.objs[oid]["size"] for oid in seen)
    return reads, seen, groups, bytes_


def group_verify_reads(heap, gid):
    """Cost of re-proving one group's certificate at a checkpoint: walk the skeleton."""
    g = heap.groups[gid]
    reads = 0
    seen = set()
    stack = [g["entry"]]
    while stack:
        oid = stack.pop()
        if oid in seen:
            continue
        seen.add(oid)
        for slot in range(4):
            reads += 1
            t = heap.objs[oid]["slots"][slot]
            if t is not None and t not in seen:
                stack.append(t)
    return reads, seen


def replay(heap, events, check_only=None):
    """Replay the stream; at every checkpoint record exact, certify and verify costs.

    Also classifies each store after the skeleton is built and reports the first violation
    of the certificate (None when the trace never violates it).
    """
    rows = []
    reads_cert_build = 0
    violation = None
    revoked = False
    stores_checked = 0
    stores_internal = 0
    barrier_reads_exact = 0
    barrier_reads_cert = 0
    for ev in events:
        kind = ev[0]
        if kind == "A":
            heap.alloc(int(ev[1]), int(ev[2]), int(ev[3]))
        elif kind == "W":
            oid, slot, target = int(ev[1]), int(ev[2]), int(ev[3])
            target = None if target < 0 else target
            rec = heap.objs.get(oid)
            if rec is not None and rec["group"] in [g for g, v in heap.groups.items() if v["built"]]:
                stores_checked += 1
                tgroup = None if target is None else heap.objs.get(target, {}).get("group")
                if slot in (0, 1):
                    violation = violation or ("skeleton write after construction: object %d slot %d" % (oid, slot))
                    revoked = True
                elif tgroup is not None and tgroup != rec["group"]:
                    violation = violation or ("cross-group write: object %d -> group %s" % (oid, tgroup))
                    revoked = True
                else:
                    stores_internal += 1
                    barrier_reads_exact += 2
                    barrier_reads_cert += 0
            heap.write(oid, slot, target)
        elif kind == "R":
            name, oid = int(ev[1]), int(ev[2])
            oid = None if oid < 0 else oid
            if oid is not None:
                gid = heap.objs[oid]["group"]
                if heap.groups[gid]["entry"] != oid:
                    violation = violation or ("root %d targets a non-entry member %d" % (name, oid))
                    revoked = True
            heap.root(name, oid)
        elif kind == "C":
            tag = int(ev[1])
            if tag == 1:
                pass
            elif tag == 2:
                # the group is complete and its skeleton is frozen from here on
                for g in heap.groups.values():
                    if not g["built"]:
                        for oid in g["members"]:
                            reads_cert_build += 4
                heap.end_build()
            if read_checkpoint(tag):
                exact_reads, live, live_groups, live_bytes = reachable(heap, heap.roots)
                live_groups_all = {heap.objs[o]["group"] for o in live}
                retained_bytes = sum(heap.groups[g]["bytes"] for g in live_groups_all)
                root_reads = len(heap.roots)
                cert_reads = root_reads + len(live_groups_all)          # one unit per live group
                verify_reads = root_reads
                for gid in sorted(live_groups_all):
                    r, _ = group_verify_reads(heap, gid)
                    verify_reads += r
                fallback = 1 if revoked else 0
                rows.append({
                    "fallback": fallback,
                    "epoch": heap.epoch, "tag": tag,
                    "live_objects": len(live), "live_groups": len(live_groups_all),
                    "live_bytes": live_bytes, "retained_bytes": retained_bytes,
                    "exact_reads": exact_reads, "cert_reads": cert_reads if not revoked else exact_reads,
                    "verify_reads": verify_reads, "root_reads": root_reads,
                    "cert_build_reads": reads_cert_build,
                    "cert_amortized": cert_reads + reads_cert_build,
                    "objects_processed": len(live), "groups_processed": len(live_groups_all),
                    "stores_internal": stores_internal, "barrier_reads_exact": barrier_reads_exact,
                    "barrier_reads_cert": barrier_reads_cert,
                })
    return rows, violation


def read_checkpoint(tag):
    return tag in (2, 3, 4, 5)


def negative_controls(heap_events):
    """Inject the two violations the certificate must not survive."""
    cases = {}
    # (a) rewrite a skeleton edge after construction, keeping the target inside the group
    ev = [list(e) for e in heap_events]
    idx = next(i for i, e in enumerate(ev) if e[0] == "C" and int(e[1]) == 2)
    victim = next(e for e in ev[:idx] if e[0] == "A")
    other = next(e for e in ev[:idx] if e[0] == "A" and e[1] != victim[1])
    ev.insert(idx + 1, ["W", victim[1], "0", other[1]])
    cases["skeleton_write"] = ev
    # (b) a member that is not the declared entry becomes a root
    ev = [list(e) for e in heap_events]
    idx = next(i for i, e in enumerate(ev) if e[0] == "C" and int(e[1]) == 2)
    member = next(e for e in ev[:idx] if e[0] == "A" and int(e[1]) != int([x for x in ev[:idx] if x[0] == "A"][0][1]))
    ev.insert(idx + 1, ["R", "9", member[1]])
    cases["member_root"] = ev
    return cases


def main():
    args = sys.argv[1:]
    outdir = OUT
    if "--out" in args:
        outdir = args[args.index("--out") + 1]
    tracedir = os.path.join(outdir, "traces")
    os.makedirs(outdir, exist_ok=True)
    trace_bin, plain_bin, cpath = build_workload()
    ctext = open(cpath, errors="replace").read()
    rc_refs = ctext.count("extc_rc_")
    all_rows, summaries = [], []
    for cfg in CONFIGS:
        name, groups, nodes, epochs, mutate = cfg
        path, rounds, checksum = generate((trace_bin, plain_bin), cfg, tracedir)
        events = [line.split() for line in open(path) if line.split()]
        heap = Heap()
        rows, violation = replay(heap, events)
        # the negative controls run on the same stream and must be caught
        caught = {}
        for label, evs in negative_controls(events).items():
            h = Heap()
            _, v = replay(h, evs)
            caught[label] = v
        last = rows[-1] if rows else {}
        tot = lambda k: sum(int(r.get(k, 0)) for r in rows)
        # the last mutation checkpoint is the state just before every entry is cleared, so
        # its live set is exactly what the following sweep has to reclaim
        before_clear = [r for r in rows if r.get("tag") == 3]
        dead = before_clear[-1] if before_clear else {}
        # barrier_reads_* and cert_build_reads are cumulative in the rows; take the last one
        barrier_exact = int(last.get("barrier_reads_exact", 0))
        barrier_cert = int(last.get("barrier_reads_cert", 0))
        build_reads = int(last.get("cert_build_reads", 0))
        total_exact = tot("exact_reads") + barrier_exact
        total_cert = tot("cert_reads") + barrier_cert + build_reads
        total_verify = tot("verify_reads") + barrier_cert + build_reads
        summaries.append({
            "config": name, "groups": groups, "nodes_per_group": nodes,
            "traced_epochs": epochs, "mutations_per_group": mutate,
            "t2_rounds": rounds, "rc_refs": rc_refs, "checksum": checksum,
            "events": len(events),
            "stores_internal": last.get("stores_internal", 0),
            "barrier_reads_exact": last.get("barrier_reads_exact", 0),
            "barrier_reads_cert": last.get("barrier_reads_cert", 0),
            "cert_build_reads": last.get("cert_build_reads", 0),
            "exact_reads_peak": max([r.get("exact_reads", 0) for r in rows] or [0]),
            "cert_reads_peak": max([r.get("cert_reads", 0) for r in rows] or [0]),
            "verify_reads_peak": max([r.get("verify_reads", 0) for r in rows] or [0]),
            "live_bytes_peak": max([r.get("live_bytes", 0) for r in rows] or [0]),
            "retained_bytes_peak": max([r.get("retained_bytes", 0) for r in rows] or [0]),
            "fallback_checkpoints": sum(r.get("fallback", 0) for r in rows),
            "certificate_violation": violation or "",
            "negative_skeleton_write": caught.get("skeleton_write") or "",
            "negative_member_root": caught.get("member_root") or "",
            "checkpoints": len(rows),
            "group_builds": sum(1 for r in rows if int(r.get("tag", 0)) == 2),
            "ideal_cert_reads": tot("cert_reads"),
            "ideal_saving_permille": (round(1000.0 * (total_exact - tot("cert_reads")) / total_exact, 1)
                                      if total_exact else 0),
            "checkpoints_with_fallback": sum(int(r.get("fallback", 0)) for r in rows),
            "sum_exact_reads": tot("exact_reads"),
            "sum_cert_reads": tot("cert_reads"),
            "sum_verify_reads": tot("verify_reads"),
            "barrier_reads_exact_total": barrier_exact,
            "barrier_reads_cert_total": barrier_cert,
            "total_reads_exact": total_exact,
            "total_reads_cert_once": total_cert,
            "total_reads_cert_percheckpoint": total_verify,
            "saving_once_permille": round(1000.0 * (total_exact - total_cert) / total_exact, 1) if total_exact else 0,
            "saving_percheckpoint_permille": round(1000.0 * (total_exact - total_verify) / total_exact, 1) if total_exact else 0,
            "dead_objects_before_clear": int(dead.get("live_objects", 0)),
            "dead_groups_before_clear": int(dead.get("live_groups", 0)),
            "frees_exact_per_clear": int(dead.get("live_objects", 0)),
            "frees_cert_per_clear": int(dead.get("live_groups", 0)) + 1,
            "index_entries_peak": max([int(r.get("groups_processed", 0)) for r in rows] or [0]),
        })
        for r in rows:
            r["config"] = name
            all_rows.append(r)
        peak = lambda k: max([r.get(k, 0) for r in rows] or [0])
        print("%-10s events=%-7d t2_rounds=%-4d checkpoints=%-3d cert_build=%-6d exact=%-6d cert=%-5d verify=%-6d violation=%s"
              % (name, len(events), rounds, len(rows), last.get("cert_build_reads", 0),
                 peak("exact_reads"), peak("cert_reads"), peak("verify_reads"), violation or "none"))
    cpath_csv = os.path.join(outdir, "real_trace_checkpoints.csv")
    with open(cpath_csv, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted({k for r in all_rows for k in r}))
        w.writeheader()
        for r in all_rows:
            w.writerow(r)
    spath = os.path.join(outdir, "real_trace_summary.csv")
    with open(spath, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=sorted({k for r in summaries for k in r}))
        w.writeheader()
        for r in summaries:
            w.writerow(r)
    print("wrote", cpath_csv, "and", spath)
    bad = [s for s in summaries if s["certificate_violation"] or not s["negative_skeleton_write"] or not s["negative_member_root"]]
    if bad:
        raise SystemExit("certificate check failed for: %s" % ", ".join(s["config"] for s in bad))


if __name__ == "__main__":
    main()
