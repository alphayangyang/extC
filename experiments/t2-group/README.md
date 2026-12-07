# T2 group-tracing experiment

Status: one-off research experiment, not a gate. The tree is extC 0.0.2-alpha on
linux/x86_64, and every number below was produced by the scripts in this directory; the CSVs
under `results/` are the raw record and are not edited by hand. The event streams under
`results/traces/` are regenerable (about 2.6 MB) and are not committed.

The experiment asks two questions about the sweep tier (T2):

1. If a group of objects is proved, once and by hand, to keep its internal rewrites from
   changing what is reachable through its entry, how much collection work does looking only at
   the group boundary save in a program that actually runs T2, and what does the certificate
   itself cost to build and check?
2. What does the runtime deliver per round: how much memory is really occupied, how much of the
   allocation-byte quota is delivered, where does the deadline leave a gap, and how are frees
   split between per-slot and word-at-a-time paths?

A third question, how many real marking rounds one hand-built certificate is reused for, is
answered in section 6. A fourth, whether a real extC program can export a complete object graph,
is answered in section 4.2: the workload can export its application-semantic graph, and the differences from
the graph the collector actually sees are listed there. The group certificate is hand-written
and checked by the replay validator; it is not proved by the compiler and not discharged by
Lean. The replay counts are model reads, not runtime speedups.

## 1 Environment and reproduction

    HEAD                the commit that adds this experiment (see git log)
    extc --version      extc 0.0.2-alpha
    target              linux/x86_64
    host compiler       cc = gcc 15.2 (-std=c11 -O2 -fwrapv -pthread)
    build               make -j8            (must be quiet)
    stdlib              EXTC_STD or <extc>/../stdlib

One-off commands:

    ./build/extc -w --no-line-map -o X.c F.extc
    cc -std=c11 -O2 -fwrapv -pthread -o X X.c
    cc -std=c11 -O2 -fwrapv -pthread -DEXTC_RC_TRACE=1 -o X-trace X.c

Run everything (the script stops on the first failed check):

    bash experiments/t2-group/run.sh

Individual tools:

    python3 experiments/t2-group/tools/scenarios.py
    python3 experiments/t2-group/tools/replay.py --selftest-bug
    python3 experiments/t2-group/tools/replay.py
    python3 experiments/t2-group/tools/hidden_slots.py
    python3 experiments/t2-group/tools/baseline.py
    python3 experiments/t2-group/tools/baseline.py --deadline-us 50
    python3 experiments/t2-group/tools/rerun_bigobj.py --shape pd_bigobj --reps 3
    python3 experiments/t2-group/tools/real_trace.py

The replay seed is `20261206` (fixed in `replay.py`); everything else is deterministic, and the
wall clocks are medians of three repeats where the script takes repeats. Absolute times drift
between sessions; only ratios within one run are claimed.

## 2 The replay validator: one bug, two counterexamples, one fixed rule

### 2.1 What was wrong

The previous validator started a single search from all declared entries of a group at once and
then asked whether the union covered the group. It also required, through the check added late
in the first round, that every declared entry have an incoming edge at the moment of the
checkpoint. Both are wrong:

- A union search cannot tell that two entries reach different halves of the group. A group with
  two one-byte islands is accepted at beta = 1 even though the live part is one island.
- An entry that nobody currently reaches is legal. Requiring an incoming edge rejects exactly
  the case the certificate should allow (an entry whose weaker sibling is the only rooted one).

### 2.2 The counterexamples

`shape_counterexample` and `shape_entry_switch` in `tools/replay.py` encode the two failures.
The self-test runs the old and the new validator on the same stream:

    python3 experiments/t2-group/tools/replay.py --selftest-bug
    counterexample   old_accepts=1 new_accepts=0 fallback=1 exact_match=1 live=2 bytes
    entry_switch     old_accepts=1 new_accepts=0 fallback=1 exact_match=1 live=500 bytes
    selftest ok: the old validator accepts both counterexamples, the fixed one rejects them

The first shape is the one that matters: a rooted 1-byte core points at a 1-byte entry `a`, a
dead object from another group points at a 999-byte entry `b`, and `a` cannot reach `b`. The old
validator accepted beta = 1 and kept the whole 1,001 bytes; the live set is 2 bytes. The fixed
validator reports

    g0: from entry 1 reachable bytes 1 < 1/1 of group bytes 1000
    g1: entry 0 reaches only 1 of 2 group objects and misses exit source(s) 1000

and falls back to exact, which returns 2 objects and 2 bytes.

### 2.3 The fixed rule

`verify_group` now proves the certificate per declared entry rather than over their union:

1. Every root target and every non-null cross-group entry target must be a declared entry (the
   old root check is kept).
2. For each declared entry, search only along group-internal edges. The entry must be a member,
   every non-empty exit slot of the group must be reachable, and the reachable bytes must be at
   least beta times the group bytes.
3. The incoming-edge requirement is gone: an entry nobody reaches at this instant is allowed.

One consequence is visible in the shape table: `second_entry_dead` used to pass at both beta
values and now fails at both (`from entry 5 reachable bytes 500 < 1/1 of group bytes 1000`),
which is the conservative answer.

### 2.4 Shapes

| shape | checkpoints | note |
|---|---|---|
| skeleton_mut | 7 | fixed skeleton, mutator writes, 2 groups |
| dead_inside | 1 | dead object inside the group, beta decides |
| unreachable_exit | 1 | an exit source the entry cannot reach |
| second_entry_dead | 1 | weaker entry only; now rejected at both beta |
| root_holds_member | 1 | a root names a non-entry member; rejected |
| parallel_slots | 3 | two entries, one then the other cleared |
| counterexample | 1 | the union-search counterexample |
| entry_switch | 2 | both entries rooted, then only the weaker one |

`results/replay.csv` carries, per checkpoint, live and retained objects and bytes, group and
root reads, boundary reads, verification reads, exact reads, maintenance events and the number
of verify calls. Verification reads are counted per call and the one-time build cost is reported
separately, so the amortisation below uses measured calls rather than an estimate.

## 3 Step 2: what the runtime actually delivers per round

### 3.1 Two different peaks

The previous round reported `peak` as the maximum of `allocBytes`, which is cumulative
allocation and not occupancy. The instrument now keeps both:

- `cum_alloc_peak`: the old quantity, cumulative bytes handed out.
- `mgt_peak` / `mgt_cur`: the occupancy ledger, updated at every slot issue and release, over
  every region. It counts the drawn slot bytes: payload plus slot stride. It does not count slab
  free capacity, allocator metadata, malloc headers or the stack, and a huge slot contributes its
  payload because the stride is the payload size.

The difference is not academic. In the second round of `pd_bigobj` the cumulative peak is
33,557,552 bytes while occupancy peaks at 25,168,896 bytes.

### 3.2 Admission cross-check

`round_adm` accumulates the bytes issued inside a round; `m_alloc + s_alloc` is counted
independently by the round boundaries. `adm_diff = round_adm - (m_alloc + s_alloc)` is zero on
every round of every shape in both arms, so the ledger and the round accounting agree.

### 3.3 How frees split

`freed_total` is now split into the three paths that exist in the runtime:

- `freed_slot`: per-slot immediate release. Zero in every T2 shape here, because drops go to the
  deferred queue and the queue drains word-at-a-time.
- `freed_word`: word-at-a-time release inside the sweep and in the deferred drain.
- `freed_bulk`: slots released by whole-slab bulk reset (the elision path, `seBulkSlots` delta).

Capacity returned to the OS is reported separately as `cap_delta` (negative means returned).
`freed_total = freed_slot + freed_word + freed_bulk` holds on every round observed.

### 3.4 The quota, at assist granularity

For each allocation assist the diagnostic build records the requested units, the units actually
completed, whether marking work was still outstanding on return, why the loop stopped, and the
gap or overshoot. Aggregated per round: `q_over` (units beyond the request), `q_gap` (requested
units not delivered while work remained), `q_gap_n` (assists with such a gap), `q_pend` (assists
returning with work outstanding), `q_dl_gap` (deadline hit while work remained),
`q_debt_worst` (largest single gap). The unit is the runtime markWork: pops, scanned words and
segment words. Not counted: descriptor field scans inside one pop, seed and root scanning,
sweep, return and drain, and clock reads.

| shape | rounds | work | q_req | q_used | q_over | q_gap | gap_n | pend | dl_gap | mgt_peak B | rss kB |
|---|---|---|---|---|---|---|---|---|---|---|---|
| g4_stress | 159 | 7,944,481 | 93,123 | 7,943,209 | 7,850,086 | 0 | 0 | 30,882 | 0 | 2,885,976 | 5,688 |
| pc_cycle_churn | 9 | 9 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1,048,584 | 3,820 |
| pd_pointer_dense | 13 | 44,162,851 | 569,707 | 44,162,827 | 43,593,120 | 0 | 0 | 569,694 | 0 | 100,307,040 | 111,644 |
| pd_bigobj | 18 | 18,876,814 | 18,875,397 | 18,876,796 | 8,424,448 | 0 | 0 | 1,029 | 0 | 25,168,896 | 27,084 |
| rel_overwrite | 7 | 7 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1,048,592 | 4,012 |
| t2_pressure | 10 | 41,290,730 | 1,605,559 | 41,290,676 | 40,683,930 | 998,813 | 1 | 556,205 | 1 | 167,161,680 | 183,268 |

The quota is neither an upper bound nor a lower bound at assist granularity. It is overshot
whenever the remaining work exceeds the request (up to 85 times in `pd_pointer_dense`, which is
why the deadline exists), and it is undershot when the deadline fires: in `t2_pressure` one
assist leaves 998,813 of roughly one million requested units undone while work is still
outstanding.

### 3.5 pd_bigobj under both clocks, three repeats

`tools/rerun_bigobj.py` builds two binaries from the same emitted C: the diagnostic one defines
`EXTC_RC_TRACE=1` and supplies the counters, the plain one does not and supplies the wall clock
and RSS. Medians of three repeats:

| arm | rounds | work | q_gap | q_dl_gap | wall s | rss kB | mgt_peak B |
|---|---|---|---|---|---|---|---|
| default 800 us | 18 | 18,876,813 | 0 | 0 | 0.0192 | 27,084 | 25,168,896 |
| 50 us | 10 | 10,487,050 | 9,789,355 | 10 | 0.0153 | 35,292 | 33,558,400 |

Every raw value is in `results/rerun_pd_bigobj.csv`. The 50 us arm changes nothing for the other
five shapes because the deadline clock is only armed when the assist requests at least 4,096
units (an allocation of at least 32 KiB); `pd_bigobj` and `t2_pressure` are the only shapes with
such allocations.

Two conclusions from the previous round need correction:

- The occupancy peak is what the wall is compared against, and it is 24.0 MiB by default and
  32.0 MiB at the 50 us clock (+33 percent), while the process RSS moves 27.1 to 35.3 MiB.
- The tighter clock does not shrink the step; it truncates the quota. About 94 percent of the
  requested units stay undone in every round (9.79 M of 10.49 M over ten rounds), the backlog is
  carried into the next allocation point, fewer rounds complete, and the peak grows. A smaller
  deadline buys latency at the cost of memory, not less work per step.

## 4 Step 3: a real T2 program with a hand-written certificate

### 4.1 The workload

`src/t2_groups.extc` is the controlled program. Each epoch builds `G` ring groups of `N` nodes;
construction writes the skeleton (`next` and `prev`, forming a ring), then the program rewrites
`hot0` and `hot1` to members of the same group, then clears every entry so whole groups die at
once. A ring defeats the acyclicity test, so the unit runs the sweep tier; with the bulk phase
the same process also crosses the trigger line many times, which is how the program is confirmed
to be T2 from the outside:

    ./build/extc -w --no-line-map -o t2_groups.c src/t2_groups.extc
    cc -std=c11 -O2 -fwrapv -pthread -DEXTC_RC_TRACE=1 -o t2_groups t2_groups.c
    EXTC_RC_STATS=1 EXTC_RC_PAUSE=1 ./t2_groups 8 256 3 64 1 200

The traced prefix is three epochs, followed by 200 untraced bulk epochs. Each trace
configuration reports 20 or 67 completed rounds (the larger groups cross the trigger more
often), and the checksum line is checked by the driver.

### 4.2 The event stream

Events go to stdout, one record per line:

    A <id> <group> <bytes>      allocation; the id is (epoch*G+g)*cap+i, unique forever
    W <id> <slot> <target>      reference write; slot 0=next 1=prev 2=hot0 3=hot1
    R <root> <id|-1>            root update; roots 0..G-1 are the entries
    C <tag>                     checkpoint: 1 build start, 2 build end, 3 mutation end,
                                4 entries cleared, 5 mid-mutation (seven per group per epoch)

Stable ids are assigned at construction, so an address reused by a later allocation never reuses
an id. Groups are assigned by construction instance. The stream captures allocations, reference
writes, and the root slot updates the program performs through its `roots` array.

What it does not capture: stack locals that hold references during a loop (`at`, `target`,
`prev`), any pin or temporary the runtime adds, implicit edges the emitter may add, and the
difference between a dead object and a freed slot. It is therefore an application-semantic graph
and not the collector graph. The gap is bounded in practice because the program holds no other
references: every local it uses points at a node of the group being mutated or built, so the
collector sees a superset of the recorded roots during the mutation window and the same set at
the checkpoints. The conclusion below is stated in that scope.

### 4.3 The certificate

Statement, per group: the entry reaches every member at every instant; no slot points outside
the group; slot 0 and slot 1 are never written after construction; slots 2 and 3 are written
only with members of the same group. Therefore every internal rewrite preserves reachability
from the entry, and the group can be treated as one node whose liveness equals the liveness of
its entry.

The verifier checks exactly those conditions on the stream, event by event. A skeleton write
after construction, a cross-group target, or a root naming a non-entry member revokes the
certificate and the replay falls back to exact for the rest of the trace. The two negative
controls in `tools/real_trace.py` inject each violation and both are caught (the driver fails if
they are not):

    skeleton_write   skeleton write after construction: object 0 slot 0
    member_root      root 9 targets a non-entry member 3

### 4.4 Three replays of the same stream

- exact: mark from the roots, read all four slots of every live object; after construction each
  store costs the deletion and insertion barriers, counted as two slot reads.
- certify once: after one build walk over each group (four reads per member), a checkpoint reads
  only the root slots and counts each live group as one unit. Internal stores cost nothing.
- verify per checkpoint: the certificate is re-established at every checkpoint by walking the
  group again, which models a trace where the certificate cannot be assumed to survive between
  checkpoints.

### 4.5 Results

Two group sizes and two mutation densities; 177 checkpoints each; three group builds (one per
epoch) covering 24 group certificates. Reads, all model counts:

| config | events | T2 rounds | exact | ideal cert | certify once | verify each | saving once | saving each |
|---|---|---|---|---|---|---|---|---|
| n256 d64 | 21,733 | 20 | 1,432,944 | 2,784 | 27,360 | 1,451,376 | 98.1 pct | -1.3 pct |
| n256 d256 | 30,949 | 20 | 1,451,376 | 2,784 | 27,360 | 1,451,376 | 98.1 pct | 0.0 pct |
| n768 d64 | 58,597 | 67 | 4,283,760 | 2,784 | 76,512 | 4,351,344 | 98.2 pct | -1.6 pct |
| n768 d256 | 67,813 | 67 | 4,302,192 | 2,784 | 76,512 | 4,351,344 | 98.2 pct | -1.1 pct |

The ideal column is what a certificate that is simply trusted costs: root slots plus one unit
per live group, no build and no verification. The measured column adds the build (24,576 reads
for 2,048 objects, 73,728 for 6,144, that is exactly one full object-level mark) and the root
reads at all 177 checkpoints.

Where the rest of the work is, for n768 d64: internal stores 3,072, which exact would charge
6,144 barrier reads; exact reads 4,283,760 total; certificate once 76,512. Per group lifetime
the build is amortised over 59 checkpoints, so it costs about 139 reads per checkpoint against a
certificate cost of 16 and an exact mark of 24,584.

The per-checkpoint variant never wins here: re-walking a group costs the same as marking it,
and the only gain would be the barrier reads it avoids, which do not cover the repeated walk.
Certificates pay only when they are built once and then trusted for a while.

### 4.6 When a group dies

At the last mutation checkpoint each configuration has 2,048 or 6,144 live objects in 8 groups.
Clearing the entries makes all of them garbage at once. Object-level tracing then frees 2,048 or
6,144 objects; the certified view frees 9 units (8 groups plus the entry removal) and needs one
sweep pass over the groups, not per-object visits.

### 4.7 What this does and does not prove

It proves the certificate is sound on this trace, that it is cheap when amortised, and that the
two violations are caught. It does not prove that a compiler can infer the certificate, and it
does not measure the cost the runtime would pay to classify every store so the boundary index
could be maintained: the replay charges zero for internal stores because the program semantics
already guarantee they stay internal.

## 5 Verdict: is compiler-side certificate inference worth it

The economics on this shape are excellent and the reason is structural: 8 large groups, one
frozen skeleton, 177 checkpoints, no boundary crossings. The break-even is the build cost,
roughly one object-level mark per group, so a certificate pays as soon as it is reused for more
than one or two full marks. That is not the common case in the repository: the census has 277
T2 programs out of 1,010 single-file programs, almost all of them tests over micro-shapes, and
the only application-shaped program measured (gomoku, 4,460 lines) is T0 and never runs a
collector at all.

For a compiler to turn this into a pass it would need four pieces that do not exist: a
skeleton-frozen analysis (which fields of a group may be written after construction), automatic
group formation (which objects live and die together and cannot escape), a maintained boundary
index with a per-store classification cost, and a revocation story for the first store that
breaks the frozen set. The last one is the hard one: today the replay can revoke the whole
certificate on the first violation and fall back to exact, which is only acceptable because the
trace is offline.

Evidence would justify a prototype only if a real T2 program with many-object groups were found
first. Nothing in the corpus is such a program, so the recommendation is to keep this as a
measurement and not start the analysis pass.

## 6 Reuse in real T2 rounds

Section 4 priced certificates on a replay of application checkpoints. This section asks a
narrower and harder question: in a program that actually runs the sweep tier, how many real
marking rounds can one hand-built certificate be amortised over, and does the build ever pay for
itself?

### 6.1 Workload and alignment

`src/t2_groups_phased.extc` is a variant of the ring-group program. It keeps eight groups of
256 objects, replaces one or four groups per phase, rewrites the hot slots of every surviving
group, and then allocates a batch of garbage. `mode=0` replaces groups in stages; `mode=1`
builds all eight in phase 0 and clears every entry in the last phase, so it is the
all-groups-die-together control.

The workload is compiled with `-DEXTC_RC_TRACE=1` and writes application events to stderr, the
same unbuffered stream the runtime uses, so one line order carries both:

| event | meaning |
|---|---|
| `G gid phase` / `X gid phase` / `C phase` | group born, entry removed, checkpoint passed |
| `A id gid`, `W id slot target`, `R slot id` | allocation, slot store (0/1 skeleton, 2/3 hot), root slot write |
| `[t2rs] region round alloc live thr new` | a real marking round starts |
| `[t2round]` / `[t2round2]` | the same round ends; `pops` is the marker's object pops |
| `[t2grp] region round gid objects registered open` | objects of this group the marker actually visited, deduplicated per round |
| `[t2open] n= ...` | a round that is still open at the end of the process |

`tools/t2_reuse.py` replays the application graph at every `[t2rs]`, walks roots through the four
slots to infer which groups are reachable at that instant, and records that set next to the
groups in the round's `[t2grp]` lines. At each round start it also snapshots the phase and the
number of checkpoints already passed, so "application checkpoint", "round start" and "objects the
marker visited" stay three separate columns (`reuse_rounds.csv`).

The churn loop keeps its most recent node in a `main`-scope variable. Without that, the compiler
gives the churn loop its own arena, the rounds fire in that second region, and the group objects
are filtered out of the root scan because they belong to the first region (measured: nine of ten
owned roots had a different `slab->region` than the collecting region). Keeping one churn node
makes both allocations share the group arena, which is what lets a real round visit the groups.

### 6.2 Prices

The cost unit is the round-2 read model: one object-level mark reads the four slots of every
visited object (4 reads per object per round); one certificate build walks the group once (4
reads per member); a trusted certificate costs one root-slot read per marked round; a hot store
is charged the two store-barrier reads that maintaining a boundary index would cost. Group
objects are priced only in rounds where the marker actually visited them, so a group that is live
but never marked pays nothing and saves nothing.

### 6.3 Results

Three configurations, one run each, deterministic (a second run reproduces every CSV byte for
byte). Raw traces are committed gzipped under `results/`.

| config | args | groups | rounds | rounds marked per group (min/avg/max) | profitable | object reads | net saved | share of object work |
|---|---|---|---|---|---|---|---|---|
| short | 8 256 10 4 8 1 60000 0 | 40 | 30 | 3 / 5.80 / 7 | 40 of 40 | 236,544 | 194,105 (82.1 pct) | 99.2 pct |
| long | 8 256 16 1 8 1 60000 0 | 16 | 47 | 3 / 18.69 / 24 | 16 of 16 | 306,176 | 286,805 (93.7 pct) | 99.4 pct |
| control | 8 256 10 4 8 1 60000 1 | 8 | 30 | 27 / 27 / 27 | 8 of 8 | 221,184 | 210,728 (95.3 pct) | 99.3 pct |

"Share of object work" is the group members' modelled object reads divided by the modelled reads
of every object the marker popped (4 times the sum of `pops`).

Every group pays back, in every configuration, including the short-lived one: the cheapest group
is marked in three rounds, and a build costs exactly one full object-level mark of the same
group, so the second and third rounds are pure gain. The per-group ledger is
`results/reuse_groups.csv`; `breakeven_rounds` is 2 for almost every row (build plus boundary,
divided by the per-round object cost it replaces).

The cost split is lopsided. In the short arm the 40 builds cost 40,960 reads against 236,544
attempted object reads, the trusted-boundary reads cost 231, and boundary stores cost 1,248; the
same ordering holds in the other arms. Build dominates, which is why lifetime (rounds marked)
is the only variable that matters here.

A seal is what starts the clock: the group is priced from the marking round after the workload
declares it finished, so one round in the short arm that visited a group under construction is
counted separately (252 object reads) and does not enter the payback. The same run also fixes an
attribution bug: the diagnostic table keyed objects by address and never cleared an entry when a
slot was reused by an allocation outside every group, which credited those objects to the old
group. The table now clears or overwrites the address on every allocation (id 0 included), has a
bounded probe, and counts lost probes instead of spinning; `src/t2_trace_identity.extc` is the
regression for that case.

### 6.4 Inferred versus measured

No round contains a group the replay inferred as reachable but the marker did not visit. The
other direction has one entry in the short arm and none in the long or control arms: a group under
construction is reachable from a compiler temporary (`head`, `prev`), which the application graph
does not model, so the marker visits it one round before the replay's root set names it.
Unfinished rounds are zero in all three arms: every `[t2rs]` is followed by its `[t2round]`.

This is the same limitation as section 4.2, now in a live program: a certificate built from the
application-semantic graph misses stack locals and temporaries. A runtime implementation would
have to seed the round from the same static root table the collector uses, not from the
application's view.

### 6.5 What this measures and what it does not

It measures reuse: a certificate is built once and then trusted for as many rounds as its group
is marked. In this workload that is 3 to 31 rounds, and at the round-2 prices every group
recovers its build cost. It does not measure a speedup, a wall-clock pause, or the actual
classification cost of a hot store; the boundary charge is the round-2 placeholder, not a
runtime counter. It also does not show that a compiler can build these certificates: the
workload is written so that the skeleton never changes, and the certificate is still hand-made.

The workload's regularity is the load-bearing assumption. Groups are fixed-size rings, their
skeleton is written only during construction, and garbage comes from a loop that keeps one
object alive. A program that overwrites `next` after construction, or whose groups are mostly
garbage from the start, would pay the build and get one or two rounds back.

## 7 A/B/C: what skipping the members is worth, in wall clock

Section 6 prices a certificate on paper. This section puts one in the runtime and measures it,
with the metadata cost and the sweep cost included.

### 7.1 Three arms, one source

The workload is `src/t2_groups_proto.extc`: the same shaped groups as section 6 (G rings of N
nodes, a fixed skeleton, hot fields rewritten, groups replaced in batches), plus two calls the
application makes by hand: `extc_rc_groupOpen(gid)` before a group's nodes are allocated and
`extc_rc_groupSeal(gid, N)` after its ring is closed and a root names it. Sealing checks the
membership (same region, slot starts, a closed ring along offset 0, every reference inside the
group) and records the round from which the certificate may be used.

The prototype's runtime text is only emitted when the compiler is asked for it, so an ordinary
build carries none of it. The flag selects the arm at emission time:

| arm | flag | what is compiled |
|---|---|---|
| A | `--rc-group=0` | the hooks exist as empty stubs; object-level marking and sweeping |
| B | `--rc-group=1` | group metadata, address-to-group lookup on every mark push, store checks; marking still object-level |
| C | `--rc-group=2` | the same metadata, and a sealed group is marked alive as a unit, so its members are not pushed or scanned |

All three arms run the same source with the same object layout, so B−A is the cost of the
metadata and the dispatch, and C−B is what skipping the members earns back. C does not change
the sweep: it sets each member's mark bit and adds to `nMark`/`markedBytes`, which is exactly
what the existing sweep, the whole-slab elision and the `live` accounting already read.

### 7.2 Correctness first

`tools/proto.py --only verify` runs three arms times five scenes under AddressSanitizer with the
runtime cross-check on (`-DEXTC_RC_GROUP_VERIFY=1`): all 15 runs exit 0, leak nothing, print no
`[groupverify]` line, and produce the same application event stream as arm A.

| scene | what it exercises | A | B | C |
|---|---|---|---|---|
| steady | groups built and replaced in batches | live | live | live |
| half_built | GC triggered while a group is half built, then finished and sealed | live | live | live |
| root_middle | a root points at the middle of a ring, not its head | live | live | live |
| all_dead | every root dropped; slots reused afterwards | collected | 6 groups broken by reuse | 6 groups broken by reuse |
| break_cert | after sealing, a member is given a reference outside the group | object level | 1 group broken | 1 group broken |

Both hazards of section 2 are handled where the write happens, so nothing is collected on a
stale certificate: a reused address breaks the old group at the allocation that reuses it, and
a store from a member to an outsider breaks the group before the write lands (the owner form
looks the group up by owner, the slot form by reverse slab lookup). A broken group falls back to
object-level marking from the next round; the prototype never repairs a certificate silently.
The injected-bug check removes the store guard with a source patch and requires the runtime
cross-check to report 13 unmarked targets: the guard and the cross-check are both load-bearing.

### 7.3 The account

`tools/proto.py --only perf --reps 5` runs each arm five times for the wall clock and once with
the trace on for the counters. `pops` is the number of objects the marker pops, `bits` the
per-member mark bits C writes, `meta` the prototype's static memory.

| config (G N phases batch mutate trace churn) | arm | rounds | pops | lookups | hits | skips | bits | meta (B) | groups died / reused |
|---|---|---|---|---|---|---|---|---|---|
| short 8 256 10 4 8 0 60000 | A | 30 | 59,618 | 0 | 0 | 0 | 0 | 0 | 0 / 0 |
| | B | 30 | 59,618 | 59,618 | 59,517 | 0 | 0 | 1,425,408 | 32 / 32 |
| | C | 30 | 101 | 332 | 231 | 231 | 59,136 | 1,425,408 | 32 / 32 |
| long 8 256 16 1 8 0 60000 | A | 47 | 77,028 | 0 | 0 | 0 | 0 | 0 | 0 / 0 |
| | B | 47 | 77,028 | 77,028 | 76,981 | 0 | 0 | 1,376,256 | 8 / 8 |
| | C | 47 | 47 | 346 | 299 | 299 | 76,544 | 1,376,256 | 8 / 8 |
| lowreuse 8 256 8 8 8 0 60000 | A | 24 | 49,386 | 0 | 0 | 0 | 0 | 0 | 0 / 0 |
| | B | 24 | 49,386 | 49,386 | 49,362 | 0 | 0 | 1,474,560 | 56 / 56 |
| | C | 24 | 24 | 216 | 192 | 192 | 49,152 | 1,474,560 | 56 / 56 |
| scanheavy 8 2048 8 1 8 0 20000 | A | 9 | 82,593 | 0 | 0 | 0 | 0 | 0 | 0 / 0 |
| | B | 9 | 82,593 | 82,593 | 82,024 | 0 | 0 | 1,474,560 | 0 / 0 |
| | C | 9 | 569 | 609 | 40 | 40 | 81,920 | 1,474,560 | 0 / 0 |

The marking volume collapses as intended: C pops 45 to 100 times fewer objects, and the
members it no longer pops are replaced by exactly one mark bit each per round (`bits` equals
members times marked rounds). The dispatch is not free: B looks a group up on every push, and
C keeps that lookup (one hit path plus its own gate) instead of the pushes.

### 7.4 The wall clock

Five interleaved runs per arm, one core, median; the machine is the same WSL2 box as section 1.

| config | A (s) | B (s) | C (s) | B−A | C−B | C/A | RSS A/B/C (kB) |
|---|---|---|---|---|---|---|---|
| short | 0.0056 | 0.0132 | 0.0131 | +0.0076 | −0.0001 | 2.34 | 3,576 / 4,736 / 4,736 |
| long | 0.0072 | 0.0180 | 0.0170 | +0.0108 | −0.0010 | 2.36 | 3,576 / 4,700 / 4,700 |
| lowreuse | 0.0047 | 0.0117 | 0.0114 | +0.0070 | −0.0003 | 2.43 | 3,576 / 4,736 / 4,736 |
| scanheavy | 0.0036 | 0.0105 | 0.0095 | +0.0069 | −0.0010 | 2.64 | 4,152 / 5,312 / 5,312 |

The metadata and dispatch cost more than the skipped scans are worth: B is 2.3 to 2.6 times
slower than A, and C wins back 1 to 5 percent of B, leaving C 2.3 to 2.6 times slower than the
object-level baseline it was supposed to improve. The reason is visible in the account: a push
now costs a random probe into a 1.4 MB table (a cache and TLB miss per object, since the
lookups are one per popped object), while the work C removes (one pop and one four-slot scan per
member) is the same order as the per-member bits it pays instead — about one for one.

### 7.5 When a dead group's slots come back

Three different moments, measured from the per-round `[grpr]` line (live = members still
occupied, reused = member addresses no longer in the group):

- group declared dead: the first round in which `live` is 0. The short, long and lowreuse arms
  see 32, 8 and 56 groups die inside the window; scanheavy sees none.
- slot reusable: the first round in which `reused` is not 0, which is 1 or 2 rounds after the
  group was declared dead in every arm (`reuse_rounds_min`/`_max` in the CSV). A broken group
  makes its slots ordinary objects in the same round it breaks.
- slab capacity returned: never in these shapes. `rel_slabs` is 0 and `cap_bytes` stays at
  1,572,048 B (2,096,064 B for scanheavy) for the whole run, so a group's memory is reusable by
  the allocator but not handed back to the OS. That is the existing capacity policy, not a
  property of the certificate.

### 7.6 What this settles

The certificate works, and it is not where the time goes. The prototype shows the mechanism can
be built without changing the sweep, the barriers or the `live` accounting, and that breaking
it early is cheap; it also shows that paying a per-object dispatch is fatal. A runtime version
would have to make the dispatch disappear — a group-level mark (one bit, not one per member) and
a slab-level "this slab contains group members" flag that lets the marker skip a whole slab
without a table probe — before the skipping could pay for itself. That is the next experiment,
not a compiler-side certificate inference.

What this does not measure: wall clock on other hardware, multi-threaded regions or groups that
span regions (the prototype supports one T2 region and one thread), and certificates a compiler
would have to infer rather than take by hand. Absolute times are small (3.6 to 18 ms) and only
same-run ratios are meaningful.

### 7.7 Reproduce

    bash experiments/t2-group/run.sh                 # every step, including this one
    python3 experiments/t2-group/tools/proto.py --only verify
    python3 experiments/t2-group/tools/proto.py --only perf --reps 5

Raw values are `results/proto_verify.csv`, `results/proto_timing.csv` and
`results/proto_accounting.csv`.

## 8 A/B/C with dedicated slabs: group-level marking

The fourth round showed that skipping a certified group's members saves only 1–10% of the
wall clock, because the per-object address-to-group lookup costs more than the scan it
removes. This round removes that lookup: each certified group gets its own slabs, so a
member's slab header names its group directly, and the third arm marks a whole group with
one round number instead of one bit per member.

### 8.1 Three arms, one container

| arm | compiler flag | layout | marking |
|-----|---------------|--------|---------|
| A | `--rc-group=0` | the ordinary T2 layout | per object |
| B | `--rc-group=3` | dedicated slab container per group | per object |
| C | `--rc-group=4` | the same container and seal path as B | one round number per group per round |

All three arms build the generated C from the same workload and the same object layout
(`src/t2_groups_slab.extc`, a 248-byte node with four reference fields). The switch only
changes the emitted runtime text, and with no flag the text is byte-identical to the
frozen baseline (`tools/emitted_identity.py --check --set core` stays green).

We chose a **dedicated slab** over a contiguous run inside a shared slab. A container slab
is allocated by `extc_rc_slabNew`, linked into the region's slab list but never pushed
onto a size-class chain, so an ordinary allocation can never land in it. Group ownership is
one field (`int32_t gidx`, 1 + group index, 0 for a normal slab) plus one link
(`gnext`), which costs 8 bytes per slab header and O(1) per query. The allocation
granularity is therefore a whole 512 KiB slab: a group's members are carved from the bump
cursor of its own slabs, and a group that does not fill its last slab leaves the tail
unused. A contiguous run inside a shared slab would waste less, but it needs a
slab-side range table, a range check per lookup, and a per-slot unregister on release.

### 8.2 What each arm does

**Allocation (B, C).** While a group is open, `extc_rc_alloc` hands the request to
`extc_rc_groupAllocMember` before it looks at any size class. That function takes the next
slot from the group's last slab, or allocates a new slab, stamps `gidx`, and repeats the
tail of the ordinary allocator: zero the slot, set occupancy, set the mark bit when a round
is in flight, record the type index, bump `bytes`, and update the trace counters. Members of
an open group are not recorded in the address-to-group hash table.

**Seal (B, C).** `extc_rc_groupSeal` checks the container instead of a hash table: every
member must sit at a slot start in a slab owned by this group and in the same region, the
type must have at least one pointer field with offset 0, every non-null reference must point
into the same container, and following offset 0 exactly `count` times must close the cycle.
The seal is the one place where the whole group is walked synchronously: `n` slot checks
plus `n * nptr` reference checks on the mutator's path, once per group.

**Marking (B).** Unchanged from A: every popped object is looked up by address, scanned, and
its mark bit is set.

**Marking (C).** When the marker pops an object, it reads the slab the object sits in (that
pointer is already in hand — no extra lookup), and on a change of slab asks the container
whether this group is certified for this round: sealed, not broken, same region, and sealed
before this round started. The first time a group answers yes in a round it records
`markRound = round` and adds the container's live bytes to the marked set once; every pop
from that group is then skipped. The counters show no per-member work: for the long
configuration, 6,004 rounds with 8 groups give 48,032 group hits (8 groups × 6,004 rounds)
and 54,036 pops total, against 12,386,252 pops in A and B.

**Sweeping (B).** Word-by-word as in A, so a container slab with live members is scanned in
full. This is why B's sweep-word count is *higher* than A's on the long configuration
(1,789,192 against 402,268).

**Sweeping (C).** At a slab boundary the sweep asks the container: a certified group whose
`markRound` equals the current round is held as a whole block (mark bits cleared, cursor
advanced, `skip_sweep` counted); a certified group that was not marked this round is reset
as a whole block if its cross-region bitmap is quiet (the same rule as the whole-slab reset),
otherwise it waits one round; an empty container slab is unlinked and returned to its size
class, and the group records `releaseRound`. A group sealed in the round currently being
swept falls back to word-by-word. Every member walk in C is therefore either the one-off seal
or a whole-block decision; nothing walks members per allocation, per mark pop, or per word.

**Write protection (B, C).** Once sealed, a reference field of a member may only be written
with a non-null member of the same group. Writing null or an outside pointer traps before the
write lands:

```
trap: reclaim: cannot clear a reference of a sealed group: the certificate keeps the whole group alive
trap: reclaim: cannot point a sealed group at an object outside it
```

Because the check happens before the write, no in-flight mark or sweep needs a rollback
path. Hot reference fields inside the group stay writable (scene 7).

### 8.3 Correctness

`python3 tools/proto2.py verify` builds all three arms with AddressSanitizer, runs the eight
scenes, rebuilds the object graph from the workload's event stream in Python, and compares the
per-group live count the runtime reports against the object-level reachable set. Over-retention
and under-retention both fail the driver. Scenes 5 and 6 must trap in B and C and must be
accepted in A. LeakSanitizer is reported separately (no report on any arm).

| scene | shape | A | B | C |
|-------|-------|---|---|---|
| 0 | groups replaced in phases | ok | ok | ok |
| 1 | GC while a group is half built | ok | ok | ok |
| 2 | root points at the middle of a ring | ok | ok | ok |
| 3 | groups live across many rounds | ok | ok | ok |
| 4 | every entry gone, then churn | ok | ok | ok |
| 5 | sealed group, entry's next and prev cleared | accepted | traps | traps |
| 6 | sealed group, member points outside | accepted | traps | traps |
| 7 | sealed group, hot field rewritten inside | ok | ok | ok |

Two injected counter-proofs make the driver red: removing the write protection makes scenes 5
and 6 exit 0 in B and C (caught on four arm-scene runs), and inverting the sweep's round
comparison makes C drop a live group (caught as `gid 1 live 0 vs reach 512`).

Scene 5 in A leaves only the entry of the broken group reachable (the other three groups are
untouched, which is why the reported reachable count is 1,536 = 3 × 512); in C the same write
traps, so the group stays whole.

### 8.4 Time and memory

Seven interleaved repeats per arm, timing build without diagnostics, medians in
`results/proto2_perf_summary.csv`; raw runs in `results/proto2_perf.csv`. Peak RSS comes
from `/usr/bin/time -f %M` so the wrapper's pages are not counted.

| config | groups × members | A ms | B ms | C ms | B/A | C/A | C/B |
|--------|------------------|------|------|------|-----|-----|-----|
| long | 8 × 256 | 413.0 | 506.8 | 375.3 | 1.227 | 0.909 | 0.741 |
| scanheavy | 4 × 2048 | 310.0 | 364.7 | 224.4 | 1.177 | 0.724 | 0.615 |
| short | 4 × 64 | 528.1 | 681.3 | 664.3 | 1.290 | 1.258 | 0.975 |
| big | 2 × 2048 | 613.7 | 715.7 | 459.6 | 1.166 | 0.749 | 0.642 |

Peak RSS (median, kB): long 3,632 / 3,636 / 3,768; scanheavy 6,320 / 6,324 / 6,456;
short 3,632 / 4,212 / 4,344; big 4,208 / 4,596 / 4,728.

**A→B costs 17–29% of the wall clock.** Part of it is the container itself (a 512 KiB
reservation per group, the extra slab header fields, and about 1.55 MB of static metadata);
the larger part is the sweep, whose word count grows 4.4× on the long configuration because
per-member mark bits force container slabs to be scanned word by word.

**B→C returns 26–38%** on long, scanheavy and big: mark pops fall by 229× on the long
configuration (12,386,252 → 54,036), sweep words fall 4–7×, and the whole group is decided in
one place per round. On the short configuration it returns only 2%, so the container is still
2% slower than C.

**C against A:** 9% faster on long, 28% faster on scanheavy, 25% faster on big, and 26%
slower on short. It reserves 3.7 MB more capacity on long (8 × 512 KiB), 2.6 MB more on short,
0.5 MB more on big, and nothing more on scanheavy; RSS moves by 136 kB, 136 kB, 712 kB and
520 kB respectively.

**Only large, long-lived groups win.** Marking rounds per group, measured from
`[grp3] mark_rounds`: long 6,004 each, scanheavy 1,465/1,464, big 5,911 each, short
5,900/5,970/6,017/4,531/3,020/1,510 — the groups are long-lived in every configuration; what
differs is the group size (64 members in short, 256–2,048 elsewhere) and the number of
container slabs wasted. At 64 members the saved per-member work no longer covers the
per-group-per-round bookkeeping and the coarser slab. The crossover measured here sits between
64 and 256 members.

### 8.5 Space, work per allocation, reuse

`python3 tools/proto2.py acc` reruns every configuration with `-DEXTC_RC_TRACE=1` (the
instrumented build; timing never uses it) and writes `results/proto2_accounting.csv` and
`results/proto2_groups.csv`.

| config | arm | rounds | pops | sweep words | epoch marks | skip_sweep | capacity (B) | container (B) |
|--------|-----|--------|------|-------------|-------------|------------|--------------|---------------|
| long | A | 6,004 | 12,386,252 | 402,268 | 0 | 0 | 1,571,328 | 0 |
| long | B | 6,004 | 12,386,252 | 1,789,192 | 0 | 0 | 5,237,760 | 4,194,304 |
| long | C | 6,004 | 54,036 | 252,168 | 48,032 | 48,032 | 5,237,760 | 4,194,304 |
| short | A | 8,920 | 1,880,604 | 645,960 | 0 | 0 | 1,571,328 | 0 |
| short | B | 8,920 | 1,880,604 | 1,197,158 | 0 | 0 | 4,190,208 | 2,097,152 |
| short | C | 8,920 | 35,868 | 334,758 | 26,948 | 26,948 | 4,190,208 | 2,097,152 |

Per allocation, the largest single collector step measured by the pause clock in one
instrumented run is: long 41.5 / 99.0 / 30.3 µs, scanheavy 50.3 / 22.5 / 27.2, short
37.0 / 66.9 / 93.7, big 57.2 / 61.9 / 70.6 (A / B / C). These are single maxima, not
distributions, so they are reported as such and not compared across arms: one sample says
little about a tail. C's seal is the only synchronous member walk
it adds: 2,048 slot checks plus 8,192 reference checks for long (8 groups × 256) and 4,096
plus 16,384 for big, spent once when the group is sealed.

Slot reuse after the last entry disappears, measured on the release configuration (groups
lost their entries after 1,162 completed rounds): both groups recorded `release_round=1,163`,
so the container is returned one round later. In the short configuration 4 of 6 groups are
still live at exit with 2 slabs dropped; nothing is released until the last member dies.

### 8.6 Verdict

Group-level marking pays only when the group is large and long-lived: at 256–2,048 members
with thousands of marking rounds, C beats A by 9–28% and beats B by 26–38%, at the price of
0.5–3.7 MB more reserved capacity and 136–712 kB more resident memory. At 64 members the
per-group bookkeeping and the 512 KiB granularity cost more than the saved member scans, and C
is 26% slower than A. The dominant remaining cost in the winning configurations is the
container's coarse sweep path in B, which C removes by deciding whole slabs; a hybrid that
keeps the address-to-group lookup but allocates each group one slab would land between A and
B, and is not implemented here. Automatic certificate inference is still not justified: the
runtime only now shows a net win, and only for groups a compiler would have to prove large,
closed, and long-lived.

## 9 Limits

- Counts are model reads, not runtime work or time; only the `baseline` arms report wall clock
  and RSS, and only for the six micro shapes.
- The certificate is hand-written and its soundness is checked by an event validator, not by Lean
  and not by the compiler.
- The graph is application-semantic (section 4.2); stack locals, pins and temporaries are not in
  it.
- The T2 program is written for this experiment and its regularity is what makes the certificate
  easy; a real application would probably break the frozen skeleton within a few statements.
- One machine, one compiler, one target. The 50 us arm is timing sensitive: the number of
  completed rounds moves with machine load, which is why three repeats are reported.

## 10 Files

| path | role |
|---|---|
| `run.sh` | runs everything, fails on the first failed check |
| `src/t2_pressure.extc` | shape that drives an 8 MiB allocation while marking is in flight |
| `src/t2_groups.extc` | the T2 ring-group program that exports the event stream |
| `tools/scenarios.py` | which existing programs run T2 |
| `tools/baseline.py` | six shapes, both quota clocks, per-round and summary CSVs |
| `tools/rerun_bigobj.py` | three repeats of pd_bigobj under both clocks, counters and timings split |
| `tools/replay.py` | replay validator, eight shapes, the counterexample self-test |
| `tools/real_trace.py` | builds the T2 program, replays its stream three ways, negative controls |
| `tools/hidden_slots.py` | hidden reference slot bound |
| `tools/t2_reuse.py` | three phased configs, round-aligned reuse and payback ledger |
| `src/t2_groups_phased.extc` | eight groups, staged replacement, garbage churn in the group arena |
| `src/t2_groups_proto.extc` | section 7: the same groups plus the hand-made open/seal calls and the five scenes |
| `src/t2_trace_identity.extc` | regression for the address-identity bug: a reused slot must not carry an old group id |
| `tools/proto.py` | section 7 driver: verify (three arms, five scenes, ASan, injected bug) and perf (five repeats, trace account) |
| `src/t2_groups_slab.extc` | section 8 workload: 248-byte nodes, groups sealed into dedicated slabs, eight scenes |
| `tools/proto2.py` | section 8 driver: verify (eight scenes, object-level cross-check), inject, perf (seven interleaved repeats), acc (trace build) |
| `results/proto_*.csv` | section 7 raw values: verification, wall clock, counters |
| `results/proto2_*.csv` | section 8 raw values: verification, wall clock and RSS, per-arm accounting, per-group marking rounds |
| `results/t2_reuse_*.log.gz` | raw interleaved application and runtime trace per config |
| `results/*.csv` | raw record, written by the scripts |
