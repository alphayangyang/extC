# T2 group-tracing experiment

Status: one-off research experiment, not a gate. Bundle at HEAD `da7d30a0` (extC 0.0.2-alpha,
linux/x86_64). Everything below was produced by the scripts in this directory; the CSVs under
`results/` are the raw record and are not edited by hand.

The experiment asks two questions about the sweep tier (T2):

1. If reclamation keeps groups of objects together and enumerates only the slots that cross a
   group boundary, how many object and slot visits does marking actually save, and what does the
   extra bookkeeping cost?
2. How much of the allocation-byte quota that T2 requests is actually delivered per round, and
   where does the discrepancy come from?

A third question, whether a real extC program exports enough information to replay, is answered
in section 4.3: it does not, and the missing pieces are listed there.

The group certificate is hand-written and checked by the replay validator. It is **not** proved by
the compiler and **not** discharged by Lean. The replay counts are model reads, not runtime
speedups, and the retained-byte ratio at a checkpoint is not an online peak.

## 1 Environment and reproduction

    HEAD                da7d30a0
    extc --version      extc 0.0.2-alpha
    target              linux/x86_64
    host compiler       cc = gcc 15.2 (-std=c11 -O2 -fwrapv -pthread)
    build               make -j8            (must be quiet)
    stdlib              $EXTC_STD or <extc>/../stdlib

One-off commands:

    ./build/extc -w --no-line-map -o X.c F.extc
    cc -std=c11 -O2 -fwrapv -pthread -o X X.c
    cc -std=c11 -O2 -fwrapv -pthread -DEXTC_RC_TRACE=1 -o X-trace X.c

Run everything:

    python3 experiments/t2-group/run.sh

Individual tools:

    python3 experiments/t2-group/tools/scenarios.py
    python3 experiments/t2-group/tools/baseline.py
    python3 experiments/t2-group/tools/baseline.py --deadline-us 50
    python3 experiments/t2-group/tools/replay.py
    python3 experiments/t2-group/tools/hidden_slots.py

The replay seed is `20261206` (fixed in `replay.py`); the replay is otherwise deterministic.

## 2 Step 1: what the real T2 runtime actually does

### 2.1 Which existing programs are T2

`tools/scenarios.py` writes `results/scenarios.csv`. A program is applicable only if the
emitted C contains the reclamation runtime and a run completes at least one round. Everything else
is marked not applicable; it is not a zero.

| program | rc refs | rounds | verdict |
|---|---|---|---|
| bench/app/log.extc | 0 | - | not applicable: T0, no reclamation runtime |
| bench/app/route.extc | 0 | - | not applicable: T0 |
| bench/app/session.extc | 0 | - | not applicable: T0 |
| bench/containers/m2_churn.extc | 0 | - | not applicable: T0 |
| bench/containers/h3_churn.extc | 0 | - | not applicable: T0 |
| examples/fenwick.extc | 0 | - | not applicable: T0 |
| examples/gomoku-board.extc | 0 | - | not applicable: T0 |
| examples/newSlice.extc | 0 | - | not applicable: T0 |
| tests/reclaim-acyclic/acyclic_heapref.extc | 1811 | 0 | not applicable: T2 runtime, no round |
| tests/lambda/rc_closures.extc | 1786 | 0 | not applicable: T2 runtime, no round |
| tests/gc-p0/src/leak_copy_rc_churn.extc | 1790 | 1 | applicable (positive control, a test) |

No application-shaped program in the repository completes a T2 round. The application benchmarks
emit no reclamation runtime at all, which is the tier decision doing its job; the two tests that do
emit it never cross the round condition. The six shapes used below are therefore the gc-p0 micro
shapes plus one shape written for this experiment. They are **microbenchmarks**, not applications.

### 2.2 The six shapes

| shape | source | argv | note |
|---|---|---|---|
| g4_stress | tests/gc-p0/src/g4_stress.extc | 50000 40 200000 | 4L unreachable 2-cycles per round over a live chain |
| pc_cycle_churn | tests/gc-p0/src/pc_cycle_churn.extc | 200000 | one fresh 2-cycle per iteration, root dropped |
| pd_pointer_dense | tests/gc-p0/src/pd_pointer_dense.extc | 20 | 1M non-null ref slots, 8 MiB object |
| pd_bigobj | tests/gc-p0/src/pd_bigobj.extc | 20 | 8 MiB payload, 1M optional ref slots |
| rel_overwrite | tests/gc-p0/src/rel_overwrite.extc | 500000 | old value dies at the store |
| t2_pressure | experiments/t2-group/src/t2_pressure.extc | 200000 20 | marking in flight while an 8 MiB dense array is allocated |

`t2_pressure` exists because none of the gc-p0 shapes arms the byte-quota clock: their large
allocations happen before marking starts or after it finished. It keeps a long live chain, allocates
a new 8 MiB `[1048576]?mut ref leaf` per round, and drops the previous one from a second root,
so the eight-megabyte allocation lands while a round is in flight.

### 2.3 Counters, where they are updated, and what is missing

All per-round counters are behind `#if EXTC_RC_TRACE` (default 0) in
`src/back/rt/41-budget.inc`, `60-mark.inc` and `62-sweep.inc`. A build without
`-DEXTC_RC_TRACE=1` contains none of them, so the traced binaries are the same code as the
default runtime plus the counters.

| field | meaning | updated in |
|---|---|---|
| since | bytes allocated since the previous round start | round snapshot in `extc_rc_begin` (41-budget.inc) |
| m_alloc, s_alloc | bytes allocated while marking / while sweeping | differences taken at `extc_rc_finish` and round end |
| work | accumulated collector work: pops + scanned words + segment words | `extc_rc_markAdvance` (60-mark.inc) |
| pops, words, seg | the three components of work | same site |
| q_calls, q_req, q_used | quota charges, units requested, units actually completed | the byte-quota loop in `extc_rc_alloc` (41-budget.inc) |
| q_dl | deadline stops in this round | deadline counter diff (41-budget.inc) |
| sweep_words, freed | words scanned and per-slot frees during sweeping | `extc_rc_sweepStep` (62-sweep.inc) |
| bulk | slots released by whole-slab bulk reset | `extc_rc_seBulkSlots` diff at round end |
| elide | slabs whose sweep was elided | `sweepElide` (62-sweep.inc) |
| rel_slabs | slabs whose capacity was returned to the OS | `extc_rc_slabRel` diff |
| fq_drained | deferred frees drained in this round | `extc_rc_fqDrained` diff |
| allocs, peak | allocation calls and max managed bytes | `extc_rc_alloc` (41-budget.inc) |

The two release paths are separated: `freed` is per-slot sweep work, `bulk` is a whole slab
reset that never visits a slot, and `rel_slabs` is storage handed back to the OS. All six shapes
return zero slabs, so slot reuse is the only release path this experiment observes.

Not observable, and therefore not claimed: object identities or edges (the runtime has no object
graph, so there is nothing to export), per-round wall-clock pause inside a round (only the
process-wide `[pause]` line), free-list reuse counts, and the split of a round's bytes into
slab classes. `q_dl` is a per-round difference, but the underlying counter is global.

### 2.4 Per-round accounting, totals and the quota gap

Totals over every completed round (`results/rounds.csv`; work in runtime units, bytes in
decimal bytes):

| shape | rounds | allocs | work | work/alloc | since/round | q_req | q_used | q_dl | freed | bulk | elide | peak managed |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| g4_stress | 159 | 34,058 | 7,944,481 | 233.26 | 1,207,719 | 93,123 | 7,943,209 | 0 | 7,951,138 | 3,471,606 | 316 | 192,032,496 |
| pc_cycle_churn | 9 | 36 | 9 | 0.25 | 1,048,562 | 0 | 0 | 0 | 393,210 | 393,012 | 18 | 9,437,136 |
| pd_pointer_dense | 13 | 574,082 | 44,163,009 | 76.93 | 38,526,886 | 569,718 | 44,162,985 | 0 | 18,874,386 | 18,519,124 | 618 | 501,846,656 |
| pd_bigobj | 18 | 1,168 | 18,876,816 | 16161.66 | 8,855,672 | 18,875,397 | 18,876,798 | 0 | 1,170 | 0 | 0 | 167,791,728 |
| rel_overwrite | 7 | 42 | 7 | 0.17 | 1,048,594 | 0 | 0 | 0 | 458,752 | 458,528 | 14 | 7,340,240 |
| t2_pressure | 10 | 560,686 | 41,290,759 | 73.64 | 47,804,857 | 1,605,623 | 41,290,705 | 1 | 16,777,232 | 16,440,017 | 538 | 479,649,536 |

Process level (`results/summary.csv`, default arm, one representative run): wall clock and RSS are
g4 0.117 s / 5,688 kB, pc 0.003 s / 3,820 kB, pointer_dense 0.248 s / 111,584 kB,
bigobj 0.027 s / 27,024 kB, rel 0.004 s / 4,004 kB, pressure 0.265 s / 183,332 kB. The same table carries the totals above in
`t_*` columns (`t_work`, `t_since`, `t_q_req`, `t_q_used`, `t_q_dl`, ...), because the per-round
`work` column of the summary is only the last round's snapshot.

The `since/round` column is the byte budget the round actually admitted, not the trigger line:
it is what the mutator allocated between two round starts. `peak managed` is the maximum of
`allocBytes`, not RSS.

Two per-round rows, chosen because they show the two failure modes of the quota:

    t2_pressure n=6  since=77,514,768  m=10,047,984  s=12,096
                     work=6,475,772  pops=3,330,044  seg=3,145,728
                     q_req=1,152,288  q_used=6,475,766  q_dl=1
                     freed=3,145,731  bulk=3,078,688  peak=188,649,552
    pd_bigobj  n=1  since=8,388,608  work=1,048,706  seg=1,048,576
                     q_req=1,048,640  q_used=1,048,705  q_dl=0

The first row requested 1.15M quota units and completed 6.48M units of work, 5.6x the request,
while also stopping on the deadline once. The second row requested and completed about 1.05M units.
The quota is charged per allocation and each charge may overshoot by one advance, but a round has
many allocation points, so the overshoots add up: the charge is a funding schedule, not a bound on
the round.

One advance is itself bounded: `EXTC_RC_SCAN_CHUNK` is 8192 words and
`EXTC_RC_MARK_STEP_POP_MAX` is 1024 pops, so a single step cannot walk an endless segment. What is
unbounded is the number of steps a round runs: every allocation while marking opens a fresh quota
loop, and the loop stops only when its own charge is used up or marking has no work left.

Across the whole run the ratio `q_used / q_req` is 85x for g4_stress, 77.5x for pointer_dense,
1.0x for bigobj, and 25.7x for t2_pressure. The unconditional statement "the quota bounds per-round
work" is false; the true statement is "each charge bounds at most its own loop, and every allocation
while marking funds another loop".

### 2.5 A lower deadline does not buy a smaller step

Default `QUOTA_DEADLINE_US` is 800; the control arm is
`-DEXTC_RC_QUOTA_DEADLINE_US=50` (`results/*-dl50.csv`).

| shape | rounds 800/50 | work 800/50 | q_dl 800/50 | RSS kB 800/50 |
|---|---|---|---|---|
| g4_stress | 159/159 | 7,944,481/7,944,481 | 0/0 | 5,688/5,496 |
| pc_cycle_churn | 9/9 | 9/9 | 0/0 | 4,012/3,820 |
| pd_pointer_dense | 13/13 | 44,163,009/44,162,801 | 0/0 | 111,576/111,516 |
| pd_bigobj | 18/9 | 18,876,816/9,438,347 | 0/9 | 27,088/35,296 |
| rel_overwrite | 7/7 | 7/7 | 0/0 | 4,008/4,008 |
| t2_pressure | 10/10 | 41,290,759/41,291,498 | 1/1 | 183,324/183,252 |

For bigobj the tighter deadline halves the number of completed rounds and each of the nine rounds
still performs the same 1.05M units. The deadline is installed only for a charge of at least 4096
units (an allocation of at least 32 KiB), which here is the single eight-megabyte allocation; the
million small leaf allocations that follow each open their own quota loop with no clock, so marking
continues and the round's work is unchanged. Total work halves only because fewer rounds finish
within the 20 iterations; RSS rises from 27 to 35 MB because the same garbage is collected less
often. The tighter deadline made memory worse, not better. The other five shapes never arm the
clock (their charges stay below 4096 units, so the table is not installed) and are unchanged.

The g4_stress run also prints a warning that its declared memory wall is unreachable
(`memory wall unreachable: M_max=360144 floor=1048576`), so its peak is governed by the
floor, not by the declared wall.

## 3 Step 2: snapshot/event replay

### 3.1 Input representation

`tools/replay.py` consumes a list of events over objects, groups and slots:

    {"t":"group", "gid":g, "entries":[ids...]}       assign objects to a group and name its entries
    {"t":"alloc", "obj":i, "bytes":n, "gid":g}       new object in a group
    {"t":"slot",  "slot":"src:k", "target":dst}      write reference slot k of src (dst may be null)
    {"t":"root",  "name":r, "obj":i}                 root points at i
    {"t":"checkpoint","name":...}                    pin roots, then compare the two markings

Slot ids are `owner:index`, so two slots pointing at the same object remain distinct, a cleared
slot overwrites the old target, and parallel edges are counted separately. `root` and
`checkpoint` both exist in the same stream, which is what makes a root change visible without
a rebuild.

Marking rules compared at every checkpoint: object-level exact tracing over all roots and slots;
group marking that reads only the root values and each group's *boundary slots* (the out-edges
whose target is in another group); and, optionally, a per-checkpoint SCC computation used only as
a reference, never as an online policy (its maintenance would have to be charged).

### 3.2 The group certificate

For group `g` with entries `E` and reachable internal bytes `R`, and with `beta = bn/bd`:

* **C1** every root target inside `g` and every actual target of a cross-group in-edge is in `E`;
* **C1b** every entry in `E` is actually reached by a root or a live cross-group in-edge
  (C1 alone lets a stale entry inflate `R` and break the byte bound; this is the one condition that
  the six mandatory shapes added to the design);
* **C2** from `E`, following only intra-group edges, every source of a non-null cross-group out-edge is
  reachable;
* **C3** `bn * R >= bd * group_bytes`, i.e. `R >= beta * group_bytes`.

If the certificate holds, the group is retained whole and marking only reads boundary slots and roots.
If any condition fails, the replay falls back to exact tracing for that checkpoint. All three
conditions are checked by the validator; the marking path itself reads only roots and boundary
slots. The certificate is hand-written per shape, not inferred by a compiler.

### 3.3 The six mandatory shapes (seed 20261206)

`results/replay.csv`; reads are counted slot visits, bytes are payload bytes at the checkpoint.
`root` = root-slot reads, `bnd` = boundary-slot reads, `ver` = certificate verification reads,
`ex` = object-level reads, `mnt` = boundary-index maintenance events on the write path. Grouped
marking reads `root + bnd` slots; on a rejection the replay also pays the exact trace.

| shape | checkpoints | live/retained | fallback | root+bnd | ver | ex | mnt | note |
|---|---|---|---|---|---|---|---|---|
| skeleton_mut | 7 | 30,000/30,000 | 0 | 1+1 | 250 | 249 | 1 | 100 small groups + 50 larger groups, 240 intra-group churns |
| dead_inside beta=1 | 1 | 900/900 | 1 | 1+0 | 9 | 8 | 0 | 10% dead bytes, tight bound rejected |
| dead_inside beta=0.9 | 1 | 900/1,000 | 0 | 1+0 | 9 | 8 | 0 | passes only with the looser bound |
| unreachable_exit | 1 | 900/900 | 2 | 1+1 | 109 | 8 | 1 | dead source of a group exit; both betas rejected |
| second_entry_dead | 1 | 1,000/1,000 | 0 | 2+0 | 11 | 9 | 0 | second root only reaches a corner; no saving |
| root_holds_member | 1 | 1,000/1,000 | 2 | 2+0 | 2 | 9 | 0 | root points inside the group but not at an entry; rejected by C1 |
| parallel_slots | 3 | 700/700 | 0 | 1+2 -> 1+1 | 8/7 | 7 | 2/3/5 | two slots to one target; one cleared, then swapped |

Reading the table: in `skeleton_mut` marking drops from 249 object reads to two slot reads (one root,
one boundary), and the 240 intra-group writes append no boundary event at all; the single
maintenance event is the initial exit edge. The certificate verification, however, costs 250 reads
at every checkpoint, i.e. exactly the object-level cost. The saving only materializes if verification
is incremental or amortized; a whole-group re-check per checkpoint cancels it. The same effect
appears in `unreachable_exit`, where verifying the large group costs 109 reads and then falls back,
so the checkpoint pays both the certificate and the exact trace. `parallel_slots` shows the boundary
index doing real work: each boundary write appends one event, and clearing one of two parallel slots
shrinks the boundary read count from 2 to 1 without losing the target.

Shapes with no improvement, or with a regression: `dead_inside` at beta=1 rejects and falls back
(the 10% dead bytes are inside the group, so C3 fails by construction); `unreachable_exit` rejects at
both betas because a dead object still owns an exit slot, which is exactly the fallback the design
promises; `second_entry_dead` passes but has no net saving (the second entry only widens the reachable
set, and verification costs more than the marking it saves); `root_holds_member` rejects, which is the C1 condition doing its job.

No checkpoint in these shapes has zero live bytes, so the retained-without-live case does not arise
in the replay. It is covered exhaustively in the hidden-slot experiment, including the all-dead
states.

### 3.4 Hidden-reference-slot bound

`tools/hidden_slots.py` models a core of `L0 = k*s` bytes covered by `k` slots, each slot
controlling `s` bytes, with an allowance `delta = (alpha-1)*L0 + B` bytes of garbage at one
checkpoint. The policy caches `m = min(k, floor(delta/s))` payloads without reading them and reads the
other `k-m`; it then checks every one of the `2^k` states for k = 0..14 (`results/hidden_slots.csv`,
60 rows, 0 failures): all live payloads are retained, garbage never exceeds `delta`, and the observation
count equals `k - min(k, floor(delta/s))`.

| alpha | B | s | delta range | m range | observations range |
|---|---|---|---|---|---|
| 1.10 | 0 | 64 | 0 .. 89.6 | 0 .. 1 | 0 .. 13 |
| 1.25 | 0 | 64 | 0 .. 224.0 | 0 .. 3 | 0 .. 11 |
| 1.10 | 1024 | 64 | 1024 .. 1113.6 | 0 .. 14 | 0 .. 0 |
| 1.50 | 0 | 32 | 0 .. 224.0 | 0 .. 7 | 0 .. 7 |

The third row is a warning, not a success: an absolute allowance `B` dominates a small core, so the
policy retains every payload and reads nothing. The byte bound still holds, but the retention bound
`beta` becomes vacuous for small cores. A per-core allowance should replace the absolute `B`.

The counter model - one slot read per observation - is used only for this small experiment and is
not converted into runtime units anywhere.

## 4 Step 3: comparison, limits, and what would be worth implementing

### 4.1 Marking work, exact versus grouped

| shape | exact/checkpoint | grouped marking (root+bnd) | verification | total | fallback |
|---|---|---|---|---|---|
| skeleton_mut | 249 | 2 | 250 | 252 (38 if verification is amortized over 7 checkpoints) | 0 |
| dead_inside beta=0.9 | 8 | 1 | 9 | 10 | 0 |
| parallel_slots (two slots) | 7 | 3 | 8 | 11 | 0 |
| parallel_slots (one cleared) | 7 | 2 | 7 | 9 | 0 |
| unreachable_exit | 8 | 2 | 109 | 8 + 109, then exact | 2 |
| second_entry_dead | 9 | 2 | 11 | 13 | 0 |
| root_holds_member | 9 | 2 | 2 | 9 + 2, then exact | 2 |

Grouped marking only wins if the certificate is not re-derived per checkpoint. Read per checkpoint,
the grouping as designed has no net win; amortized over the seven `skeleton_mut` checkpoints it does
(2 + 36 = 38 reads versus 249), which is the incremental-certificate argument in section 4.4.

### 4.2 What the costs are made of

* **Certificate verification** is the dominant cost. A whole-group check touches the group's edges
  and entry list, which is the same order as tracing the group. It must be incremental (dirty
  groups only) or paid at group construction, not per round.
* **Boundary maintenance** is cheap when it is rare: 240 intra-group writes in `skeleton_mut` append
  no boundary event (the single event is the initial exit edge), while `parallel_slots` appends one
  per boundary write (2, 3, then 5 events). The design should make the write path append-only and
  let the collector drain the log.
* **Fallback** throws away the group's benefit for the whole checkpoint. Shapes with a single dead
  byte inside a group, or a dead object owning an exit slot, fall back by construction; the beta=0.9
  arm buys retention with the right to keep up to 10% garbage, which is the intended trade.
* **The runtime quota does not bound a round**: one step is bounded (8192 words, 1024 pops), but
  every allocation while marking opens a new quota loop, and the deadline is installed only for
  charges of at least 4096 units. A tighter deadline therefore reduced the number of completed
  rounds without reducing the work in a round, and it raised peak memory (bigobj 27 -> 35 MB).

### 4.3 Why there is no real T2 trace

The runtime exports aggregates, not events. It has no object identity, no edge or slot writes, no
root set, and no group id; all four are needed for a replay input, and none exists in the emitted
code. A real trace would require instrumenting the generated store sites (each `*p = v` where the
target is a managed reference) and a pass that assigns objects to groups, which is the compiler
change this experiment is trying to evaluate. The replay therefore runs on synthetic event streams
only, and the synthetic streams are not labelled as extC workloads. The real side of this report is
the baseline in section 2; the replay side is a model checked against an oracle.

### 4.4 Verdict

What cost the gain, in order: whole-group certificate verification, then fallback on any dead byte
inside a group, then the coarse deadline granularity that makes "bounded work per step" a property
of the advance call rather than of the round.

The shape worth taking into the compiler is a **stable partition with rare cross-group edges**: a
long-lived container of many small cyclic records (for example a doubly linked LRU cache, whose
next/prev pointers are exactly intra-group edges) where the group is built once and the boundary
slots change rarely. For that shape the marking saving is real (249 -> 2 slot reads in `skeleton_mut`) and the
boundary log stays empty; the missing piece is an incremental certificate - a dirty-group bitmap
plus a boundary-slot log in the object header or the group descriptor - so that verification costs
proportional to the changes, not to the group.

No such shape exists in the repository today: the application benchmarks are T0, the acyclic test is
T2-capable but never collects, and the only application with real allocation pressure (the gomoku
engine) is T0. The next experiment should add one real program with per-node cycles and long-lived
groups before claiming any end-to-end benefit.

## 5 Files

| path | purpose |
|---|---|
| src/t2_pressure.extc | shape that arms the quota clock |
| tools/scenarios.py | existing-program probe (T0 / T2-no-round / applicable) |
| tools/baseline.py | per-round and process-level T2 baseline, both deadline arms |
| tools/replay.py | snapshot/event replay, certificate validator, six shapes |
| tools/hidden_slots.py | exhaustive hidden-slot retention bound |
| results/rounds.csv, summary.csv | default 800 us arm |
| results/rounds-dl50.csv, summary-dl50.csv | 50 us control arm |
| results/replay.csv | per-checkpoint replay readings |
| results/hidden_slots.csv | 60 exhaustive rows |
| results/scenarios.csv | existing-program probe |
| run.sh | runs every tool in order |
