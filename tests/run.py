"""Compile and check the public examples and regression cases."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TESTS = ROOT / "tests"
BUILD = ROOT / "build"
EXTC = BUILD / ("extc.exe" if os.name == "nt" else "extc")


def check_case(name, expected, run_dir, opt):
    negative = name.startswith("tests/diagnostics/")
    flags = ["--diagnostics-json"] if negative else ["--run", "-O" + opt]
    env = dict(os.environ, EXTC_BACKEND="mir", EXTC_STD=str(ROOT / "stdlib"), EXTC_RUN_DIR=str(run_dir),
               EXTC_COMPTIME_CACHE_DIR=str(run_dir / "cache"))
    try:
        proc = subprocess.run([EXTC, *flags, name], cwd=ROOT, env=env,
                              stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as error:
        return str(error)
    if negative:
        try:
            records = [json.loads(line) for line in proc.stdout.splitlines()]
            error = next(r for r in records if r["severity"] == "error")
            actual = [error["code"], error["line"], error["message"]]
            if proc.returncode == 1 and actual == expected and error["file"] == name:
                return None
        except (ValueError, KeyError, TypeError, StopIteration):
            pass
    elif proc.returncode == 0 and (proc.stdout.replace(b"\r\n", b"\n") if os.name == "nt" else proc.stdout) == expected.encode("utf-8"):
        return None
    return (f"expected {expected!r}\nexit {proc.returncode}\n"
            f"stdout {proc.stdout!r}\nstderr {proc.stderr!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--examples", action="store_true", help="only run examples")
    parser.add_argument("--optimized", action="store_true",
                        help="run the executable cases at -O3 (skip diagnostics)")
    args = parser.parse_args()
    if not EXTC.is_file():
        parser.error("missing build/extc, run make first")

    cases = json.loads((TESTS / "expected.json").read_text(encoding="utf-8"))
    folders = ["examples"] if args.examples else ["examples", "tests"]
    sources = sorted(p.relative_to(ROOT).as_posix()
                     for folder in folders for p in (ROOT / folder).rglob("*.extc"))
    selected = {name for name in cases if name.split("/")[0] in folders}
    if not sources or set(sources) != selected:
        parser.error(f"source/expectation mismatch: {sorted(selected ^ set(sources))}")

    if args.optimized:
        sources = [p for p in sources if not p.startswith("tests/diagnostics/")]
        if not sources:
            parser.error("no executable cases")
    failures = 0
    with tempfile.TemporaryDirectory(dir=BUILD, prefix="public-") as tmp:
        with ThreadPoolExecutor(max_workers=min(os.cpu_count() or 1, 4)) as pool:
            jobs = {}
            for i, name in enumerate(sources):
                run_dir = Path(tmp) / str(i)
                run_dir.mkdir()
                jobs[name] = pool.submit(check_case, name, cases[name], run_dir,
                                         "3" if args.optimized else "0")
            for name, job in jobs.items():
                problem = job.result()
                if problem:
                    print(f"FAIL {name}\n{problem}")
                    failures += 1
    print(f"{len(sources) - failures} passed, {failures} failed")
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
