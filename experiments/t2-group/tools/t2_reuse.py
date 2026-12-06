
#!/usr/bin/env python3
"""Reuse accounting for hand-built group certificates (round 3).

The driver runs one phased workload in three configurations, captures the
interleaved application/runtime trace, replays the application graph at every
T2 round start to infer which groups are reachable, and compares that with the
objects the marker actually visited.  It then prices one certificate per group
against the object-level marking it replaces, in the read units of round 2.
"""

import argparse
import collections
import gzip
import math
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXP = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(EXP))
SRC = os.path.join(EXP, "src", "t2_groups_phased.extc")
BUILD = os.path.join(EXP, "tmp", "reuse")
RESULTS = os.path.join(EXP, "results")

CONFIGS = {
    "short": ["8", "256", "10", "4", "8", "1", "60000", "0"],
    "long": ["8", "256", "16", "1", "8", "1", "60000", "0"],
    "control": ["8", "256", "10", "4", "8", "1", "60000", "1"],
}

RE_RS = re.compile(r"\[t2rs\] region=(-?\d+) round=(-?\d+) alloc=(-?\d+) live=(-?\d+) thr=(-?\d+) new=(-?\d+)")
RE_ROUND = re.compile(r"\[t2round\] n=(\d+) .*? work=(\d+) pops=(\d+)")
RE_GRP = re.compile(r"\[t2grp\] region=(-?\d+) round=(-?\d+) gid=(-?\d+) objects=(-?\d+) registered=(-?\d+) open=(\d)")
RE_OPEN = re.compile(r"\[t2open\] n=(\d+)")

SLOTS = 4
# Round-2 read units: one object-level mark reads all four slots of every
# object; one certificate build walks the group once (four reads per member);
# one store pays the deletion and insertion barrier (two reads).
READS_PER_OBJECT = 4
READS_PER_STORE = 2


def run_config(name, exe, logdir):
    args = CONFIGS[name]
    out = os.path.join(logdir, name + ".out")
    err = os.path.join(logdir, name + ".err")
    with open(out, "wb") as fo, open(err, "wb") as fe:
        rc = subprocess.call([exe] + args, stdout=fo, stderr=fe)
    if rc != 0:
        sys.exit("config %s exited %d" % (name, rc))
    with open(err, "rb") as f:
        return f.read().decode("utf-8", "replace")


class Graph:
    """Application-side view: objects, their slot targets, roots, groups."""

    def __init__(self):
        self.gid_of = {}
        self.slot = {}
        self.roots = {}
        self.group_phase = {}
        self.group_dead = {}
        self.group_dead_round = {}
        self.group_entry = {}
        self.hot_stores = collections.Counter()
        self.seal_round = {}
        self.cur_round = -1
        self.round_open = False

    def alloc(self, oid, gid):
        self.gid_of[oid] = gid
        self.slot[oid] = [None] * SLOTS

    def store(self, oid, slot, target):
        self.slot[oid][slot] = target if target >= 0 else None
        if slot >= 2:
            gid = self.gid_of.get(oid, 0)
            cert = self.seal_round.get(gid)
            if gid and cert is not None and self.cur_round >= cert:
                self.hot_stores[gid] += 1

    def reachable_gids(self):
        seen = set()
        gids = set()
        stack = [v for v in self.roots.values() if v is not None]
        while stack:
            oid = stack.pop()
            if oid in seen or oid not in self.slot:
                continue
            seen.add(oid)
            gid = self.gid_of.get(oid, 0)
            if gid:
                gids.add(gid)
            for t in self.slot[oid]:
                if t is not None and t not in seen:
                    stack.append(t)
        return gids


def parse(text):
    """One pass over the interleaved trace, aligned round by round."""
    g = Graph()
    rounds = collections.OrderedDict()
    cur = None
    open_rounds = set()
    groups_measured = collections.defaultdict(dict)
    phase = -1
    checkpoints = 0
    last_completed = 0
    for line in text.splitlines():
        if line.startswith("G "):
            _, gid, ph = line.split()
            g.group_phase[int(gid)] = int(ph)
            phase = int(ph)
        elif line.startswith("A "):
            _, oid, gid = line.split()
            g.alloc(int(oid), int(gid))
        elif line.startswith("W "):
            _, oid, slot, target = line.split()
            g.store(int(oid), int(slot), int(target))
        elif line.startswith("R "):
            _, root, oid = line.split()
            g.roots[int(root)] = None if int(oid) < 0 else int(oid)
        elif line.startswith("X "):
            _, gid, ph = line.split()
            g.group_dead[int(gid)] = int(ph)
            g.group_dead_round[int(gid)] = max(rounds) if rounds else 0
            phase = int(ph)
        elif line.startswith("S "):
            _, gid = line.split()
            gid = int(gid)
            # A certificate built while a round is open becomes usable in the next
            # round: the marker never switches half way through one round.
            g.seal_round[gid] = (g.cur_round + 1) if g.round_open else (last_completed + 1)
        elif line.startswith("C "):
            _, ph = line.split()
            phase = int(ph)
            checkpoints += 1
        elif line.startswith("TG "):
            pass
        else:
            m = RE_RS.search(line)
            if m:
                region, rnd, alloc = int(m.group(1)), int(m.group(2)), int(m.group(3))
                cur = {"region": region, "round": rnd, "alloc": alloc, "pops": 0, "work": 0,
                       "phase": phase, "checkpoints": checkpoints,
                       "inferred": g.reachable_gids(), "measured": {},
                       "roots": {k: v for k, v in g.roots.items() if v is not None}}
                rounds[rnd] = cur
                g.cur_round = rnd
                g.round_open = True
                continue
            m = RE_ROUND.search(line)
            if m and cur is not None:
                cur["pops"] = int(m.group(3))
                cur["work"] = int(m.group(2))
                g.cur_round = int(m.group(1))
                g.round_open = False
                last_completed = max(last_completed, int(m.group(1)))
                continue
            m = RE_GRP.search(line)
            if m:
                region, rnd, gid, objects = (int(m.group(1)), int(m.group(2)),
                                             int(m.group(3)), int(m.group(4)))
                r = rounds.get(rnd)
                if r is None:
                    continue
                r["measured"][gid] = objects
                groups_measured[gid][rnd] = objects
                if int(m.group(6)):
                    open_rounds.add(rnd)
                continue
            m = RE_OPEN.search(line)
            if m:
                open_rounds.add(int(m.group(1)))
    return g, rounds, groups_measured, open_rounds


def price(name, g, rounds, groups_measured, open_rounds):
    region_of = {}
    for r in rounds.values():
        for gid in r["measured"]:
            region_of.setdefault(gid, r["region"])
    rows = []
    rnd_ids = sorted(rounds)
    for gid in sorted(g.group_phase):
        visits = groups_measured.get(gid, {})
        marked_rounds = sorted(r for r, n in visits.items() if n > 0)
        total_visits = sum(visits[r] for r in marked_rounds)
        # Rounds before the certificate exists (the marker saw the group while it was
        # still being built) are paid at object level and must not be booked as savings.
        cert = g.seal_round.get(gid)
        eligible = [r for r in marked_rounds if cert is not None and r >= cert]
        ineligible = [r for r in marked_rounds if r not in eligible]
        nodes = sum(1 for oid, gg in g.gid_of.items() if gg == gid)
        build = READS_PER_OBJECT * nodes
        object_reads = READS_PER_OBJECT * sum(visits[r] for r in eligible)
        ineligible_reads = READS_PER_OBJECT * sum(visits[r] for r in ineligible)
        quotient = len(eligible)
        stores = g.hot_stores.get(gid, 0)
        boundary = READS_PER_STORE * stores
        net = object_reads - quotient - build - boundary
        avg = object_reads / len(eligible) if eligible else 0.0
        breakeven = math.ceil((build + boundary) / (avg - quotient / max(1, len(eligible)))) if eligible and avg > 1 else 0
        rows.append({
            "config": name, "gid": gid, "region": region_of.get(gid, 0), "nodes": nodes,
            "born_phase": g.group_phase.get(gid, -1),
            "died_phase": g.group_dead.get(gid, -1),
            "died_round": g.group_dead_round.get(gid, -1),
            "first_round": marked_rounds[0] if marked_rounds else -1,
            "last_round": marked_rounds[-1] if marked_rounds else -1,
            "rounds_marked": len(marked_rounds),
            "eligible_rounds": len(eligible),
            "ineligible_marked_rounds": len(ineligible),
            "cert_from_round": cert if cert is not None else -1,
            "objects_visited": total_visits,
            "build_reads": build, "object_reads": object_reads,
            "ineligible_object_reads": ineligible_reads,
            "quotient_reads": quotient, "boundary_stores": stores,
            "boundary_reads": boundary, "net_units": net,
            "breakeven_rounds": breakeven,
        })
    return rows


def replay(name, rounds, g):
    """Per-round inferred vs measured alignment, one row per T2 round."""
    rows = []
    inferred_only = 0
    measured_only = 0
    for rnd in sorted(rounds):
        r = rounds[rnd]
        inf = set(r["inferred"])
        meas = set(k for k, v in r["measured"].items() if v > 0)
        only_inf = sorted(inf - meas)
        only_meas = sorted(meas - inf)
        inferred_only += len(only_inf)
        measured_only += len(only_meas)
        rows.append({
            "config": name, "region": r["region"], "round": rnd,
            "phase": r["phase"], "checkpoints": r["checkpoints"],
            "alloc": r["alloc"], "pops": r["pops"],
            "inferred_gids": " ".join(str(x) for x in sorted(inf)),
            "measured_gids": " ".join(str(x) for x in sorted(meas)),
            "inferred_only": " ".join(str(x) for x in only_inf),
            "measured_only": " ".join(str(x) for x in only_meas),
            "objects_marked": sum(r["measured"].values()),
            "unfinished": 1 if r["pops"] == 0 else 0,
        })
    return rows, inferred_only, measured_only


def write_csv(path, rows, fields):
    with open(path, "w") as f:
        f.write(",".join(fields) + "\n")
        for row in rows:
            f.write(",".join(str(row.get(k, "")) for k in fields) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--keep", action="store_true")
    opts = ap.parse_args()
    os.makedirs(RESULTS, exist_ok=True)
    if not opts.skip_build:
        shutil.rmtree(BUILD, ignore_errors=True)
    os.makedirs(BUILD, exist_ok=True)
    extc = os.path.join(ROOT, "build", "extc")
    cc = os.environ.get("CC", "cc")
    group_rows = []
    round_rows = []
    summary_rows = []
    for name, args in CONFIGS.items():
        cfile = os.path.join(BUILD, name + ".c")
        exe = os.path.join(BUILD, name)
        if not opts.skip_build or not os.path.exists(exe):
            subprocess.check_call([extc, "-w", "--no-line-map", "-o", cfile, SRC])
            subprocess.check_call([cc, "-std=c11", "-fwrapv", "-O1", "-pthread",
                                   "-DEXTC_RC_TRACE=1", "-o", exe, cfile])
        text = run_config(name, exe, BUILD)
        with gzip.open(os.path.join(RESULTS, "t2_reuse_%s.log.gz" % name), "wb") as f:
            f.write(text.encode())
        g, rounds, groups_measured, open_rounds = parse(text)
        rows = price(name, g, rounds, groups_measured, open_rounds)
        group_rows.extend(rows)
        rrows, inf_only, meas_only = replay(name, rounds, g)
        round_rows.extend(rrows)
        profitable = [r for r in rows if r["net_units"] > 0]
        total_object = sum(r["object_reads"] for r in rows)
        total_pops = sum(r["pops"] for r in rounds.values())
        summary_rows.append({
            "config": name,
            "groups": len(rows),
            "profitable_groups": len(profitable),
            "unprofitable_groups": len(rows) - len(profitable),
            "rounds": len(rounds),
            "open_rounds": sum(1 for r in rounds.values() if r["pops"] == 0),
            "avg_rounds_marked": round(sum(r["rounds_marked"] for r in rows) / max(1, len(rows)), 2),
            "max_rounds_marked": max((r["rounds_marked"] for r in rows), default=0),
            "total_build": sum(r["build_reads"] for r in rows),
            "total_object": total_object,
            "total_quotient": sum(r["quotient_reads"] for r in rows),
            "total_boundary": sum(r["boundary_reads"] for r in rows),
            "total_net": sum(r["net_units"] for r in rows),
            "object_work_share": round(total_object / (READS_PER_OBJECT * total_pops), 4) if total_pops else 0.0,
            "total_runtime_work": sum(r["work"] for r in rounds.values()),
            "inferred_only_gids": inf_only,
            "measured_only_gids": meas_only,
            "eligible_rounds_total": sum(r["eligible_rounds"] for r in rows),
            "ineligible_rounds_total": sum(r["ineligible_marked_rounds"] for r in rows),
            "ineligible_object_reads": sum(r["ineligible_object_reads"] for r in rows),
        })
        print("[reuse] %-8s rounds=%d groups=%d profitable=%d share=%.3f inferred-only=%d measured-only=%d"
              % (name, len(rounds), len(rows), len(profitable),
                 summary_rows[-1]["object_work_share"], inf_only, meas_only))
    write_csv(os.path.join(RESULTS, "reuse_groups.csv"), group_rows, [
        "config", "gid", "region", "nodes", "born_phase", "died_phase", "died_round", "first_round",
        "last_round", "rounds_marked", "eligible_rounds", "ineligible_marked_rounds",
        "cert_from_round", "objects_visited", "build_reads",
        "object_reads", "ineligible_object_reads", "quotient_reads", "boundary_stores",
        "boundary_reads", "net_units", "breakeven_rounds"])
    write_csv(os.path.join(RESULTS, "reuse_rounds.csv"), round_rows, [
        "config", "region", "round", "phase", "checkpoints", "alloc", "pops", "inferred_gids",
        "measured_gids", "inferred_only", "measured_only", "objects_marked", "unfinished"])
    write_csv(os.path.join(RESULTS, "reuse_summary.csv"), summary_rows, [
        "config", "groups", "profitable_groups", "unprofitable_groups", "rounds",
        "open_rounds", "avg_rounds_marked", "max_rounds_marked", "total_build",
        "total_object", "total_quotient", "total_boundary", "total_net",
        "object_work_share", "total_runtime_work", "inferred_only_gids", "measured_only_gids",
        "eligible_rounds_total", "ineligible_rounds_total", "ineligible_object_reads"])
    if not opts.keep:
        shutil.rmtree(BUILD, ignore_errors=True)


if __name__ == "__main__":
    main()
