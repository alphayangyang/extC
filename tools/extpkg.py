#!/usr/bin/env python3
"""extC package commands for exact-version, direct dependencies.

See docs/packages.md for project layout, locking and offline builds.
Only fetch and the first unlocked build/check/run may download packages.
"""
import argparse
from contextlib import redirect_stdout
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile

from extc_project import (ProjectError, dependencies, entry_file, load_toml,
                          package_name, parse_toml, table)
from extpkg_store import (check_lock, check_tree, fetch, install, lock_text,
                          materialize, read_lock, tree)

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_EXTC = ROOT / "build" / "extc"


def project_flags(proj, deps):
    """The compiler owns module discovery and .link processing."""
    args = []
    for dep in deps.values():
        base = dep.directory(proj)
        args.extend(["-I", str(base)])
        meta = base / "extpkg.toml"
        if not meta.is_file():
            continue
        sources = table(load_toml(meta), "sources").get("c", [])
        if not isinstance(sources, list) or not all(isinstance(x, str) for x in sources):
            raise ProjectError(f"{meta} 的 sources.c 应为路径数组")
        for source in sources:
            if not (base / source).is_file():
                raise ProjectError(f"{meta} 找不到 C 源文件 {source}")
            args.extend(["--ccflag", str(base / source)])
    return args


def cmd_build(proj, manifest, deps, extc, options, program_args):
    entry = entry_file(proj, manifest)
    if (proj / "extc.lock").is_file() or options.locked:
        lock = read_lock(proj)
    elif deps:
        with redirect_stdout(sys.stderr):
            lock = fetch(proj, deps, offline=options.offline)
    else:
        lock = {}
    materialize(proj, deps, lock)
    flags = project_flags(proj, deps)
    if options.command == "check":
        return subprocess.run([extc, "--check-only", *flags, entry], cwd=proj).returncode

    build = table(manifest, "build")
    name = table(manifest, "project").get("name", "app")
    target = build.get("out", f"build/{name}")
    if not isinstance(target, str) or not target or "\0" in target:
        raise ProjectError("[build] out 应为非空文件名")
    out = proj / target
    if out.is_dir() or out.resolve() in (entry.resolve(), proj / "packages.toml", proj / "extc.lock"):
        raise ProjectError(f"不能把程序写到 {out}，请检查 [build] out")
    out.parent.mkdir(parents=True, exist_ok=True)
    # Leave the last successful product intact if compilation or linking fails.
    with tempfile.TemporaryDirectory(dir=out.parent, prefix=".extpkg-build-") as tmp:
        staged = Path(tmp) / "bin" / out.name
        staged.parent.mkdir()
        argv = [extc, "-w", "--build", "-o", staged, *flags, entry]
        env = dict(os.environ, EXTC_RUN_DIR=str(Path(tmp) / "obj"))
        rc = subprocess.run(argv, cwd=proj, env=env).returncode
        if rc:
            return rc
        staged.replace(out)
    print(f"  build  {out}", file=sys.stderr if options.command == "run" else sys.stdout)
    if options.command == "run":
        return subprocess.run([out, *program_args], cwd=proj).returncode
    return 0


def expected_marker(test: Path) -> str | None:
    for line in test.read_text(encoding="utf-8").splitlines()[:8]:
        m = re.match(r"\s*//\s*expect:\s*(.+?)\s*$", line)
        if m:
            return m.group(1)
    return None


def run_claim(extc: Path, pkg: Path, sources: list[str], claim: dict, workdir: Path) -> tuple[bool, str]:
    test = pkg / "tests" / f"{claim['test']}.extc"
    if not test.is_file():
        return False, f"判据文件不存在：{test}"
    argv = [str(extc), "-w", "-I", str(pkg)]
    for src in sources:
        argv += ["--ccflag", str(pkg / src)]
    argv += ["--run", str(test)]
    proc = subprocess.run(argv, cwd=workdir, capture_output=True, text=True, timeout=300)
    out = (proc.stdout + proc.stderr).strip()
    want = expected_marker(test)
    if proc.returncode != 0:
        tail = next((l for l in reversed(out.splitlines()) if l.strip()), "")
        if proc.returncode == 255:
            tail = f"被信号杀死（例如隔离页上的硬缺页）{('：' + tail) if tail else ''}"
        else:
            tail = f"rc={proc.returncode}{('：' + tail) if tail else ''}"
        return False, tail
    if want and want not in out:
        return False, f"缺标记「{want}」：{out.splitlines()[-1][:70] if out else ''}"
    return True, want or "rc=0"


def check_libs(pkg: Path) -> list[str]:
    """包目录里每个 `.link` 声明的库，在本机找不找得到（找不到不是失败，但要说出来）。
    按目录扫而不是按包名拼：包名与模块名不必相同（`honest` 包里的模块可以叫 `demo`）。"""
    links = sorted(pkg.glob("*.link"))
    if not links:
        return ["没有 .link（链接需求未声明）"]
    notes = []
    probe = subprocess.run(["ldconfig", "-p"], capture_output=True, text=True)
    for link in links:
        for line in link.read_text(encoding="utf-8").splitlines():
            line = line.split("#", 1)[0].strip()
            if not line.startswith("lib "):
                continue
            lib = line[4:].strip()
            found = lib.lstrip(":") in probe.stdout
            notes.append(f"{link.name}: {lib}：{'本机有' if found else '**本机找不到**'}")
    return notes


def cmd_verify(pkg: Path, extc: Path) -> int:
    man = load_toml(pkg / "extpkg.toml")
    meta = man.get("package", {})
    name = meta.get("name", pkg.name)
    version = meta.get("version", "?")
    sources = man.get("sources", {}).get("c", [])
    claims = man.get("claim", [])

    print(f"包 {name} {version} · 契约验证（{len(claims)} 条声明）")
    for note in check_libs(pkg):
        print(f"  链接  {note}")
    print()

    passed = falsified = unverifiable = napp = 0
    bad = False
    work = Path(tempfile.mkdtemp(prefix="extpkg-"))
    try:
        for claim in claims:
            cid = claim.get("id", "?")
            state = claim.get("state", "unverifiable")
            if state != "verifiable":
                count = "不可验证" if state == "unverifiable" else "不适用"
                if state == "unverifiable":
                    unverifiable += 1
                else:
                    napp += 1
                print(f"  {count}  {cid:<26} {claim.get('statement', '')}")
                if claim.get("reason"):
                    print(f"            ↳ {claim['reason']}")
                continue
            if not claim.get("test"):
                print(f"  被证伪    {cid:<26} 声明为可验证，却没有判据")
                bad = True
                falsified += 1
                continue
            ok, detail = run_claim(extc, pkg, sources, claim, work)
            if ok:
                passed += 1
                print(f"  通过    {cid:<26} {detail}")
            else:
                falsified += 1
                bad = True
                print(f"  被证伪    {cid:<26} {detail}")
                print(f"            ↳ 声明：{claim.get('statement', '')}")
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print()
    print(f"{len(claims)} 条声明：通过 {passed} · 被证伪 {falsified} · 不可验证 {unverifiable} · 不适用 {napp}")
    if unverifiable or napp:
        print("（「不可验证」不是失败：它表示这条声明**没有可观察的失效形态**，或判据还没写；")
        print("  台账的意义就是把这三态摆在一起，而不是把'没验'说成'验过'。）")
    return 1 if bad else 0


def _pkgconf(args: list[str]) -> tuple[int, str]:
    r = subprocess.run(["pkg-config"] + args, capture_output=True, text=True)
    return r.returncode, r.stdout.strip()


def system_manifest(path, name, version):
    """Edit one dependency, preserving comments, other tables and user-defined keys."""
    original = (path.read_bytes().decode() if path.is_file()
                else "[project]\nname = " + json.dumps(path.parent.name, ensure_ascii=False) + "\n")
    manifest = parse_toml(original, path)
    deps = dependencies(manifest)
    if name in deps and deps[name].kind != "system":
        raise ProjectError(f"{name} 已经来自另一个来源")
    expected = manifest.setdefault("dependencies", {})
    if name in deps and deps[name].version == version:
        return original, deps
    newline = "\r\n" if "\r\n" in original else "\n"
    definition = dict(version=version, system=True)
    line = json.dumps(name) + " = { version = " + json.dumps(version) + ", system = true }"
    section = re.search(r"(?m)^[ \t]*\[\s*dependencies\s*\][ \t]*(?:#[^\r\n]*)?\r?$", original)
    if name in deps:
        # Only a simple inline system record can be replaced without loss.
        if not section or set(expected[name]) - {"system", "version"}:
            raise ProjectError(f"请在 {path} 手动调整 {name} 的版本")
        row = re.search(r'(?m)^[ \t]*(?:"' + re.escape(name) + r'"|' + re.escape(name)
                        + r')[ \t]*=[ \t]*\{[^\r\n]*?\}', original[section.end():])
        if not row:
            raise ProjectError(f"请在 {path} 手动调整 {name} 的版本")
        updated = original[:section.end() + row.start()] + line + original[section.end() + row.end():]
    elif section:
        pos = section.end()
        if original[pos:pos+1] == "\n":
            pos += 1
        updated = original[:pos] + ("" if original[:pos].endswith("\n") else newline)
        updated += line + newline + original[pos:]
    else:
        updated = original + newline + "[dependencies]" + newline + line + newline
    expected[name] = definition
    if parse_toml(updated, path) != manifest:
        raise ProjectError(f"无法只修改 {path} 中的 {name}，保留原文件")
    return updated, deps


def cmd_add(proj, name, header, only, bind_all, effects):
    package_name(name)
    rc, version = _pkgconf(["--modversion", name])
    if rc:
        raise ProjectError(f"pkg-config 不认识 {name}，请检查开发包")
    if not bind_all and not only:
        raise ProjectError("请用 --all 或 --only 选择绑定函数")
    rc, flags = _pkgconf(["--cflags", name])
    if rc:
        raise ProjectError(f"无法读取 {name} 的编译参数")
    includes = [s[2:] for s in shlex.split(flags) if s.startswith("-I")]
    headers = [Path(header)] if header else [
        Path(d) / base for d in includes + ["/usr/include", "/usr/local/include"]
        for base in (f"{name}.h", f"lib{name}.h", f"{name}/{name}.h")]
    found = next((h.resolve() for h in headers if h.is_file()), None)
    if not found:
        raise ProjectError(f"找不到 {name} 的头文件，请用 --header 指定一个")
    path = proj / "packages.toml"
    manifest, previous = system_manifest(path, name, version)
    lock_path = proj / "extc.lock"
    lock = read_lock(proj) if lock_path.is_file() else None
    if lock is not None:
        check_lock(proj, previous, lock)
    dest = proj / "vendor" / name
    if dest.exists():
        if name not in previous or not (dest / "extpkg.toml").is_file():
            raise ProjectError(f"{dest} 已存在，保留原文件")
        if lock is not None:
            check_tree(dest, previous[name], lock[name])
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=proj) as tmp:
        temp = Path(tmp)
        package = temp / "binding"
        if dest.exists():
            shutil.copytree(dest, package)
        else:
            package.mkdir()
        argv = [sys.executable, str(Path(__file__).with_name("cbindgen.py")),
                "--include", str(found), "-I", str(found.parent), "-o", str(package / f"{name}.extc"),
                "--extern", f"extc-{name}", "--effects", effects, "--link", f"pkgconfig:{name}"]
        argv += ["--all"] if bind_all else ["--only", only]
        proc = subprocess.run(argv)
        if proc.returncode:
            return proc.returncode
        statement = ("C 库符合生成绑定所声明的地址与引用保留约束" if effects == "trusted"
                     else "C 库的地址与引用保留行为尚未声明")
        (package / "extpkg.toml").write_text(f"""[package]
name = "{name}"
version = {json.dumps(version)}
system = true

[system]
pkgconfig = "{name}"
header = {json.dumps(str(found), ensure_ascii=False)}

[[claim]]
id = "signature-unproven"
statement = "{statement}"
test = ""
state = "unverifiable"
""", encoding="utf-8")
        staged = temp / "packages.toml"
        staged.write_bytes(manifest.encode())
        changes = [(package, dest), (staged, path)]
        if lock is not None:
            digest, files = tree(package)
            lock[name] = dict(name=name, version=version, source="system:pkgconfig:" + name,
                              sha256="-", root=".", files=files, tree_sha256=digest)
            if any("tree_sha256" not in e for e in lock.values()):
                raise ProjectError("请先执行 extpkg fetch 补齐 extc.lock 的文件摘要")
            (temp / "extc.lock").write_bytes(lock_text(lock).encode())
            changes.append((temp / "extc.lock", lock_path))
        install(changes, temp)
    print(f"  add    {name} {version}  {dest}")
    return 0


def main():
    ap = argparse.ArgumentParser(prog="extpkg", description="extC 包工具")
    ap.add_argument("command", choices=["verify", "fetch", "vendor", "check", "build", "run", "add"])
    ap.add_argument("target", nargs="?", help="包目录、项目目录或 add 的包名")
    ap.add_argument("--project", default=".", help="项目目录，默认当前目录")
    ap.add_argument("--offline", action="store_true", help="仅使用本地包、缓存和 vendor")
    ap.add_argument("--locked", action="store_true", help="要求现有 extc.lock 完全匹配，禁止改写锁文件")
    ap.add_argument("--update", action="append", default=[], metavar="NAME",
                    help="fetch 时显式更新一个依赖的内容记录，可重复指定")
    ap.add_argument("--extc", default=str(DEFAULT_EXTC))
    ap.add_argument("--header", default="", help="add 使用的头文件路径")
    only = ap.add_mutually_exclusive_group()
    only.add_argument("--only", default="", help="add 仅绑定指定的逗号分隔函数")
    only.add_argument("--all", action="store_true", help="add 绑定头文件里的全部函数")
    ap.add_argument("--effects", choices=("none", "trusted"), default="trusted",
                    help="add 使用的 effects 签字策略")
    args = sys.argv[1:]
    sep = args.index("--") if "--" in args else len(args)
    opts = ap.parse_args(args[:sep])
    program_args = args[sep + 1:]
    if program_args and opts.command != "run":
        ap.error("只有 run 接受 -- 后的程序参数")
    if opts.update and (opts.command != "fetch" or opts.locked):
        ap.error("--update 仅用于未加 --locked 的 fetch")
    if opts.locked and opts.command in ("add", "verify"):
        ap.error(f"{opts.command} 不支持 --locked")
    extc = Path(opts.extc).resolve()
    if not extc.is_file() and shutil.which(opts.extc):
        extc = Path(shutil.which(opts.extc)).resolve()
    if opts.command in ("verify", "check", "build", "run") and not extc.is_file():
        raise ProjectError(f"编译器不在 {extc}，请先 make 或用 --extc 指定")
    if opts.command == "verify":
        if not opts.target:
            ap.error("verify 需要一个包目录")
        return cmd_verify(Path(opts.target).resolve(), extc)
    if opts.command == "add":
        if not opts.target:
            ap.error("add 需要一个 pkg-config 包名")
        return cmd_add(Path(opts.project).resolve(), opts.target, opts.header, opts.only, opts.all, opts.effects)

    root = Path(opts.target or opts.project).resolve()
    manifest = load_toml(root / "packages.toml")
    deps = dependencies(manifest)
    if opts.command == "fetch":
        fetch(root, deps, offline=opts.offline, locked=opts.locked, update=opts.update)
        return 0
    if opts.command == "vendor":
        materialize(root, deps, read_lock(root), replace=True)
        return 0
    return cmd_build(root, manifest, deps, extc, opts, program_args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ProjectError, OSError, tarfile.TarError, UnicodeError, subprocess.TimeoutExpired) as error:
        sys.exit(f"extpkg: {error}")
