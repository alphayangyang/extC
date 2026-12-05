#!/usr/bin/env python3
"""Probe which runtime constants are real knobs and which are compile-time contracts.

For each candidate -D flag we compile the SAME generated C (the promote shape) and record
whether the build is accepted.  A refused value means the constant is not a tunable: the
runtime enforces an invariant at compile time instead of accepting a slower configuration.

Usage: python3 paper/v2/experiments/contracts/probe.py   (writes paper/v2/data/contracts.tsv)
"""
import os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(HERE))))
EXTC = os.environ.get("EXTC", os.path.join(ROOT, "build", "extc"))
SRC = os.path.join(ROOT, "bench", "gc", "v2", "src", "promote.extc")
OUT = os.path.join(ROOT, "paper", "v2", "data", "contracts.tsv")

PROBES = [
    ("artifact default", []),
    ("EXTC_RC_SLAB_BITS", ["-DEXTC_RC_SLAB_BITS=17"]),
    ("EXTC_RC_SLAB_BITS", ["-DEXTC_RC_SLAB_BITS=19"]),
    ("EXTC_RC_SLAB_BITS", ["-DEXTC_RC_SLAB_BITS=20"]),
    ("EXTC_RC_SCAN_CHUNK", ["-DEXTC_RC_SCAN_CHUNK=1024"]),
    ("EXTC_RC_SCAN_CHUNK", ["-DEXTC_RC_SCAN_CHUNK=1048576"]),
    ("EXTC_RC_SEG_DEADLINE_US", ["-DEXTC_RC_SEG_DEADLINE_US=0"]),
    ("EXTC_RC_SEG_CHECK_WORDS", ["-DEXTC_RC_SEG_CHECK_WORDS=64"]),
    ("EXTC_RC_SWEEP_FINISH_MAX", ["-DEXTC_RC_SWEEP_FINISH_MAX=0"]),
    ("EXTC_RC_FREE_DEADLINE_US", ["-DEXTC_RC_FREE_DEADLINE_US=10000"]),
    ("EXTC_RC_SLOWSTEP", ["-DEXTC_RC_SLOWSTEP=0"]),
]

def main():
    tmp = tempfile.mkdtemp(prefix="extc-contract-")
    c = os.path.join(tmp, "promote.c")
    subprocess.run([EXTC, "-w", "--no-line-map", "-I", os.path.join(ROOT, "stdlib"), SRC, "-o", c],
                   check=True, capture_output=True)
    rows = ["constant\tflags\tstatus\tmessage"]
    for name, flags in PROBES:
        exe = os.path.join(tmp, "p.bin")
        p = subprocess.run(["cc", "-O2", "-D_POSIX_C_SOURCE=200809L"] + flags + [c, "-o", exe, "-lm"],
                           capture_output=True, text=True)
        msg = ""
        if p.returncode != 0:
            for line in (p.stderr or "").splitlines():
                if "error" in line:
                    msg = line.split("error:", 1)[-1].strip()
                    break
            else:
                msg = (p.stderr or "").splitlines()[0] if p.stderr else "failed"
        status = "accepted" if p.returncode == 0 else "refused at compile time"
        rows.append("%s\t%s\t%s\t%s" % (name, " ".join(flags) or "-", status, msg.replace("\t", " ")))
        print("%-26s %-34s %s" % (name, " ".join(flags) or "-", status))
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w") as f:
        f.write("\n".join(rows) + "\n")
    print("wrote", OUT)

if __name__ == "__main__":
    main()