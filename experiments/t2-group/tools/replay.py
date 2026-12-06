#!/usr/bin/env python3
"""Snapshot / event replay prototype for group tracing (single thread, finite heap).

The heap is built from an event log: alloc (object id, byte size, group), slot (slot id,
target object id), root (name, object id) and checkpoint (an oracle point). Group membership
and each group's entry set are the manual certificate. At every checkpoint two strategies run:

  exact   object-level tracing over the whole heap: read every slot of every live object.
  group   group tracing: retain a whole group when the quotient graph reaches it; the quotient
          marking may read only root slots and the boundary slots of a group (slots whose
          target lies in another group), never an interior slot.

A certificate for group G with entry set E says:
  (C1) every actual target of a root slot, and of a cross-group in-edge slot into G, is in E;
  (C2) from E, following only intra-group slots, one reaches the source object of every
       non-empty cross-group out-edge of G;
  (C3) the bytes reached that way are at least beta * (bytes of G).
The certificate is verified over the whole group with its own read counter. If it fails, the
checkpoint falls back to exact tracing for that group and the rejection is recorded.

Units: one slot read. Marking reads, certificate-verification reads and exact-tracing reads are
counted separately; maintenance counts every write that changes a slot's target group. These
are work units in a replay, not a runtime speedup, and a full-collection retention ratio is
not an online peak.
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
        live = set()
        stack = [o for o in self.roots.values() if o is not None]
        live.update(stack)
        reads = 0
        while stack:
            oid = stack.pop()
            for t in list(self.objs[oid]["slots"].values()):
                reads += 1
                if t is not None and t not in live:
                    live.add(t)
                    stack.append(t)
        return live, reads

    def verify_group(self, gid, beta):
        bn, bd = beta
        g = self.groups[gid]
        objs = [o for o, d in self.objs.items() if d["group"] == gid]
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
            for oid, d in self.objs.items():
                if d["group"] == gid:
                    retained.add(oid)
        rejected = []
        fallback_used = 0
        for gid in sorted(seen):
            ok, reason, reads, rb = self.verify_group(gid, beta)
            verify_read += reads
            if not ok:
                rejected.append({"group": gid, "reason": reason})
        if rejected:
            fallback_used = 1
            retained = set(fallback)
        return retained, {
            "groups_marked": len(seen), "root_reads": roots_read,
            "boundary_reads": boundary_read, "verify_reads": verify_read,
            "maintenance_events": self.maintenance_events,
            "rejected": rejected, "fallback": fallback_used,
            "boundary_entries": sum(len(v) for v in self.out_edges.values()),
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


SHAPES = [shape_skeleton_mut, shape_dead_inside, shape_unreachable_exit,
          shape_second_entry_dead, shape_root_holds_member, shape_parallel_slots]


def run_shape(builder, seed, writer, failures):
    name, events = builder(seed)
    heap = Heap()
    rows = []
    for ev in events:
        if ev["t"] != "checkpoint":
            apply_event(heap, ev)
            continue
        live, exact_reads = heap.exact()
        live_bytes = sum(heap.objs[o]["size"] for o in live)
        for beta in [(1, 1), (9, 10)]:
            retained, st = heap.mark_groups(beta, live)
            retained_bytes = sum(heap.objs[o]["size"] for o in retained)
            bn, bd = beta
            tag = "%d/%d" % (bn, bd)
            no_live_retained = 1 if (live_bytes == 0 and retained_bytes > 0) else 0
            row = {
                "shape": name, "checkpoint": ev["name"], "beta": tag,
                "live_objects": len(live), "live_bytes": live_bytes,
                "retained_objects": len(retained), "retained_bytes": retained_bytes,
                "groups_marked": st["groups_marked"], "fallback": st["fallback"],
                "rejected": "; ".join("g%d: %s" % (r["group"], r["reason"]) for r in st["rejected"]),
                "root_reads": st["root_reads"], "boundary_reads": st["boundary_reads"],
                "verify_reads": st["verify_reads"], "exact_reads": exact_reads,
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
            if beta == (1, 1) and st["fallback"] == 0 and set(retained) != set(live):
                failures.append("%s/%s beta 1: retained set differs from live (%d vs %d)" % (
                    name, ev["name"], len(retained), len(live)))
    return name, rows


def main():
    out = os.path.join(RESULTS, "replay.csv")
    seed = 20261206
    args = sys.argv[1:]
    if "--out" in args:
        out = args[args.index("--out") + 1]
    if "--seed" in args:
        seed = int(args[args.index("--seed") + 1])
    os.makedirs(os.path.dirname(out), exist_ok=True)
    failures = []
    fields = None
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
