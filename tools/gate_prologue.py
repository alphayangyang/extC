#!/usr/bin/env python3
"""Gate 6 · 生成的 C 前导在非 GNU 方言下也完整：属性宏的两个分支都要有定义。

为什么要有这条判据：生成物的属性宏（`EXTC_INLINE` / `EXTC_UNUSED` / `EXTC_MALLOC` /
`EXTC_NOINLINE`）定义在 `#if defined(__GNUC__) || defined(__clang__)` 的两条分支里。若 `#else`
分支漏掉一个宏，GCC/clang 的每一次构建都是绿的 —— 只有非 GNU 的 C 编译器在协程、`par`、plate
段才会撞上 `';' expected (got "static")`，因为它读到的是 `EXTC_UNUSED static ...` 里一个没有
定义的宏。这类编译器不在本仓库的构建矩阵里，判据必须自己走到"非 GNU 方言"上去。

判据（每个夹具两条，全部真跑）：
  ① 生成物在常规方言下预处理后，不得残留任何 `EXTC_` 标识符（残留 = 用了没定义的宏）；
  ② 生成物在 `-U__GNUC__ -U__clang__` 方言下预处理后同样不得残留；
     这一条就是非 GNU 编译器看到的宏表，是这条闸门存在的理由。
  ③ 注入反证：删掉生成物 `#else` 分支里的 `#define EXTC_UNUSED`（保留 GNU 分支那条），
     判据②必须红；否则闸门只是恒绿。

夹具与它们各自的覆盖：
  · `tests/par/par_2d_pad.extc` —— `par` 运行期文本里的 EXTC_UNUSED / MALLOC / NOINLINE；
  · `tests/coro/coro_step.extc` —— 协程 `$step` 的 EXTC_UNUSED / INLINE；
  · 内嵌小程序 —— 只靠"死参数"触发 `EXTC_UNUSED` 的插入。这条路径上宏在切块时已被回收，
    定义由 `ensureUnusedMacro` 重新插入，覆盖的是另一条分支。

用法：
    python3 tools/gate_prologue.py
"""
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gatecommon as G

FIXTURES = [
    ("par", "tests/par/par_2d_pad.extc"),
    ("coro", "tests/coro/coro_step.extc"),
]

# 只触发"死参数补定义"路径的小程序：函数里 b 没被用，插入器给形参加 EXTC_UNUSED，
# 而切块时没有任何运行期文本提到这个宏 ⇒ 定义要被重新插回（两条分支都要）。
PROBE = """fn helper(a: i64, b: i64) -> i64 { return a }

fn main() -> i32 {
    println(helper(1, 2))
    return 0
}
"""

PORTABLE = ["-U__GNUC__", "-U__clang__"]
# gcc 与 clang 都能通过 -U 关掉内建的 __GNUC__/__clang__；CI 的 clang 作业里用 clang 预处理器。
CPP = shutil.which("gcc") or shutil.which("clang")
RESIDUAL = re.compile(r"\bEXTC_[A-Z0-9_]+\b")
STRINGS = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'')


def preprocess(cfile, dialect):
    """预处理一个生成物；返回 (rc, 预处理后的文本)。

    `-U__GNUC__ -U__clang__` 把两个"我是 GNU"的预定义宏去掉，于是 `#else` 分支被选中 ——
    这正是非 GNU 编译器看到的宏表。头文件在这两种方言下都要能过，不然问题被它遮住。
    """
    rc, out = G.run([CPP, "-E", "-P"] + dialect + [cfile], timeout=60)
    return rc, out


def residual_macros(text):
    """预处理输出里还没被展开的 `EXTC_` 标识符（字符串字面量里的不算）。"""
    return sorted(set(RESIDUAL.findall(STRINGS.sub('""', text))))


def check_generated(name, cfile):
    """两条判据；返回失败描述列表。"""
    fails = []
    for dialect, label in (([], "GNU 方言"), (PORTABLE, "非 GNU 方言")):
        rc, out = preprocess(cfile, dialect)
        if rc != 0:
            first = out.strip().splitlines()[:2]
            fails.append(f"{name}: {label}预处理失败: {' / '.join(first)}")
            continue
        if not out.strip():
            fails.append(f"{name}: {label}预处理没有输出（文件后缀或 -x 语言推断出了问题）")
            continue
        left = residual_macros(out)
        if left:
            fails.append(f"{name}: {label}下这些宏没有定义: {', '.join(left)}")
    return fails


def inject_unused_row(cfile):
    """删掉 `#else` 分支的 `#define EXTC_UNUSED`，返回 (改动后的路径, 错误或 None)。

    改动只在内存里做：把生成物读成行、删掉那条空定义的 `#define` 行、写进同一目录的 `_bad.c`。
    """
    with open(cfile, encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    victim = None
    for i, ln in enumerate(lines):
        if ln.rstrip("\n") == "#define EXTC_UNUSED":
            victim = i
            break
    if victim is None:
        return None, "生成物里找不到 `#else` 分支的 #define EXTC_UNUSED（夹具不再覆盖这一行）"
    # 后缀必须是 .c：gcc 按后缀选语言，".bad" 会被当链接输入、预处理输出为空而 rc=0。
    bad = os.path.join(os.path.dirname(cfile), "injected_" + os.path.basename(cfile))
    with open(bad, "w", encoding="utf-8") as f:
        f.writelines(lines[:victim] + lines[victim + 1:])
    return bad, None


def main():
    if not CPP:
        print("[prologue] FAIL 找不到 C 预处理器（gcc / clang）")
        return 1
    G.ensure_gatedir()
    outdir = os.path.join(G.GATEDIR, "prologue")
    os.makedirs(outdir, exist_ok=True)

    fails = []
    cases = []
    for name, rel in FIXTURES:
        cfile = os.path.join(outdir, name + ".c")
        ok, diag = G.gen_c(os.path.join(G.ROOT, rel), cfile, timeout=90)
        if not ok:
            fails.append(f"{rel}: extc 出了错（夹具本身不成立）: {diag.strip().splitlines()[:1]}")
            continue
        cases.append((name, cfile))

    probe_src = os.path.join(outdir, "unused_param.extc")
    probe_c = os.path.join(outdir, "unused_param.c")
    with open(probe_src, "w", encoding="utf-8") as f:
        f.write(PROBE)
    ok, diag = G.gen_c(probe_src, probe_c, timeout=90)
    if not ok:
        fails.append(f"内嵌夹具: extc 出了错: {diag.strip().splitlines()[:1]}")
    else:
        cases.append(("unused_param", probe_c))

    for name, cfile in cases:
        fails += check_generated(name, cfile)

    # 注入反证：有牙的闸门必须能在"漏了 #else 分支"的文本上变红。
    if cases:
        bad, err = inject_unused_row(cases[0][1])
        if err:
            fails.append(f"注入反证: {err}")
        else:
            if not check_generated("injected", bad):
                fails.append("注入反证: 删掉 #else 分支的 EXTC_UNUSED 定义后判据仍然绿（闸门看不见这件事）")

    for f in fails:
        print(f"[prologue] FAIL {f}")
    if fails:
        print(f"[prologue] 失败 {len(fails)} 项")
        return 1
    print(f"[prologue] ok：{len(cases)} 个夹具 × 2 种方言，残留 EXTC_ 宏 0；注入反证红")
    return 0


if __name__ == "__main__":
    sys.exit(main())