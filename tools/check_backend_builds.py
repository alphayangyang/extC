"""Build each compiler without the other backend's source or object files."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def check_embed(tree, profile):
    """A failed include must stop the build even when buffered writes succeed."""
    embed = tree / "build" / (profile + "-only") / "embed"
    source = tree / "input"
    output = tree / "fixture.inc"

    def generate(path, lines, success):
        args = ["--lines", source, path] if lines else [source, path, "fixture"]
        run = subprocess.run([embed, *args], cwd=tree, capture_output=True, timeout=10)
        if run.returncode != (0 if success else 1) or (not success and b"embed:" not in run.stderr):
            raise RuntimeError((args, run.returncode, run.stderr[:500]))

    source.write_bytes(b"abc\n")
    generate(output, True, True)
    if output.read_bytes() != b'    "abc\\n",\n':
        raise RuntimeError("incorrect embedded line")
    if Path("/dev/full").is_char_device():
        for lines in (True, False):
            generate("/dev/full", lines, False)
    source.write_bytes(b"a\0b")
    generate(output, True, False)
    generate(output, False, True)
    if b"0x61, 0x00, 0x62," not in output.read_bytes():
        raise RuntimeError("incorrect embedded bytes")


def check(profile, absent):
    with tempfile.TemporaryDirectory(prefix="extc-" + profile + "-") as directory:
        tree = Path(directory)
        for name in ("Makefile", "VERSION", "tools/embed.c", "tools/check_backend_boundaries.py"):
            (tree / name).parent.mkdir(exist_ok=True)
            shutil.copyfile(ROOT / name, tree / name)
        for name in ("runtime", "stdlib", "src"):
            shutil.copytree(ROOT / name, tree / name,
                            ignore=lambda path, names: [absent] if Path(path) == ROOT / "src" else [])
        env = dict(os.environ, EXTC_STD=str(tree / "stdlib"), EXTC_BACKEND="",
                   EXTC_COMPTIME_CACHE_DIR=str(tree / "cache"))
        for key in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "PROFILE"):
            env.pop(key, None)
        subprocess.run(["make", "-sj4", "PROFILE=" + profile, "check-backend-boundaries"],
                       cwd=tree, env=env, check=True, timeout=120)
        check_embed(tree, profile)
        exe = tree / ("build/extc-" + profile)

        def run(program, *args, expect=0, backend=""):
            result = subprocess.run([program, "-w", *args], cwd=ROOT,
                                    env=dict(env, EXTC_BACKEND=backend), capture_output=True, timeout=30)
            if result.returncode != expect or (expect and result.stdout):
                raise RuntimeError((program, args, backend, result.returncode, result.stderr[:500]))
            return result.stdout

        for path in ("tests/codegen/list-return.extc", "tests/comptime/loop.extc",
                     "tests/codegen/escape-promotion.extc", "examples/linked-list.extc"):
            expected = run(ROOT / "build/extc", "--backend=" + profile, path)
            if not expected or run(exe, path) != expected:
                raise RuntimeError(f"{profile} output mismatch for {path}")
        path = "tests/codegen/list-return.extc"
        run(exe, "--backend=" + absent, path, expect=2)
        run(exe, path, backend=absent, expect=2)
        run(exe, "--dump-mir-compare", path, expect=2)
        run(exe, "--dump-c-bodies" if profile == "mir" else "--dump-mir", path, expect=2)
        if profile == "mir" and run(exe, "--dump-mir", path) != run(ROOT / "build/extc", "--dump-mir", path):
            raise RuntimeError("MIR report depends on Legacy")
        print(f"{profile} passed without src/{absent}")


if __name__ == "__main__":
    check("mir", "legacy")
    check("legacy", "mir")
