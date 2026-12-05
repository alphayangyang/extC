#!/usr/bin/env python3
"""Reproduce data/realapp.tsv: one application outside the corpus.

The application is a separate project and is not part of this repository, so this is the one
table in the paper that the artifact cannot rebuild from a clean checkout.  The script takes the
engine's source directory, builds it with a fixed node budget, runs it three times on one core
through the same measurement shim the other tables use, and writes the rows the table renders.

Two checks decide the claim and are printed rather than recorded: the program's stderr is empty
under the reclamation runtime's reporting variables, and the generated C for the whole engine
contains no occurrence of the run-time prefix.
"""
import argparse, hashlib, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(HERE))))
DATA = os.path.join(os.path.dirname(HERE), "..", "data", "realapp.tsv")
COLUMNS = ["program", "modules", "lines", "searches", "node_cap", "nodes_total",
           "searches_capped", "run", "wall_ms", "rss_kb", "minflt", "majflt",
           "gen_c_bytes", "rc_refs", "tier"]


def run(cmd, cwd=None, stdin=None, env=None):
    proc = subprocess.run(cmd, cwd=cwd, stdin=stdin, env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if proc.returncode != 0:
        sys.exit("%s failed (%d): %s" % (" ".join(cmd), proc.returncode, proc.stderr[-2000:]))
    return proc


def count_lines(engine):
    total = 0
    files = 0
    for name in sorted(os.listdir(os.path.join(engine, "src"))):
        if name.endswith(".extc"):
            files += 1
            with open(os.path.join(engine, "src", name), "rb") as f:
                total += f.read().count(b"\n")
    return files, total


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--engine", default=os.environ.get("GOMOKU_ENGINE"),
                    help="the gomoku engine's source directory (or set GOMOKU_ENGINE)")
    ap.add_argument("--extc", default=os.path.join(ROOT, "build", "extc"))
    ap.add_argument("--positions", type=int, default=300)
    ap.add_argument("--cap", type=int, default=60000)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--out", default=DATA)
    args = ap.parse_args()
    if not args.engine:
        sys.exit("pass --engine or set GOMOKU_ENGINE to the gomoku engine source directory")
    for path in (args.extc, os.path.join(args.engine, "src"), os.path.join(args.engine, "tools", "mkcap.py")):
        if not os.path.exists(path):
            sys.exit("missing %s" % path)

    work = tempfile.mkdtemp(prefix="extc-realapp-")
    src = os.path.join(work, "src")
    probe_in = os.path.join(work, "positions.txt")
    run(["python3", os.path.join(HERE, "positions.py"),
         os.path.join(args.engine, "data", "lab_rapfi4.jsonl"),
         "-n", str(args.positions), "-o", probe_in])
    run(["python3", os.path.join(args.engine, "tools", "mkcap.py"), "--src",
         os.path.join(args.engine, "src"), "--dst", src, "--cap", str(args.cap),
         "--main", os.path.join(args.engine, "tests", "det_probe.extc")])

    binary = os.path.join(work, "engine")
    run([args.extc, "--build", "-o", binary, src])
    ctext = os.path.join(work, "engine.c")
    run([args.extc, "-w", "--no-line-map", "-o", ctext, "main.extc"], cwd=src)
    with open(ctext, "rb") as f:
        generated = f.read()
    rc_refs = generated.count(b"extc_rc_")

    shim = os.path.join(work, "shim")
    run(["cc", "-O2", "-std=c11", "-o", shim, os.path.join(ROOT, "bench", "gc", "v2", "shim.c")])

    env = dict(os.environ, EXTC_RC_PAUSE="1", EXTC_RC_SLOWSTEP="0.001", EXTC_RC_STATS="1")
    modules, lines = count_lines(args.engine)
    rows, digests, errsizes = [], [], []
    for rep in range(args.reps):
        out = os.path.join(work, "out%d.txt" % rep)
        err = os.path.join(work, "err%d.txt" % rep)
        proc = run([shim, "--pin", "2", "--out", out, "--err", err, "--", binary],
                   stdin=open(probe_in), env=env)
        fields = dict(kv.split("=", 1) for kv in proc.stdout.split())
        with open(out, "rb") as f:
            stdout = f.read()
        with open(out) as f:
            searches = nodes = capped = 0
            for line in f:
                toks = line.split()
                searches += 1
                nodes += int(toks[3])
                capped += 1 if int(toks[3]) >= args.cap - 1000 else 0
        digests.append(hashlib.sha256(stdout).hexdigest())
        errsizes.append(os.path.getsize(err))
        rows.append({c: v for c, v in zip(COLUMNS, [
            "gomoku-engine", modules, lines, searches, args.cap, nodes, capped, rep + 1,
            fields["ms"], fields["rss_kb"], fields["minflt"], fields["majflt"],
            len(generated), rc_refs, "T0" if rc_refs == 0 else "?"])})

    ok = True
    if rc_refs != 0:
        print("FAIL: generated C contains %d run-time references, so this is not a T0 program" % rc_refs)
        ok = False
    if any(errsizes):
        print("FAIL: stderr is not empty (%s bytes), so the run time reported something" % errsizes)
        ok = False
    if len(set(digests)) != 1:
        print("FAIL: the runs did not print identical output: %s" % digests)
        ok = False
    print("generated C %d bytes, %d run-time references" % (len(generated), rc_refs))
    print("stderr sizes %s, output sha256 %s" % (errsizes, digests[0][:16]))
    for r in rows:
        print("run %s: %s ms, %s kB, %s minor faults, %s major faults" % (
            r["run"], r["wall_ms"], r["rss_kb"], r["minflt"], r["majflt"]))
    if not ok:
        sys.exit(1)

    with open(args.out, "w") as f:
        f.write("\t".join(COLUMNS) + "\n")
        for r in rows:
            f.write("\t".join(str(r[c]) for c in COLUMNS) + "\n")
    print("wrote %s" % os.path.relpath(args.out, ROOT))


if __name__ == "__main__":
    main()
