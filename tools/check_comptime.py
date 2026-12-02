#!/usr/bin/env python3
"""值级 comptime 的接缝闸门：夹具与套件互相点名，命名与角色一致。

为什么需要它：comptime 的判据由 tests/comptime/run.sh 驱动，夹具是一堆独立文件。
新增一个夹具却忘了挂进套件、删了一个夹具却留下引用、把反例写成普通用例，套件都不会红，
只是少测一条。这个闸门把「每个夹具都被跑」和「每个名字都有文件」变成可检查的事实。

它只做结构检查，不编译、不运行（一次跑完在 0.1 秒内），所以能进 precommit。
用法：
    python3 tools/check_comptime.py          # 检查仓库
    python3 tools/check_comptime.py --gate   # 有失败即 exit 1（check.py 调用）
    python3 tools/check_comptime.py --selftest  # 用临时副本证明上面的失败模式真的会红
"""
from __future__ import annotations

import argparse
import re
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ROLE = {
    "pos": "正例",
    "neg": "反例",
    "run": "构建期失败用例",
    "fail": "构建期守卫用例（要构建失败，但不是类型拒绝，所以走专门的检查）",
    "tmpl": "模板（套件里替换占位符）",
}
NAME_RE = re.compile(r"\b((?:pos|neg|run|fail|tmpl)_[A-Za-z0-9_]+)\b")


def fixtures(fix: Path) -> list[str]:
    return sorted(p.stem for p in fix.glob("*.extc"))


def check(root: Path) -> list[str]:
    """-> 失败描述列表；空列表表示结构上一致。"""
    fix = root / "tests" / "comptime"
    run = fix / "run.sh"
    if not run.is_file():
        return [f"{run}: 套件脚本不存在"]
    text = run.read_text(encoding="utf-8", errors="replace")
    names = fixtures(fix)
    refs: dict[str, int] = {}
    for m in NAME_RE.finditer(text):
        refs.setdefault(m.group(1), text.count("\n", 0, m.start()) + 1)

    fails: list[str] = []
    for name in names:
        role = name.split("_", 1)[0]
        if role not in ROLE:
            fails.append(f"tests/comptime/{name}.extc: 名字没有角色前缀"
                         f"（{'/'.join(ROLE)} 之一）")
        if name not in refs:
            fails.append(f"tests/comptime/{name}.extc: 没有在 run.sh 里被点名，夹具孤儿")
    for name, line in sorted(refs.items()):
        if not (fix / f"{name}.extc").is_file():
            fails.append(f"tests/comptime/run.sh:{line}: 点名了 {name}，但没有这个夹具")
            continue
        if name.startswith("neg_") and not re.search(rf"(?m)^\s*reject\s+{name}\b", text):
            fails.append(f"tests/comptime/run.sh:{line}: {name} 是反例，"
                         f"必须经 reject 运行（否则只算被提到）")
        if name.startswith("run_") and not re.search(
                rf"(?m)^[^\n]*\bbuild_fail\s+{name}\b", text):
            fails.append(f"tests/comptime/run.sh:{line}: {name} 是构建期失败用例，"
                         f"必须经 build_fail 运行")
    if not re.search(r'\[\s*"\$fail"\s*=\s*0\s*\]', text):
        fails.append("tests/comptime/run.sh: 末尾没有用失败数决定退出码")
    if "export EXTC_COMPTIME_CACHE_DIR" not in text:
        fails.append("tests/comptime/run.sh: 没有把缓存目录指到临时目录"
                     "（会在仓根写下 .extc-cache/）")
    return fails


def selftest() -> int:
    """用临时副本证明失败模式会红；返回 0 表示闸门自身可靠。"""
    problems: list[str] = []
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        shutil.copytree(ROOT / "tests" / "comptime", root / "tests" / "comptime")
        base = check(root)
        if base:
            problems.append(f"原样副本应当通过，却报了 {base[0]}")
        (root / "tests" / "comptime" / "pos_orphan.extc").write_text("fn main() -> i32 {\n"
                                                                     "    return 0\n}\n",
                                                                     encoding="utf-8")
        if not any("pos_orphan" in f for f in check(root)):
            problems.append("加一个没人点名的夹具，闸门没有红")
        (root / "tests/comptime/pos_orphan.extc").unlink()

        src = root / "tests" / "comptime" / "run.sh"
        text = src.read_text(encoding="utf-8")
        # 把一个反例用例改成只在注释里提到
        text2 = text.replace("reject neg_args", "# reject neg_args")
        assert text2 != text
        src.write_text(text2, encoding="utf-8")
        if not any("neg_args" in f for f in check(root)):
            problems.append("反例不经 reject 运行，闸门没有红")
        src.write_text(text, encoding="utf-8")

        victim = root / "tests" / "comptime" / "pos_basic.extc"
        victim.unlink()
        if not any("pos_basic" in f for f in check(root)):
            problems.append("删掉被点名的夹具，闸门没有红")
    for p in problems:
        print(f"  FAIL {p}")
    if problems:
        return 1
    print("ok: selftest（孤儿夹具 / 反例漏跑 / 点名却缺文件 三种失败都会红）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--gate", action="store_true", help="有失败即 exit 1")
    ap.add_argument("--selftest", action="store_true", help="用临时副本验证闸门自身")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    fails = check(ROOT)
    for f in fails:
        print(f"  FAIL {f}")
    if not fails:
        n = len(fixtures(ROOT / "tests" / "comptime"))
        print(f"ok: {n} 个夹具都在套件里跑，名字与角色一致")
    return 1 if (fails and args.gate) else 0


if __name__ == "__main__":
    sys.exit(main())
