"""Bridge to an optional, locally maintained regression checkout."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("mode", choices=("check-full", "benchmark"))
parser.add_argument("checkout", type=Path)
args = parser.parse_args()
suite = args.checkout.resolve()
if suite == root or not (suite / "tools/check.py").is_file():
    sys.exit("Set VALIDATION to a separate extC validation checkout.")
if args.mode == "benchmark":
    out = Path(tempfile.mkdtemp(prefix="gc-v2-", dir=root / "build"))
    print("Benchmark output:", out, flush=True)
    env = dict(os.environ, B=str(out), TSV=str(out / "timings.tsv"),
               EXTC=str(root / "build/extc"), STDLIB=str(root / "stdlib"))
    for mode in ("build", "align", "bench"):
        subprocess.run(["bash", "bench/gc/v2/run.sh", mode, "--lang", "extc"],
                       cwd=suite, env=env, check=True)
else:
    # The extended harness rebuilds its compiler. Refuse stale inputs.
    for name in ("src", "runtime", "include", "stdlib", "tools/embed.c", "VERSION"):
        exclusions = ["--exclude=*.md", "--exclude=audit"]
        if name == "stdlib":
            # The extended checkout carries two test manifests and its own
            # generated header. Compare all import records, including order.
            exclusions.extend(["--exclude=inline-c.tsv", "--exclude=platform-seam.tsv", "--exclude=INDEX"])

            def records(tree):
                return [row for row in (tree / "stdlib/INDEX").read_bytes().splitlines()
                        if not row.startswith(b"#")]

            if records(root) != records(suite):
                sys.exit("Synchronize stdlib/INDEX in the validation checkout first.")
        if subprocess.run(["diff", "-qr", *exclusions,
                           root / name, suite / name]).returncode:
            sys.exit("Synchronize compiler inputs in the validation checkout first.")
    sys.exit(subprocess.call(["./check.sh", "nightly"], cwd=suite))
