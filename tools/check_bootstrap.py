"""Compare an isolated C bootstrap with the normal toolchain on a C ABI leaf."""
import json
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LEAF = """@export fn digitValue(b: u8) -> i32 {
    if b >= 48 && b <= 57 { return i32(b) - 48 }
    return -1
}
"""
HOST = """#include <stdint.h>
extern int32_t digitValue(uint8_t);
int main(void) {
    for (int n = 0; n < 256; n++)
        if (digitValue(n) != (n >= 48 && n <= 57 ? n - 48 : -1)) return 1;
    return 0;
}
"""


def main():
    build = ROOT / "build"
    version = (ROOT / "VERSION").read_text().strip()
    cc = os.environ.get("CC", "cc")
    env = {k: v for k, v in os.environ.items() if not k.startswith("EXTC_")}
    env["EXTC_STD"] = str(ROOT / "stdlib")
    # Copy into a source-only tree so no prebuilt helpers or build products
    # can satisfy a missing dependency in the C seed.
    with tempfile.TemporaryDirectory(prefix="extc-seed-") as tmp:
        work = Path(tmp)
        for name in ("src", "runtime", "include", "stdlib"):
            shutil.copytree(ROOT / name, work / name)
        (work / "negative.extc").write_bytes((ROOT / "tests/diagnostics/moved.extc").read_bytes())
        for name in ("VERSION", "Makefile", "tools/embed.c"):
            (work / name).parent.mkdir(exist_ok=True)
            shutil.copyfile(ROOT / name, work / name)
        sp.run(["make", "-s", "-j4", "FORGE_BOOTSTRAP=0"], cwd=work,
               env={k: v for k, v in env.items() if k != "EXTC_STD"}, check=True)
        (work / "digit.extc").write_text(LEAF)
        (work / "host.c").write_text(HOST)
        outputs = []
        for exe, lib in [(work / "build/extc", work / "stdlib"), (build / "extc", ROOT / "stdlib")]:
            current = dict(env, EXTC_STD=str(lib))

            def run(*args):
                return sp.check_output([exe, *args], cwd=work, env=current)

            if run("-V").splitlines()[0] != ("extc " + version).encode():
                raise SystemExit("Unexpected compiler version")
            outputs.append(run("--freestanding", "--emit-mir-c", "digit.extc"))
            reject = sp.run([exe, "--diagnostics-json", "negative.extc"], cwd=work,
                            env=current, stdout=sp.PIPE)
            codes = [json.loads(line).get("code") for line in reject.stdout.splitlines()]
            if reject.returncode != 1 or "E0305" not in codes:
                raise SystemExit("Expected a move violation from both builds")
        if outputs[0] != outputs[1]:
            raise SystemExit("C seed and default compiler produced different C")
        (work / "leaf.c").write_bytes(outputs[0])
        for opt in ("-O0", "-O3"):
            sp.run([cc, "-std=c11", "-fwrapv", opt, "host.c", "leaf.c", "-o", "test"],
                   cwd=work, check=True)
            sp.run([work / "test"], cwd=work, check=True)
        print("C bootstrap matched the default build on 256 inputs at -O0 and -O3")


if __name__ == "__main__":
    main()
