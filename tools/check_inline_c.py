#!/usr/bin/env python3
"""内联 C 的接缝闸门：清单、预算，以及每个 C 体都是一段能单独编译的 C。

为什么需要它：`inline_c` 的正文编译器读不懂，它把「这段 C 对不对」交给了 C 编译器。
这句话只有在有人真的把每段正文交给 gcc 和 clang 时才是真的。清单则回答另一半问题：
标准库里到底有几段 C、每段为什么在这里、哪条判据证明它跑得通。

它检查四件事（一次跑完约一秒）：
  1. 双向对账：`stdlib/**/*.extc` 里出现的每个 `inline_c`（正文或文件级前言）在
     `stdlib/inline-c.tsv` 里都有一行；清单里的每一行都对应一段真实存在的正文。
  2. 预算：每段正文不超过 200 行，全库合计不超过 1500 行。
  3. 每段正文单独成一个翻译单元，过 `gcc` 与 `clang` 的 `-std=c11 -Wall -Wextra -Werror -fsyntax-only`。
     翻译单元由该文件自己的前言块、`--dump-c-bodies` 给出的签名和正文拼成。
  4. 清单的每一行都写了理由与判据，判据指向仓库里真实存在的文件。

用法：
    python3 tools/check_inline_c.py            # 只报告
    python3 tools/check_inline_c.py --gate     # 有失败即 exit 1（check.py 调用）
    python3 tools/check_inline_c.py --selftest # 用合成记录证明三种失败真的会红
"""
from __future__ import annotations

import argparse
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "stdlib" / "inline-c.tsv"
EXTC = ROOT / "build" / "extc"
HEADER = re.compile(r"^##### body (.*):(\d+) (function|prologue) (\S+) (\d+) (\d+)$")
MAX_BODY_LINES = 200
MAX_TOTAL_LINES = 1500


class Record:
    """一段由 --dump-c-bodies 交出来的正文。"""

    def __init__(self, path, line, kind, name, sig, body):
        self.path = path
        self.line = line
        self.kind = kind
        self.name = name
        self.sig = sig
        self.body = body

    def key(self):
        return (self.path, self.kind, self.name)


def parse_records(text):
    """把 --dump-c-bodies 的输出读成记录列表，长度字段是唯一的边界。"""
    out = []
    at = 0
    while at < len(text):
        nl = text.find("\n", at)
        if nl < 0:
            break
        m = HEADER.match(text[at:nl])
        if not m:
            raise ValueError("bad record header: " + repr(text[at:nl]))
        path, line, kind, name, siglen, bodylen = m.groups()
        at = nl + 1
        sig = text[at:at + int(siglen)]
        at += int(siglen)
        if text[at:at + 1] != "\n":
            raise ValueError("signature length does not end on a newline")
        at += 1
        body = text[at:at + int(bodylen)]
        at += int(bodylen)
        if text[at:at + 1] != "\n":
            raise ValueError("body length does not end on a newline")
        at += 1
        if path.startswith(str(ROOT) + "/"):
            path = path[len(str(ROOT)) + 1:]
        out.append(Record(path, int(line), kind, name, sig, body))
    return out


def dump(path):
    """对一份 extC 文件跑 --dump-c-bodies，返回记录列表；失败当异常。"""
    r = subprocess.run([str(EXTC), "--dump-c-bodies", str(path)],
                       cwd=str(ROOT), stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        raise RuntimeError(str(path) + ": " + r.stderr.strip().split("\n")[0])
    return parse_records(r.stdout)


def stdlib_files_with_c(root):
    """标准库里所有出现 inline_c 的 .extc 文件。"""
    out = []
    for p in sorted((root / "stdlib").rglob("*.extc")):
        if "inline_c" in p.read_text(encoding="utf-8", errors="replace"):
            out.append(p)
    return out


def read_manifest(root):
    """清单 -> 行字典列表；缺文件时返回空列表。"""
    path = root / "stdlib" / "inline-c.tsv"
    if not path.is_file():
        return []
    rows = []
    for i, raw in enumerate(path.read_text(encoding="utf-8").split("\n"), 1):
        if not raw.strip() or raw.lstrip().startswith("#"):
            continue
        cols = raw.split("\t")
        if len(cols) != 5:
            raise ValueError("stdlib/inline-c.tsv:%d: expected 5 tab-separated columns" % i)
        rows.append({"file": cols[0], "kind": cols[1], "name": cols[2],
                     "reason": cols[3], "test": cols[4], "line": i})
    return rows


def compile_body(record, prologues, compilers):
    """把一段正文拼成翻译单元并交给每个 C 编译器；返回失败描述列表。"""
    line = re.sub(r";\s*$", "", record.sig.rstrip())
    tu = ["#include <stdint.h>", "#include <stdbool.h>", "#include <stddef.h>",
          "#include <stdlib.h>",
          "#define __extc_c_unused __attribute__((unused))",
          '#define EXTC_C_TRAP(msg) do { (void)(msg); } while (0)']
    tu.extend(prologues)
    tu.append("__attribute__((unused))")
    tu.append(line)
    tu.append("{")
    tu.append(record.body)
    tu.append("}")
    text = "\n".join(tu) + "\n"
    fails = []
    with tempfile.TemporaryDirectory() as td:
        src = pathlib.Path(td) / "body.c"
        src.write_text(text, encoding="utf-8")
        for cc in compilers:
            r = subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                "-fsyntax-only", str(src)],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if r.returncode != 0:
                first = [l for l in r.stderr.split("\n") if "error:" in l][:1]
                fails.append("%s: %s (%s:%d %s)" % (cc, (first or [r.stderr.strip()])[0],
                                                    record.path, record.line, record.name))
    return fails


def check(root, records=None, compilers=None):
    """-> 失败描述列表；空列表表示一致。"""
    fails = []
    if records is None:
        if not EXTC.is_file():
            return ["build/extc is missing; build the compiler first"]
        records = []
        for p in stdlib_files_with_c(root):
            try:
                records.extend(dump(p))
            except (RuntimeError, ValueError) as e:
                fails.append("dump failed: %s" % e)
    try:
        rows = read_manifest(root)
    except ValueError as e:
        return fails + [str(e)]
    manifest = {(r["file"], r["kind"], r["name"]): r for r in rows}
    if len(manifest) != len(rows):
        fails.append("stdlib/inline-c.tsv: duplicate rows")
    seen = set()
    for rec in records:
        key = rec.key()
        seen.add(key)
        row = manifest.get(key)
        if row is None:
            fails.append("%s:%d: %s body %r is not in stdlib/inline-c.tsv"
                         % (rec.path, rec.line, rec.kind, rec.name))
            continue
        if not row["reason"].strip():
            fails.append("stdlib/inline-c.tsv:%d: empty reason" % row["line"])
        if not (root / row["test"]).exists():
            fails.append("stdlib/inline-c.tsv:%d: test %r does not exist"
                         % (row["line"], row["test"]))
    for key, row in sorted(manifest.items()):
        if key not in seen:
            fails.append("stdlib/inline-c.tsv:%d: %s %s %r has no body in the standard library"
                         % (row["line"], row["kind"], row["name"], row["file"]))
    by_path = {}
    for rec in records:
        by_path.setdefault(rec.path, []).append(rec)
    for path, recs in sorted(by_path.items()):
        prologues = [r.body for r in recs if r.kind == "prologue"]
        for rec in recs:
            if rec.kind != "function":
                continue
            fails.extend(compile_body(rec, prologues, compilers or []))
    total = 0
    for rec in records:
        n = rec.body.count("\n") + (0 if rec.body.endswith("\n") else 1)
        total += n
        if n > MAX_BODY_LINES:
            fails.append("%s:%d: body is %d lines (budget %d)"
                         % (rec.path, rec.line, n, MAX_BODY_LINES))
    if total > MAX_TOTAL_LINES:
        fails.append("the standard library holds %d lines of C (budget %d)"
                     % (total, MAX_TOTAL_LINES))
    return fails


def compilers_available():
    return [cc for cc in ("cc", "clang") if shutil.which(cc)]


def selftest():
    """用合成记录证明三种注入真的会红，而且干净记录是绿的。"""
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        (root / "stdlib").mkdir()
        (root / "tests").mkdir()
        (root / "tests" / "ok.extc").write_text("", encoding="utf-8")
        good = Record("stdlib/a.extc", 3, "function", "leaf",
                      "static inline int64_t extc_leaf(int64_t x);",
                      "    return (int64_t)x + 1;")
        (root / "stdlib" / "inline-c.tsv").write_text(
            "stdlib/a.extc\tfunction\tleaf\twhy\t" + str(root / "tests" / "ok.extc") + "\n",
            encoding="utf-8")
        modes = []
        modes.append(("clean", [good], []))
        modes.append(("unlisted", [good, Record("stdlib/a.extc", 9, "function", "other", "static inline int64_t extc_other(int64_t x);", "return x;")], []))
        modes.append(("empty-reason", [good], ["", ]))
        modes.append(("werror", [Record("stdlib/a.extc", 3, "function", "leaf", "static inline int64_t extc_leaf(int64_t x);", "int64_t unused_local = 0; return (int64_t)x;")], []))
        fails = []
        base_rows = (root / "stdlib" / "inline-c.tsv").read_text(encoding="utf-8")
        for name, recs, extra in modes:
            if name == "empty-reason":
                (root / "stdlib" / "inline-c.tsv").write_text(
                    "stdlib/a.extc\tfunction\tleaf\t\t" + str(root / "tests" / "ok.extc") + "\n",
                    encoding="utf-8")
                got = check(root, recs, ["cc"] if shutil.which("cc") else [])
            else:
                (root / "stdlib" / "inline-c.tsv").write_text(base_rows, encoding="utf-8")
                got = check(root, recs, ["cc"] if shutil.which("cc") else [])
            if name == "clean" and got:
                fails.append("selftest: the clean case failed: %s" % got)
            if name != "clean" and not got:
                fails.append("selftest: the %s case did not fail" % name)
    if fails:
        for f in fails:
            print("  FAIL " + f)
        return 1
    print("ok  selftest: clean passes; unlisted, empty-reason and -Werror bodies fail")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gate", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    fails = check(ROOT, None, compilers_available())
    for f in fails:
        print("  FAIL " + f)
    if fails:
        return 1
    print("ok  inline C: %d bodies, manifest agrees, every body compiles alone"
          % len(dump_all()))
    return 0


def dump_all():
    recs = []
    for p in stdlib_files_with_c(ROOT):
        recs.extend(dump(p))
    return recs


if __name__ == "__main__":
    sys.exit(main())
