#!/usr/bin/env python3
"""Gate 5 - the thread runtime under ThreadSanitizer: zero reports.

Why this gate exists instead of relying on review: the concurrency rules (R0-R8)
reject the shapes the checker can see, but they cannot see the *runtime*. A race
inside `extc_thr_join` (arena chain handoff), inside the channel (queue, eventfd
count, registry) or inside a thread-local table would be invisible to every other
gate: single-threaded tests never interleave, and a race only shows up under one
particular interleaving. TSan is the only executable criterion for "the runtime
does not have a data race", so it belongs in the battery.

Two criteria:

  1. Every runnable `tests/threads/run_*.extc` builds with `-fsanitize=thread` and
     runs with **no** ThreadSanitizer report, and exits the way its suite expects
     (0, except the trap fixture which must exit 1 with a `trap:` line).
  2. Injection self-test: a synthetic C program with an unsynchronized increment
     **must** be reported. If it is not, the toolchain stopped instrumenting (new
     GCC, missing libtsan, `-fsanitize=thread` silently dropped) and this gate
     would otherwise be green forever without looking at anything.

This is a nightly gate, not a commit gate: it needs an extra instrumented build
per fixture (about 1 s each) and TSan is sensitive to the toolchain version.

Usage:
    python3 tools/gate_tsan.py            # run the gate
    python3 tools/gate_tsan.py --list     # what it would run
"""
import argparse
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gatecommon as G

# Fixtures whose program is *supposed* to fail: the trap one exits 1 by design.
# Every other fixture must exit 0. Keeping the table here (instead of parsing
# output) is deliberate: an unexpected non-zero exit means the fixture now means
# something else, which is worth a red gate rather than a silently adjusted pass.
EXPECT = {
    "run_trap": 1,
    "run_trap_continues": 1,
    "run_trap_recursion": 1,
    "run_snap_released": 1,
}

CC_FLAGS = ["-std=c11", "-fwrapv", "-O1", "-g", "-fsanitize=thread", "-pthread"]


def fixtures():
    import glob
    out = []
    for f in sorted(glob.glob(os.path.join(G.ROOT, "tests", "threads", "run_*.extc"))):
        name = os.path.basename(f)[:-len(".extc")]
        out.append((name, f))
    return out


def tsan_hit(line):
    return ("WARNING: ThreadSanitizer" in line or "SUMMARY: ThreadSanitizer" in line
            or "ThreadSanitizer: data race" in line)


def canary(dst):
    """Compile and run a program that *does* race; return True if TSan reports it.

    Two threads increment one global with no synchronization and no atomics: the
    smallest shape that a working TSan must flag. It is hand-written C on purpose
    -- extC refuses to produce this program (R4), so the only way to test the
    detector is to write the race ourselves.
    """
    src = dst + ".c"
    with open(src, "w", encoding="utf-8") as fh:
        fh.write(
            "#include <pthread.h>\n"
            "static long shared = 0;\n"
            "static void *bump(void *p) {\n"
            "    (void)p;\n"
            "    for (int i = 0; i < 2000; i++) shared = shared + 1;\n"
            "    return 0;\n"
            "}\n"
            "int main(void) {\n"
            "    pthread_t a, b;\n"
            "    pthread_create(&a, 0, bump, 0);\n"
            "    pthread_create(&b, 0, bump, 0);\n"
            "    pthread_join(a, 0);\n"
            "    pthread_join(b, 0);\n"
            "    return shared == 4000 ? 0 : 1;\n"
            "}\n"
        )
    exe = dst
    rc, log = compile_exe(src, exe)
    if rc != 0:
        return None, "canary: cc 失败：" + (log.strip().splitlines() or ["?"])[-1]
    rc, out = G.run([exe], timeout=60, cwd=G.ROOT, env=tsan_env())
    if not any(tsan_hit(l) for l in out.splitlines()):
        return None, ("注入自测失败：合成竞争没有被 ThreadSanitizer 报出来"
                      "（工具链没有真的插桩，本闸门等于没看）")
    return True, ""


def tsan_env():
    env = dict(os.environ)
    env["TSAN_OPTIONS"] = "halt_on_error=1 exitcode=66"
    return env


def compile_exe(cfile, exe, timeout=180):
    cc = os.environ.get("CC", "cc")
    cmd = [cc] + CC_FLAGS + ["-o", exe, cfile]
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, timeout=timeout, cwd=G.ROOT)
    except subprocess.TimeoutExpired:
        return 124, "cc 超时"
    return p.returncode, p.stdout or ""


def check_one(name, path, outdir):
    out_c = os.path.join(outdir, name + ".c")
    ok, diag = G.gen_c(path, out_c, timeout=120)
    if not ok:
        return name, "extc: " + diag.strip().splitlines()[0][:200]
    exe = os.path.join(outdir, name)
    rc, log = compile_exe(out_c, exe)
    if rc != 0:
        return name, "cc: " + (log.strip().splitlines() or ["?"])[-1][:200]
    want = EXPECT.get(name, 0)
    try:
        p = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           text=True, timeout=120, cwd=G.ROOT, env=tsan_env())
    except subprocess.TimeoutExpired:
        return name, "run: 超时"
    out = (p.stdout or "") + (p.stderr or "")
    hits = [l for l in out.splitlines() if tsan_hit(l)]
    if hits:
        return name, "TSan 报告：\n" + "\n".join(hits[:6])
    if p.returncode == 66:
        return name, "TSan 以 66 退出但没有报告行（可能 halt_on_error 提前退）"
    if p.returncode != want:
        return name, f"退出码 {p.returncode}（期望 {want}）"
    if want != 0 and "trap:" not in (p.stderr or ""):
        return name, "退出码对了但 stderr 里没有 trap 行（判据失效）"
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--jobs", type=int, default=0)
    args = ap.parse_args()
    cases = fixtures()
    if not cases:
        print("[tsan] 没有 tests/threads/run_*.extc 语料")
        return 1
    if args.list:
        for name, f in cases:
            print(f"{name}\t{os.path.relpath(f, G.ROOT)}")
        return 0
    if not os.path.exists(G.EXTC):
        print(f"[tsan] 找不到编译器 {G.EXTC}（先 make）")
        return 1
    outdir = os.path.join(G.GATEDIR, "tsan")
    shutil.rmtree(outdir, ignore_errors=True)
    os.makedirs(outdir, exist_ok=True)

    # Injection self-test first: if the detector is broken, every "clean" result
    # below is meaningless, so fail before spending a build per fixture.
    ok, why = canary(os.path.join(outdir, "canary"))
    if not ok:
        print(f"[tsan] {why}")
        return 1
    print("[tsan] 注入自测：合成竞争被报出（工具链在真插桩）")

    jobs = args.jobs or min(8, os.cpu_count() or 1)
    fails = []
    if jobs <= 1:
        results = [check_one(n, f, outdir) for n, f in cases]
    else:
        from concurrent.futures import ProcessPoolExecutor
        with ProcessPoolExecutor(max_workers=jobs) as ex:
            futs = [ex.submit(check_one, n, f, outdir) for n, f in cases]
            results = [fu.result() for fu in futs]
    # Report in corpus order so two runs of the gate read the same.
    order = {n: i for i, (n, _) in enumerate(cases)}
    for name, why in sorted(results, key=lambda r: order.get(r[0], 99)):
        if why:
            fails.append((name, why))
            print(f"[tsan] FAIL {name}\n{why}")
        else:
            print(f"[tsan] ok   {name}")
    if fails:
        print(f"[tsan] {len(fails)} 项红（共 {len(cases)} 项）："
              + " ".join(n for n, _ in fails))
        return 1
    print(f"[tsan] ok：{len(cases)} 个线程用例在 ThreadSanitizer 下零报告")
    return 0


if __name__ == "__main__":
    sys.exit(main())
