# Gate budget

Status: current · measured 2026-12-03 · version 0.0.2-alpha

A gate earns its place by changing a decision: it turns "this might be broken" into a verdict before
a commit, a push or a release. It stops earning it when the same verdict is cheaper to obtain, when
it cannot fire (not wired into any tier that runs), or when it only re-freezes a snapshot. This file
fixes the time budget, the three clocks, and the admission rules.

The numbers below are measured on the author machine (Intel Core Ultra 9 275HX, 24 threads, WSL2
6.18, warm build, default `-j4`) — not targets copied from another project. Re-measure before
claiming that a gate or a tier got cheaper. Per-item times: `./check.sh --list` (cached in
`/tmp/extc-check-times.tsv`).

## Three clocks

| Clock | Command | Budget | Must catch |
|---|---|---|---|
| edit loop | `make -j"$(nproc)"` + `./check.sh smoke` | ≈21 s | build errors, warnings, crashes and wrong verdicts on the high-signal smoke set |
| commit | `./check.sh` (default = `precommit`) | ≈2.5 min | everything a commit can break, except minute-scale deep dives and frozen snapshots — including data races in the thread runtime (`gate-tsan`), the generated-C prologue in a non-GNU dialect (`gate-prologue`), the release archive's research-layer split (`gate-archive`), the standard library's inline C bodies (`gate-inline-c`), and the platform seam ledger (`gate-platform-seam`) |
| push | `./check.sh nobench` | ≈2.5 min | the same, plus the corpus perturbation run |
| daily / weekly | `./check.sh nightly` | ≈4.5 min | the whole-suite assert run, `lvl-witness`, the reclaim ledger |
| release / codegen | `./check.sh all`, `./check.sh ratchet` | 15+ min | ASan/UBSan corpus, benchmarks, frozen-artifact drift |

Measured 2026-11-30, after the tier split; the `precommit` row re-measured 2026-12-01 with the
thread suite and `gate-tsan` added, and the four lower rows re-measured 2026-12-02 with
`gate-prologue` added:

| Command | Wall | Result |
|---|---|---|
| `./check.sh smoke` | 21 s | 16 pass / 0 fail |
| `./tests/run.sh` | 108 s | 380 / 0 |
| `./tests/run.sh` with `EXTC_DBG=1` | 108 s | 380 / 0, no `[assert]`/`[fallback]` hit |
| `./check.sh` (precommit) | 150 s | 164 pass / 2 skip / 0 fail, 166 items |
| `./check.sh ci` | 117 s | 100 / 0 |
| `./check.sh nobench` | 154 s | 165 pass / 2 skip / 0 fail, 167 items |
| `./check.sh nightly` | 254 s | 168 pass / 2 skip / 0 fail, 170 items |
| `./check.sh all` | ≥853 s lower bound | full corpus + benchmarks |
| `make status` | ≈155 s | precommit once, then the last-green timestamp |

Why the split: before it, the same 380 cases ran two or three times (`tests/run.sh`, `precommit`,
`make status`), the bare `./check.sh` meant the fifteen-minute `all` tier, and the most expensive
assert run (`tests-assert`, 111 s) was wired into neither CI nor precommit — it had been red since
the day it was added, because its nodepth criterion read a debug `[note]` line as a diagnostic.
The split costs no coverage: every item still runs on some tier.

`nobench` is now only ~16 s above `precommit` (one corpus-perturbation item, off the parallel
critical path), so the two clocks are nearly the same length; both exist so that the push-time
command can carry its own name and its own additions.

## What each tier leaves out

| Tier | Leaves out | Why |
|---|---|---|
| `smoke` | everything except the 16 high-signal items | edit loop |
| `precommit` (default) | `tests-assert`, `lvl-witness`, `gate-reclaim-ledger`, `gate-perturb-run`, ratchet items | minute-scale, or frozen snapshots |
| `nobench` | whole-suite `tests-assert`, `lvl-witness`, `gate-reclaim-ledger` | the same three deep dives; `gate-perturb-run` is back |
| `nightly` | ratchet items | ratchet is for codegen changes, not a calendar |
| `ci` | benchmarks, callgrind/perf, minute-scale deep dives | shared runner; correctness only |

The assert channel is never fully dark: `tests-assert-nodepth` (`EXTC_DBG=1 ./tests/features/run.sh`,
≈3 s) runs in `precommit`, `nobench` and `ci`. The full 380-case assert run stays in `nightly`.

## Admission rules

1. **A new gate must cite the real bug it caught, or cost ≤2 s.** A gate with no incident behind it
   and a minute of wall clock is a hypothesis, not a criterion.
2. **A gate that fires in neither `precommit` nor `ci` does not count.** Wiring is part of the gate.
   Every gate that owns an injection self-test ("inject the bad shape, require red") must keep at
   least one of its checks on a clock that actually runs.
3. **Baselines are net-zero.** The frozen artifacts are capped at today's 29 files / 2,651 lines:
   add one, delete one. Re-freezing a baseline is a deliberate act with a written reason, never a
   reflex to a red run.

The gate set is **frozen until the next minor release (0.0.3)**: no new gate, no new baseline, no new
meta-gate, unless it replaces one. The bandwidth goes back to the language, the standard library and
the paper.

Four exceptions are recorded. `gate-tsan` (2026-12-01) was added as milestone M6 of the approved
concurrency plan. It runs the runnable `tests/threads` fixtures under ThreadSanitizer and requires
zero reports; it costs 0.8 s, owns an injection self-test (a hand-written racing program must be
reported, so a toolchain that silently stops instrumenting turns the gate red instead of green), and
is wired into `precommit`, `nobench` and `nightly`. It is deliberately not in `ci`: TSan aborts with
`unexpected memory mapping` on containers with high ASLR entropy, which is the runner's property,
not the code's.

`gate-prologue` (2026-12-02) came out of the tcc build-speed survey: the generated prologue defined
`EXTC_INLINE` / `EXTC_UNUSED` / `EXTC_MALLOC` / `EXTC_NOINLINE` only inside
`#if defined(__GNUC__) || defined(__clang__)`, so `EXTC_UNUSED static ...` in the coroutine, par and
plate text was fatal to any other C compiler (`';' expected (got "static")`). It preprocesses a few
generated files in two dialects (`-U__GNUC__ -U__clang__` selects the non-GNU branch), requires zero
leftover `EXTC_` identifiers, owns an injection self-test (delete the `#else` definition, require
red), costs 0.2 s, and is wired into `ci`, `precommit`, `nobench` and `nightly`.

`gate-archive` (2026-12-03) pins the release archive at the 0.0.2 release, which is also what
lifted the freeze: the window now runs to 0.0.3. It does not chase an incident — `git archive` had
never been exercised, so every source package shipped the 1.2 MB of research records and the LaTeX
sources, although `paper/` and `prototype/` are not what this repository releases. The criterion
is bidirectional (every research path absent, nothing else absent, the research layer still in the
repository, the excluded set inside a byte band, widened to 5 MB when the rewritten paper landed), owns a five-case injection self-test (`--selftest`:
a dropped rule, a runaway rule, deleted evidence, a missing build file), costs 0.16 s, and is wired
into `ci`, `precommit`, `nobench` and `nightly`.

`gate-inline-c` (2026-12-04) belongs to the inline C milestone, which the freeze does not cover: the
point of `inline_c` is that the C the runtime already contains becomes visible to a checker, and a
manifest nobody compares against the emitted bodies is not visibility. It compares
`--dump-c-bodies` with `stdlib/inline-c.tsv` in both directions, compiles each file's bodies as one
translation unit under gcc and clang with `-Werror`, holds the text to a line budget, and owns a
three-case injection self-test (an unlisted body, an empty reason, a body that trips `-Werror`). It
costs under 0.2 s and is wired into `ci`, `precommit`, `nobench` and `nightly`. The manifest is a new
frozen artifact, so the net-zero rule in the list above moves the frozen set from 29 files · 2,651
lines to 30 · 2,688 (thirty-seven bodies after the thread runtime joined): the deliberate act with a written reason that rule 3 asks for.

`gate-platform-seam` (2026-12-04) closes the inline C milestone: the point of moving the runtime's C
into the standard library was to make the platform surface visible, and a surface nobody accounts for
is only half visible. It reads the standard library's C bodies through `--dump-c-bodies` and the
compiler's emitted string literals directly, collects the non-ISO headers and symbols on both sides,
and requires that the set of files it finds equals the set of rows in `stdlib/platform-seam.tsv` in
both directions, that every row explains why the call lives where it does, and that every row points
at an existing test. It owns a five-case injection self-test (an unlisted body file, a stale row, an
empty reason, a missing test, a clean ledger), costs 0.11 s, and is wired into `ci`, `precommit`,
`nobench` and `nightly`. The ledger is a new frozen artifact: the frozen set moves from 30 files ·
2,688 lines to 31 · 2,703.

`gate-scale` was re-measured on 2026-12-03, after GitHub Actions reported `stmts20000` at
20.7–24.3 s against a 20 s budget on 4-vCPU runners while the author machine needs 8.9 s for the same
case. Its time budgets are a report, not a verdict: a case that exceeds its threshold prints one line
and still passes, and only "no verdict within the wait bound" (four times the threshold, at least
30 s) or a crash fails. That is the gate's actual claim — a finite verdict on pathological input —
and it is the claim a shared runner can settle; comparing wall time across machines cannot. A
calibration factor was tried first and does not hold: under a half-CPU cgroup the calibration case
slowed 1.9× while `stmts20000` slowed 5×, so no single factor covers the case list.

## Audit

Gates are audited by their failure history, not by counting them. Once a quarter (next: at 0.0.3),
produce a table of "last time this gate failed" from `git log` and the CI history:

* no recorded failure and >1 s: downgrade a tier, or delete;
* a gate that has never been red on a real change: candidate for deletion;
* a gate whose only failures were its own re-freezes: candidate for deletion;
* a gate that failed only on machine-specific calibration: move it out of the shared tiers.

The audit also re-measures this file's table. A budget line that no longer matches the machine is a
documentation bug, fixed like any other.

## Known debt (accepted, not hidden)

* Six meta-gates (`gate-wiring`, `gate-doc-refs`, `gate-inject-anchors`, `gate-skip-table`,
  `gate-invariant-table`, `gate-note-part`) could merge into one pass; today they are separate items.
* `gate-perturb-corpus` runs its full corpus only in `all` (the lower bound above); the weekly
  sample is not automated yet.
* The full `tests-assert` run is nightly-only; the nodepth subset is the always-on sliver.
* 29 baselines / 2,651 lines remain; the cap is a number to shrink, not to grow.
* `gate-tsan` covers the thread fixtures only; the reclaim and coroutine runtimes are exercised under
  TSan indirectly (whatever the fixtures happen to use), not by a corpus of their own.
