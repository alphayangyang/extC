#!/usr/bin/env python3
"""Snapshot / event replay prototype for group tracing (single thread, finite heap).

The heap is built from an event log: alloc (object id, byte size, group), slot (slot id,
target object id), root (name, object id) and checkpoint (an oracle point). Group membership
and each group's entry set are the manual certificate. At every checkpoint two strategies run:

  exact   object-level tracing over the whole heap: read every slot of every live object,
          starting at the root slots (root-slot reads are counted for both arms).
  group   group tracing: retain a whole group when the quotient graph reaches it; the quotient
          marking may read only root slots and the boundary slots of a group (slots whose
          target lies in another group), never an interior slot.

A certificate for group G with entry set E says, for EVERY declared entry e of G:
  (C1) every actual target of a root slot, and of a cross-group in-edge slot into G, is in E;
  (C2) from e, following only intra-group slots, one reaches the source object of every
       non-empty cross-group out-edge of G;
  (C3) the bytes reached from e that way are at least beta * (bytes of G).
Deleting the old "every declared entry must have a live in-edge right now" rule is sound
because the certificate is about what each entry covers, not about which entries the roots
happen to use at this instant. A group with a second entry that is not currently entered is
legal; a group with a second entry that reaches too little is not.

Searching each entry on its own is what makes (C2)/(C3) a statement about every entry: the
old validator searched from all entries at once, so a dead 999-byte entry borrowed reachability
from a live 1-byte entry and the group was accepted at beta = 1 while only 2 bytes were live.
The counterexample is a regression test (see --selftest-bug); the fixed validator rejects it and
falls back to exact tracing.

Units: one slot read. Quotient-marking reads, certificate-verification reads (summed over
entries), one-time certificate-build reads, boundary-index maintenance and exact-tracing reads
are counted separately. These are work units in a replay, not a runtime speedup, and a
full-collection retention ratio is not an online peak.
"""
import csv
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXP = os.path.dirname(HERE)
RESULTS = os.path.join(EXP, "results")


class Group:
    def __init__(self, gid, entries):
        self.gid = gid
        self.entries = set(entries)


class Heap:
    def __init__(self):
        self.objs = {}
        self.roots = {}
        self.groups = {}
        self.out_edges = {}
        self.in_edges = {}
        self.obj_out = {}
        self.maintenance_events = 0

    def add_group(self, gid, entries):
        self.groups[gid] = Group(gid, entries)

    def alloc(self, oid, size, gid):
        assert oid not in self.objs, oid
        assert gid in self.groups, gid
        self.objs[oid] = {"size": size, "group": gid, "slots": {}}
        self.obj_out.setdefault(gid, {}).setdefault(oid, set())

    def _index(self, g, slotid, tg):
        self.out_edges.setdefault(g, {})[slotid] = tg
        self.in_edges.setdefault(tg, {})[slotid] = g
        oid = int(slotid.split(":")[0])
        self.obj_out.setdefault(g, {}).setdefault(oid, set()).add(slotid)

    def _unindex(self, g, slotid, tg):
        self.out_edges.get(g, {}).pop(slotid, None)
        self.in_edges.get(tg, {}).pop(slotid, None)
        oid = int(slotid.split(":")[0])
        self.obj_out.setdefault(g, {}).get(oid, set()).discard(slotid)

    def slot(self, slotid, target):
        oid = int(slotid.split(":")[0])
        o = self.objs[oid]
        g = o["group"]
        old = o["slots"].get(slotid)
        old_g = self.objs[old]["group"] if old is not None else None
        new_g = self.objs[target]["group"] if target is not None else None
        o["slots"][slotid] = target
        old_cross = old_g is not None and old_g != g
        new_cross = new_g is not None and new_g != g
        if old_cross == new_cross:
            if old_cross and old_g != new_g:
                self._unindex(g, slotid, old_g)
                self._index(g, slotid, new_g)
                self.maintenance_events += 1
            return
        if old_cross:
            self._unindex(g, slotid, old_g)
        else:
            self._index(g, slotid, new_g)
        self.maintenance_events += 1

    def root(self, name, oid):
        self.roots[name] = oid

    # ---- strategies ----
    def exact(self):
        """Object-level tracing: every slot of every live object, plus the root slots."""
        live = set()
        roots = [o for o in self.roots.values() if o is not None]
        reads = len(roots)
        live.update(roots)
        stack = list(roots)
        while stack:
            oid = stack.pop()
            for t in list(self.objs[oid]["slots"].values()):
                reads += 1
                if t is not None and t not in live:
                    live.add(t)
                    stack.append(t)
        return live, reads

    def _members(self, gid):
        return [o for o, d in self.objs.items() if d["group"] == gid]

    def _exit_sources(self, gid, objs):
        """Members whose out-edge leaves the group: known from the boundary index, not by reading."""
        exits = set()
        for oid in objs:
            for t in self.objs[oid]["slots"].values():
                if t is not None and self.objs[t]["group"] != gid:
                    exits.add(oid)
        return exits

    def cert_build_reads(self):
        """One-time cost of establishing the certificates: one pass over every group's slots,
        plus the root slots and the cross-group in-edge slots that C1 must check."""
        reads = 0
        for gid in self.groups:
            for oid in self._members(gid):
                reads += len(self.objs[oid]["slots"])
        reads += len([o for o in self.roots.values() if o is not None])
        reads += sum(len(v) for v in self.in_edges.values())
        return reads

    def old_verify_group(self, gid, beta):
        """The validator before the per-entry fix: all entries searched together, plus the old
        rule that every declared entry must be entered by a live in-edge or root right now."""
        bn, bd = beta
        g = self.groups[gid]
        objs = self._members(gid)
        gbytes = sum(self.objs[o]["size"] for o in objs)
        reads = 0
        for t in self.roots.values():
            if t is not None and t in objs:
                reads += 1
                if t not in g.entries:
                    return False, "root target %s is not an entry" % t, reads, 0
        for slotid in list(self.in_edges.get(gid, {})):
            src = int(slotid.split(":")[0])
            t = self.objs[src]["slots"].get(slotid)
            reads += 1
            if t is None or t not in g.entries:
                return False, "in-edge target %s is not an entry" % t, reads, 0
        entered = set()
        for t in self.roots.values():
            if t is not None and t in g.entries:
                entered.add(t)
        for slotid in list(self.in_edges.get(gid, {})):
            src = int(slotid.split(":")[0])
            t = self.objs[src]["slots"].get(slotid)
            if t is not None:
                entered.add(t)
        for e in sorted(g.entries):
            if e not in entered:
                return False, "entry %s is never actually entered by a live in-edge or root" % e, reads, 0
        reach = set(e for e in g.entries if e in self.objs and self.objs[e]["group"] == gid)
        stack = list(reach)
        while stack:
            oid = stack.pop()
            for t in self.objs[oid]["slots"].values():
                if t is None or self.objs[t]["group"] != gid:
                    continue
                reads += 1
                if t not in reach:
                    reach.add(t)
                    stack.append(t)
        for oid in objs:
            for slotid, t in self.objs[oid]["slots"].items():
                if t is not None and self.objs[t]["group"] != gid and oid not in reach:
                    return False, "exit source %s (slot %s) is unreachable from entries" % (oid, slotid), reads, 0
        rbytes = sum(self.objs[o]["size"] for o in reach)
        if bd * rbytes < bn * gbytes:
            return False, "reachable bytes %d < %d/%d of group bytes %d" % (rbytes, bn, bd, gbytes), reads, rbytes
        return True, "", reads, rbytes

    def verify_group(self, gid, beta):
        """Per-entry certificate check: every declared entry must reach all exit sources and
        beta of the group's bytes on its own. Returns (ok, reason, reads, union_bytes)."""
        bn, bd = beta
        g = self.groups[gid]
        objs = self._members(gid)
        gbytes = sum(self.objs[o]["size"] for o in objs)
        reads = 0
        for t in self.roots.values():
            if t is not None and t in objs:
                reads += 1
                if t not in g.entries:
                    return False, "root target %s is not an entry" % t, reads, 0
        for slotid in list(self.in_edges.get(gid, {})):
            src = int(slotid.split(":")[0])
            t = self.objs[src]["slots"].get(slotid)
            reads += 1
            if t is None or t not in g.entries:
                return False, "in-edge target %s is not an entry" % t, reads, 0
        exits = self._exit_sources(gid, objs)
        union = set()
        for e in sorted(g.entries):
            if e not in self.objs or self.objs[e]["group"] != gid:
                return False, "declared entry %s is not a member" % e, reads, 0
            reach = {e}
            stack = [e]
            while stack:
                oid = stack.pop()
                for t in self.objs[oid]["slots"].values():
                    reads += 1
                    if t is None or self.objs[t]["group"] != gid:
                        continue
                    if t not in reach:
                        reach.add(t)
                        stack.append(t)
            union |= reach
            missing = exits - reach
            if missing:
                return False, "entry %s reaches only %d of %d group objects and misses exit source(s) %s" % (
                    e, len(reach), len(objs), ",".join(str(x) for x in sorted(missing))), reads, 0
            rbytes = sum(self.objs[o]["size"] for o in reach)
            if bd * rbytes < bn * gbytes:
                return False, "from entry %s reachable bytes %d < %d/%d of group bytes %d" % (
                    e, rbytes, bn, bd, gbytes), reads, rbytes
        ub = sum(self.objs[o]["size"] for o in union)
        return True, "", reads, ub

    def mark_groups(self, beta, fallback):
        """Quotient marking: root slots and boundary slots only, then per-group verification.

        fallback is the exact live set, returned instead of the retained set when any
        certificate on a marked group fails to verify."""
        roots_read = 0
        boundary_read = 0
        verify_read = 0
        seen = set()
        stack = []
        for name, t in self.roots.items():
            if t is None:
                continue
            roots_read += 1
            g = self.objs[t]["group"]
            if g not in seen:
                seen.add(g)
                stack.append(g)
        while stack:
            g = stack.pop()
            for slotid, tg in list(self.out_edges.get(g, {}).items()):
                boundary_read += 1
                if tg not in seen:
                    seen.add(tg)
                    stack.append(tg)
        retained = set()
        for gid in seen:
            for oid in self._members(gid):
                retained.add(oid)
        rejected = []
        fallback_used = 0
        verify_calls = 0
        for gid in sorted(seen):
            ok, reason, reads, rb = self.verify_group(gid, beta)
            verify_calls += 1
            verify_read += reads
            if not ok:
                rejected.append({"group": gid, "reason": reason})
        if rejected:
            fallback_used = 1
            retained = set(fallback)
        return retained, {
            "groups_marked": len(seen), "root_reads": roots_read,
            "boundary_reads": boundary_read, "verify_reads": verify_read,
            "verify_calls": verify_calls,
            "maintenance_events": self.maintenance_events,
            "rejected": rejected, "fallback": fallback_used,
            "boundary_entries": sum(len(v) for v in self.out_edges.values()),
            "cert_build_reads": self.cert_build_reads(),
        }


def apply_event(heap, ev):
    t = ev["t"]
    if t == "alloc":
        heap.alloc(ev["id"], ev["size"], ev["group"])
    elif t == "slot":
        heap.slot(ev["slot"], ev.get("target"))
    elif t == "root":
        heap.root(ev["name"], ev.get("obj"))
    elif t == "group":
        heap.add_group(ev["gid"], ev["entries"])
    elif t == "checkpoint":
        pass
    else:
        raise ValueError("bad event %r" % ev)

# ===================== shapes =====================

def allocs(ids, size, gid):
    return [{"t": "alloc", "id": i, "size": size, "group": gid} for i in ids]


def chain(ids, slot=":1"):
    return [{"t": "slot", "slot": "%d%s" % (a, slot), "target": b} for a, b in zip(ids, ids[1:])]


def cp(name):
    return {"t": "checkpoint", "name": name}


def shape_skeleton_mut(seed):
    """A fixed skeleton plus high-frequency mutable intra-group edges."""
    rng = random.Random(seed)
    ev = [{"t": "group", "gid": 0, "entries": [0]},
          {"t": "group", "gid": 1, "entries": [1000]}]
    ev += allocs(range(0, 100), 100, 0)
    ev += allocs(range(1000, 1050), 400, 1)
    ev += chain(list(range(0, 100)))
    ev += [{"t": "slot", "slot": "99:1", "target": 1000}]
    ev += chain(list(range(1000, 1050)))
    ev += [{"t": "slot", "slot": "%d:2" % i, "target": rng.randrange(0, 100)} for i in range(100)]
    ev += [{"t": "root", "name": "r0", "obj": 0}, cp("build")]
    for r in range(6):
        for _ in range(40):
            i = rng.randrange(0, 100)
            ev.append({"t": "slot", "slot": "%d:2" % i, "target": rng.randrange(0, 100)})
        ev.append(cp("churn%d" % r))
    return "skeleton_mut", ev


def shape_dead_inside(seed):
    """10 percent dead bytes inside a group whose certificate binding is tight."""
    ev = [{"t": "group", "gid": 0, "entries": [0]}]
    ev += allocs(range(0, 10), 100, 0)
    ev += chain(list(range(0, 9)))          # 9 objects reachable, object 9 dead
    ev += [{"t": "root", "name": "r0", "obj": 0}, cp("tight")]
    return "dead_inside", ev


def shape_unreachable_exit(seed):
    """An unreachable member whose exit points at a large subgraph."""
    ev = [{"t": "group", "gid": 0, "entries": [0]},
          {"t": "group", "gid": 1, "entries": [1000]}]
    ev += allocs(range(0, 10), 100, 0)
    ev += chain(list(range(0, 9)))
    ev += allocs(range(1000, 1100), 100, 1)
    ev += chain(list(range(1000, 1100)))
    ev += [{"t": "slot", "slot": "9:1", "target": 1000}]
    ev += [{"t": "root", "name": "r0", "obj": 0}, cp("dead-exit")]
    return "unreachable_exit", ev


def shape_second_entry_dead(seed):
    """A second entry that reaches only a dead corner."""
    ev = [{"t": "group", "gid": 0, "entries": [0, 5]}]
    ev += allocs(range(0, 10), 100, 0)
    ev += chain(list(range(0, 9)))
    ev += [{"t": "slot", "slot": "5:2", "target": 9}]
    ev += [{"t": "root", "name": "r0", "obj": 0},
           {"t": "root", "name": "r1", "obj": 5}, cp("corner")]
    return "second_entry_dead", ev


def shape_root_holds_member(seed):
    """A root holds a group member that the entry set does not name."""
    ev = [{"t": "group", "gid": 0, "entries": [0]}]
    ev += allocs(range(0, 10), 100, 0)
    ev += chain(list(range(0, 10)))
    ev += [{"t": "root", "name": "r0", "obj": 0},
           {"t": "root", "name": "r1", "obj": 5}, cp("bad-entry")]
    return "root_holds_member", ev


def shape_parallel_slots(seed):
    """Two slots to one target, one cleared; then a retarget to a non-entry."""
    ev = [{"t": "group", "gid": 0, "entries": [0]},
          {"t": "group", "gid": 1, "entries": [1000]}]
    ev += allocs(range(0, 4), 100, 0)
    ev += chain(list(range(0, 4)))
    ev += allocs(range(1000, 1003), 100, 1)
    ev += chain(list(range(1000, 1003)))
    ev += [{"t": "slot", "slot": "1:2", "target": 1000},
           {"t": "slot", "slot": "2:2", "target": 1000}]
    ev += [{"t": "root", "name": "r0", "obj": 0}, cp("two-slots")]
    ev += [{"t": "slot", "slot": "2:2", "target": None}, cp("one-cleared")]
    ev += [{"t": "slot", "slot": "1:2", "target": None}, {"t": "slot", "slot": "2:2", "target": 1000}, cp("swapped")]
    return "parallel_slots", ev


def shape_counterexample(seed):
    """The validator bug: a 1-byte live core points at entry a (1 byte) while a dead outside
    object points at entry b (999 bytes). Searching from all entries at once accepts beta = 1
    (1000/1000 bytes) although only 2 bytes are live; per-entry searches must reject it."""
    ev = [{"t": "group", "gid": 0, "entries": [1, 2]},
          {"t": "group", "gid": 1, "entries": [0]}]
    ev += allocs([0], 1, 1)            # the root-held core, outside the group
    ev += allocs([1000], 8, 1)         # the dead object, outside the group
    ev += allocs([1], 1, 0)            # entry a
    ev += allocs([2], 999, 0)          # entry b
    ev += [{"t": "slot", "slot": "0:1", "target": 1},
           {"t": "slot", "slot": "1000:1", "target": 2},
           {"t": "root", "name": "r0", "obj": 0}, cp("dead-in-edge")]
    return "counterexample", ev


def shape_entry_switch(seed):
    """Two entries, both rooted at build; then the strong root is dropped and only the weaker
    entry stays reachable, while the strong entry keeps a dead cross-group in-edge. The old
    validator keeps accepting beta = 1; the per-entry validator rejects it and falls back."""
    ev = [{"t": "group", "gid": 0, "entries": [0, 5]},
          {"t": "group", "gid": 1, "entries": [1000]}]
    ev += allocs(range(0, 5), 100, 0)
    ev += allocs([5], 50, 0)          # the weak entry itself: group bytes 550
    ev += allocs([1000], 8, 1)
    ev += chain([0, 1, 2, 3, 4])
    ev += [{"t": "slot", "slot": "5:1", "target": 0}]   # entry 5 reaches the shared chain
    ev += [{"t": "slot", "slot": "1000:1", "target": 5}]   # dead cross-group in-edge: keeps the old C1b happy
    ev += [{"t": "root", "name": "r0", "obj": 0},
           {"t": "root", "name": "r1", "obj": 5}, cp("both-rooted")]
    ev += [{"t": "root", "name": "r1", "obj": None}, cp("weak-entry-only")]
    return "entry_switch", ev


SHAPES = [shape_skeleton_mut, shape_dead_inside, shape_unreachable_exit,
          shape_second_entry_dead, shape_root_holds_member, shape_parallel_slots,
          shape_counterexample, shape_entry_switch]


def run_shape(builder, seed, writer, failures):
    name, events = builder(seed)
    heap = Heap()
    rows = []
    cert_reads = None
    for ev in events:
        if ev["t"] != "checkpoint":
            apply_event(heap, ev)
            continue
        if cert_reads is None:
            cert_reads = heap.cert_build_reads()
        live, exact_reads = heap.exact()
        live_bytes = sum(heap.objs[o]["size"] for o in live)
        for beta in [(1, 1), (9, 10)]:
            retained, st = heap.mark_groups(beta, live)
            retained_bytes = sum(heap.objs[o]["size"] for o in retained)
            bn, bd = beta
            tag = "%d/%d" % (bn, bd)
            no_live_retained = 1 if (live_bytes == 0 and retained_bytes > 0) else 0
            calls = st["verify_calls"]
            row = {
                "shape": name, "checkpoint": ev["name"], "beta": tag,
                "live_objects": len(live), "live_bytes": live_bytes,
                "retained_objects": len(retained), "retained_bytes": retained_bytes,
                "groups_marked": st["groups_marked"], "fallback": st["fallback"],
                "rejected": "; ".join("g%d: %s" % (r["group"], r["reason"]) for r in st["rejected"]),
                "root_reads": st["root_reads"], "boundary_reads": st["boundary_reads"],
                "verify_reads": st["verify_reads"], "exact_reads": exact_reads,
                "verify_calls": calls,
                "verify_reads_per_call": "%.1f" % (float(st["verify_reads"]) / calls if calls else 0.0),
                "cert_build_reads": cert_reads,
                "maintenance_events": st["maintenance_events"],
                "boundary_entries": st["boundary_entries"],
                "no_live_retained": no_live_retained,
            }
            rows.append(row)
            writer.writerow(row)
            if not set(live) <= set(retained):
                failures.append("%s/%s beta %s: quotient lost %d live objects" % (
                    name, ev["name"], tag, len(set(live) - set(retained))))
            if bn * retained_bytes > bd * live_bytes:
                failures.append("%s/%s beta %s: %d/%d * retained %d > live %d" % (
                    name, ev["name"], tag, bn, bd, retained_bytes, live_bytes))
            if live_bytes == 0 and retained_bytes > 0 and st["fallback"] == 0:
                failures.append("%s/%s beta %s: retained %d bytes while nothing is live" % (
                    name, ev["name"], tag, retained_bytes))
    return name, rows


def selftest_bug():
    """Reproduce the old validator bug and prove the fix: the old code accepts, the new code
    rejects, and the rejection falls back to exactly the object-level live set."""
    cases = [(shape_counterexample, "dead-in-edge"), (shape_entry_switch, "weak-entry-only")]
    bad = 0
    for builder, stop in cases:
        name, events = builder(1)
        heap = Heap()
        for ev in events:
            if ev["t"] == "checkpoint":
                if ev["name"] == stop:
                    break
                continue
            apply_event(heap, ev)
        live, _ = heap.exact()
        ok_old, why_old, _, _ = heap.old_verify_group(0, (1, 1))
        ok_new, why_new, _, _ = heap.verify_group(0, (1, 1))
        retained, st = heap.mark_groups((1, 1), live)
        good = ok_old and not ok_new and st["fallback"] == 1 and retained == live
        print("%-16s old_accepts=%d new_accepts=%d fallback=%d exact_match=%d live=%d bytes" % (
            name, int(ok_old), int(ok_new), st["fallback"], int(retained == live),
            sum(heap.objs[o]["size"] for o in live)))
        if not good:
            bad += 1
            print("  expected old accept, new reject, fallback == exact; new reason: %s" % (why_new or "none"))
    if bad:
        print("SELFTEST FAILED: %d case(s)" % bad)
        return 1
    print("selftest ok: the old validator accepts both counterexamples, the fixed one rejects them and falls back to exact")
    return 0


def main():
    out = os.path.join(RESULTS, "replay.csv")
    seed = 20261206
    args = sys.argv[1:]
    if "--selftest-bug" in args:
        return selftest_bug()
    if "--out" in args:
        out = args[args.index("--out") + 1]
    if "--seed" in args:
        seed = int(args[args.index("--seed") + 1])
    os.makedirs(os.path.dirname(out), exist_ok=True)
    failures = []
    allrows = []
    for builder in SHAPES:
        name, rows = run_shape(builder, seed, DictWriterSink(allrows), failures)
        print("%-20s checkpoints=%-2d rows=%-2d" % (name, len(rows) // 2, len(rows)))
    fields = sorted({k for r in allrows for k in r})
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        for r in allrows:
            w.writerow(r)
    print("wrote", out)
    if failures:
        print("FAILURES %d" % len(failures))
        for m in failures[:20]:
            print(" ", m)
        return 1
    return 0


class DictWriterSink:
    def __init__(self, rows):
        self.rows = rows

    def writerow(self, row):
        self.rows.append(row)


if __name__ == "__main__":
    sys.exit(main())