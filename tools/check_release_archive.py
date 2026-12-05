#!/usr/bin/env python3
"""Check the release archive: what git archive leaves out, and what it must keep.

The repository keeps the research layer (paper/, prototype/, the reclaim probe
records) as the evidence chain behind design decisions. The release archive ships the
compiler: a clean unpack has to build with make, run its own gates, and not carry
research records.

Two directions are pinned:

  * forward  every path under paper/ or prototype/, and every record named in
             RESEARCH_MD, is absent from the archive;
  * reverse  nothing else is absent, and every path the build or the self-checks
             need is present.

RESEARCH_MD is spelled out on purpose. A new probe record that should be excluded has
to be named here by hand, so the archive cannot grow a hole silently.

Pinned as well: the research layer is still in the repository (this gate is about the
archive, not about deleting evidence) and the exclusion stays inside a byte band
(lower bound guards the mechanism, upper bound guards a runaway rule).

The gate measures the committed tree, because that is what a release tag archives.
Files that exist only in the working tree take part once committed, so the gate can
run before the commit that introduces them.

Usage:
    python3 tools/check_release_archive.py --gate      one ok line, exit 0
    python3 tools/check_release_archive.py --selftest  judge() on synthetic trees
"""

import io
import subprocess
import sys
import tarfile

# Research directories: everything under them is left out of the archive.
RESEARCH_DIRS = ("paper/", "prototype/")

# Research records outside those directories, left out one by one.
RESEARCH_MD = (
    "tests/reclaim-perf/BARRIERLESS-RECON.md",
    "tests/reclaim-perf/CACHE-AUDIT.md",
    "tests/reclaim-perf/CHAIN-BLOCKERS.md",
    "tests/reclaim-perf/DEATH-CERT-RECON.md",
    "tests/reclaim-perf/IDLE-BLOCKERS.md",
    "tests/reclaim-perf/IDLE-FORMAL-SPEC.md",
    "tests/reclaim-perf/IDLE-PROJECTION-RECON.md",
    "tests/reclaim-perf/LOCALSTORE-IMPL.md",
    "tests/reclaim-perf/MARK-MODEL.md",
    "tests/reclaim-perf/NARROW-PROBE-DEH.md",
    "tests/reclaim-perf/NARROW-PROBE.md",
    "tests/reclaim-perf/PAGE-DIRTY-RECON.md",
    "tests/reclaim-perf/STOREPATH-RECON.md",
    "tests/reclaim-perf/SWEEP-CENSUS.md",
    "tests/reclaim-perf/SWEEP-SLICE-PROTO.md",
    "tests/reclaim-perf/SWEEP-SLICE-RECON.md",
    "tests/reclaim-perf/TAXMAP.md",
    "tests/reclaim-perf/TRIGGER-SWEEP-RECON.md",
    "tests/reclaim-unified/DESIGN.md",
    "tests/reclaim-unified/RECON.md",
    "tests/reclaim-rootstack/RECON.md",
    "tests/reclaim-idle/report-refactor.md",
    "tests/escape-fuzz/RECON.md",
    "bench/gc/APP-STALL.md",
    "bench/gc/DIGRAPH.md",
    "bench/gc/FINDINGS.md",
    "bench/gc/GO-PAUSE.md",
    "bench/gc/HUMAN-SHAPES.md",
    "bench/gc/SHAPES.md",
    "bench/gc/SPECTRUM-MATRIX.md",
    "bench/gc/SPECTRUM.md",
    "bench/gc/USER-STALL.md",
    "bench/app/STALL.md",
)

# Records that document or back a harness the package keeps, so they stay.
KEEP_MD = (
    "tests/reclaim-perf/README.md",
    "bench/gc/PAUSE-CORPUS.md",
    "bench/app/RESULTS.md",
)

# A clean unpack has to build, smoke, and reach the self-check battery.
REQUIRED = (
    ".gitattributes",
    ".gitignore",
    "CONTRIBUTING.md",
    "GATE-BUDGET.md",
    "LICENSE",
    "Makefile",
    "NOTICE",
    "README.md",
    "README.zh.md",
    "RELEASE.md",
    "VERSION",
    "check.sh",
    "docs/README.md",
    "examples/hello.extc",
    "src/main.c",
    "stdlib/prelude.extc",
    "tests/threads/run.sh",
    "tests/run.sh",
    "tools/check.py",
    "tools/check_comptime.py",
    "tools/check_release_archive.py",
    "tools/platform/README.md",
    "tools/platform/run.sh",
)

# The research layer must stay in the repository, not move out to shrink the archive.
KEEP_DIRS = (("paper/", 40), ("prototype/", 30))

# Byte and file band for the exclusion. The mechanism leaves out roughly 4.5 MB of
# records (the research layer carries the paper sources and PDFs); a vanished
# .gitattributes rule reads as zero, a runaway rule as millions.
EXCLUDED_MIN_FILES = 100
EXCLUDED_MIN_BYTES = 2_000_000
EXCLUDED_MAX_BYTES = 5_000_000


def git(*args):
    """Run one git command and return its bytes."""
    return subprocess.run(["git", *args], check=True, capture_output=True).stdout


def headtree():
    """Return {path: size} for every blob in the committed tree."""
    out = git("ls-tree", "-r", "-l", "-z", "HEAD")
    files = {}
    for rec in out.decode("utf-8").split("\0"):
        if not rec or "\t" not in rec:
            continue
        meta, path = rec.split("\t", 1)
        fields = meta.split()
        if len(fields) >= 4 and fields[1] == "blob":
            files[path] = int(fields[3])
    return files


def archive():
    """Return {path: size} for what git archive HEAD ships."""
    out = git("archive", "--format=tar", "HEAD")
    files = {}
    with tarfile.open(fileobj=io.BytesIO(out), mode="r:") as tar:
        for m in tar.getmembers():
            if m.isfile():
                files[m.name] = m.size
    return files


def is_research(path):
    """True for a path the archive leaves out."""
    return path.startswith(RESEARCH_DIRS) or path in RESEARCH_MD


def judge(tree, shipped):
    """Return the list of problems for one (repository, archive) pair, empty when fine."""
    excluded = set(tree) - set(shipped)
    problems = []

    missing = [p for p in REQUIRED if p not in tree]
    if missing:
        problems.append("missing from the repository: " + ", ".join(missing))

    missing_req = [p for p in REQUIRED if p in tree and p not in shipped]
    if missing_req:
        problems.append("the archive is missing build/self-check files: " + ", ".join(missing_req))

    still_there = sorted(p for p in shipped if is_research(p))
    if still_there:
        problems.append(
            "the archive still ships %d research paths, e.g. %s"
            % (len(still_there), ", ".join(still_there[:3]))
        )

    leaked = sorted(p for p in excluded if not is_research(p))
    if leaked:
        problems.append(
            "the archive drops %d paths that are not research, e.g. %s"
            % (len(leaked), ", ".join(leaked[:3]))
        )

    dropped = [p for p in KEEP_MD if p in tree and p not in shipped]
    if dropped:
        problems.append("the archive must keep harness documentation: " + ", ".join(dropped))

    tracked_sh = {p for p in tree if p.endswith("run.sh") and not is_research(p)}
    if tracked_sh != {p for p in shipped if p.endswith("run.sh")}:
        lost_sh = sorted(tracked_sh - set(shipped))
        problems.append("run.sh coverage differs from the repository: missing " + ", ".join(lost_sh[:3]))

    thin = [name for name, least in KEEP_DIRS if sum(1 for p in tree if p.startswith(name)) < least]
    if thin:
        problems.append("the research layer left the repository: " + ", ".join(thin))

    nbytes = sum(tree[p] for p in excluded)
    if len(excluded) < EXCLUDED_MIN_FILES or not EXCLUDED_MIN_BYTES <= nbytes <= EXCLUDED_MAX_BYTES:
        problems.append(
            "the exclusion is %d files / %d bytes, outside the band %d files / %d..%d bytes"
            % (len(excluded), nbytes, EXCLUDED_MIN_FILES, EXCLUDED_MIN_BYTES, EXCLUDED_MAX_BYTES)
        )
    return problems


def selftest():
    """Feed judge() synthetic trees: one clean case and four injected faults."""
    paper = {("paper/p%d.tex" % i): 30_000 for i in range(80)}
    prot = {("prototype/p%d.c" % i): 100 for i in range(40)}
    research = {p: 20 for p in RESEARCH_MD}
    plain = {
        "Makefile": 10,
        "README.md": 10,
        "src/main.c": 10,
        "tests/reclaim-perf/run.sh": 10,
        "tests/threads/run.sh": 10,
        "bench/gc/PAUSE-CORPUS.md": 10,
        "tests/reclaim-perf/README.md": 10,
        "bench/app/RESULTS.md": 10,
    }
    for p in REQUIRED:
        plain.setdefault(p, 10)
    tree = dict(plain, **paper, **prot, **research)

    def clean(excluded):
        return {p: s for p, s in tree.items() if p not in excluded}

    base = set(paper) | set(prot) | set(research)
    nothing = {p: s for p, s in tree.items() if not p.startswith(("paper/", "prototype/"))}
    cases = [
        ("clean", tree, clean(base), ""),
        ("rule dropped", tree, clean(set(research)), "still ships"),
        ("runaway rule", tree, clean(base | {"src/main.c"}), "not research"),
        ("required gone", {p: s for p, s in tree.items() if p != "Makefile"}, clean(base), "missing from the repository"),
        ("evidence deleted", nothing, clean(base), "left the repository"),
    ]
    bad = 0
    for name, tr, sh, want in cases:
        got = judge(tr, sh)
        hit = any(want in g for g in got) if want else not got
        if not hit:
            bad += 1
            print("selftest FAIL %s: want %r, got %r" % (name, want or "no problem", got))
    if bad:
        return 1
    print("ok release-archive selftest: %d cases" % len(cases))
    return 0


def main():
    """Run every assertion and print one line."""
    if "--selftest" in sys.argv[1:]:
        return selftest()
    tree = headtree()
    shipped = archive()
    problems = judge(tree, shipped)
    if problems:
        for p in problems:
            print("release-archive: " + p, file=sys.stderr)
        return 1
    excluded = set(tree) - set(shipped)
    nbytes = sum(tree[p] for p in excluded)
    pct = 100.0 * nbytes / max(1, sum(tree.values()))
    print(
        "ok release-archive: archive %d files / %d bytes; left out %d research files / %d bytes (%.1f%%); "
        "required %d present; research layer kept (paper %d, prototype %d)"
        % (
            len(shipped),
            sum(tree.values()),
            len(excluded),
            nbytes,
            pct,
            sum(1 for p in REQUIRED if p in shipped),
            sum(1 for p in tree if p.startswith("paper/")),
            sum(1 for p in tree if p.startswith("prototype/")),
        )
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())