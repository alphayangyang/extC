#!/usr/bin/env python3
"""每个 `EXTC_*` 开关：写进 `--help`，或者在 `UNDOCUMENTED` 里挂着（棘轮：只能降，不能升）。

"这些开关从不改变输出"这句话是**假的**：`EXTC_NO_LEVELPASS` 会动竞技场放置、`EXTC_SELFCHECK`
能把构建弄红 —— 文档与代码打架比没有文档更坏。这条闸门把"诚实的文档"变成可检验的：
新加一个开关却忘了写进 `--help`，就红；而**改产物/改接受**的开关必须在 `--help` 里点名。
`UNDOCUMENTED` 里挂着的是还没补进 `--help` 的那些，补一个就划掉一个（棘轮）。
"""
import re, subprocess, sys, pathlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import cscan   # src_files: one recursive discovery, refuses to return nothing

ROOT = pathlib.Path(__file__).resolve().parent.parent

# 读得到、但还没写进 `--help` 的开关。**只能减，不能增**：加新开关时请直接写进 `--help`。
UNDOCUMENTED = {
    "EXTC_DBG_ARENA_VERBOSE",
    "EXTC_DBG_AT",
    "EXTC_DBG_CORO",
    "EXTC_DBG_DEFER",
    "EXTC_DBG_DFA",
    "EXTC_DBG_FACT",
    "EXTC_DBG_FS",
    "EXTC_DBG_FX",
    "EXTC_DBG_FX_VERBOSE",
    "EXTC_DBG_LVL",     # place-level witness: prints differences only, never changes emitted C
    "EXTC_DBG_LOCAL",
    "EXTC_DBG_LV",
    "EXTC_DBG_MINAT",
    "EXTC_DBG_MOD",
    "EXTC_DBG_PAR",
    # W0 仪表（2026-10-05）：删除 pass 每次删除打一行 `[dce] func|prim|scoped <名字>`；
    # 用途是**当预言机** —— 按需发射做对之后这个数会掉到 0（见 文档项目 archive/topics/CODEGEN.md 第一部分）。
    "EXTC_DBG_DCE",
    "EXTC_DBG_REFARGS",
    "EXTC_DBG_RET3",
    "EXTC_DBG_RHO",
    "EXTC_DBG_S3",
    "EXTC_DBG_SITE2",
    "EXTC_DBG_STORES",
    "EXTC_DBG_TIME",
    "EXTC_DBG_ZONE",
    "EXTC_DUMP_LVL",
    "EXTC_DUMP_OW",
    "EXTC_DUMP_POOL",
    "EXTC_EXPLAIN_MEMORY",
    "EXTC_EXPLAIN_ROOT",
    "EXTC_SELFCHECK_VERBOSE",
    "EXTC_STD",
}
# 改产物 / 改接受的开关**必须**在 `--help` 里点名（它们违反了"只诊断"的默认）。
OUTPUT_AFFECTING = ["EXTC_NO_LEVELPASS", "EXTC_SELFCHECK"]

# 生成的 C 里给**程序**用的宏，不是编译器开关。发射器要在 C 体正文里查找它们，于是扫描器
# 看见的是字符串字面量；它们不改变编译器行为，也不该出现在 `--help` 里。
GENERATED_C_MACROS = {"EXTC_C_TRAP"}


def switches_in_code() -> set:
    found = set()
    for path in [pathlib.Path(p) for p in cscan.src_files(ROOT, (".c",))]:
        found |= set(re.findall(r'"(EXTC_[A-Z0-9_]+)"', cscan.read(path)))
    return found


def help_text() -> str:
    r = subprocess.run([str(ROOT / "build" / "extc"), "--help"], capture_output=True, text=True)
    return r.stdout + r.stderr


def usage_shape_ok(text: str) -> str:
    """帮助文本的**结构**是否完好（不只是"名字出现过"）。

    起因：往 `usage()` 那张大表里加条目时，条目被挤进 `usage: %s ...` 那一行内部 —— 名字照样
    出现在输出里（旧判据因此放行），而整篇说明被打乱、`[options] <file.extc>` 被吃掉 ✗。
    所以这里补一条独立的结构判据：usage 行必须完整，`-h, --help` 必须在。
    """
    lines = text.split("\n")
    u = next((l for l in lines if l.startswith("usage:")), "")
    if "[options] <file.extc>" not in u:
        return "`--help` 的 usage 行被打乱（缺 `[options] <file.extc>`）：%r" % u[:80]
    if not any(" -h, --help" in l for l in lines):
        return "`--help` 里找不到 `-h, --help` 那一行"
    return ""


def main() -> int:
    code = switches_in_code() - GENERATED_C_MACROS
    doc = help_text()
    bad = 0
    undocumented = sorted(s for s in code if s not in doc)
    new = [s for s in undocumented if s not in UNDOCUMENTED]
    if new:
        print("  新开关没写进 `--help`（也不在 UNDOCUMENTED 里）：")
        for s in new:
            print(f"    {s}")
        bad = 1
    gone = sorted(s for s in UNDOCUMENTED if s not in code)
    for s in gone:
        print(f"  UNDOCUMENTED 里的 `{s}` 代码里已经没有了")
        bad = 1
    for s in OUTPUT_AFFECTING:
        if s not in doc:
            print(f"  改产物/改接受的开关 `{s}` 没在 `--help` 里点名")
            bad = 1
    if bad:
        print("  ✗ 见上")
        return 1
    shape = usage_shape_ok(doc)
    if shape:
        print("  " + shape)
        bad += 1
    print(f"  {len(code)} 个 EXTC_ 开关：{len(code) - len(undocumented)} 个写进 --help，"
          f"{len(undocumented)} 个挂在 UNDOCUMENTED（棘轮，只能降）；改产物/改接受的两个都点了名")
    return 0


if __name__ == "__main__":
    sys.exit(main())
