"""Deterministic exact-version locks, archive cache and project-local copies."""
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import os
import re
import shutil
import tarfile
import tempfile
import urllib.request

from extc_project import ProjectError, load_toml, package_name

STAMP = ".extpkg-source"


def cache_dir():
    path = Path(os.environ.get("EXTPKG_CACHE", Path.home() / ".cache/extpkg"))
    path.mkdir(parents=True, exist_ok=True)
    return path


def file_hash(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def tree(base, *, vendor=False):
    if not base.is_dir():
        raise ProjectError(f"找不到包目录 {base}")
    files = sorted(p.relative_to(base).as_posix() for p in base.rglob("*") if p.is_file())
    if vendor and STAMP in files:
        files.remove(STAMP)
    h = hashlib.sha256()
    for rel in files:
        h.update(rel.encode() + b"\0")
        h.update(file_hash(base / rel).encode() + b"\n")
    return h.hexdigest(), files


def lock_text(entries):
    out = ["# extc.lock —— extpkg 生成，不要手改。用 extpkg fetch 更新。", "version = 1", ""]
    for name in sorted(entries):
        e = entries[name]
        out.append("[[package]]")
        for k in ("name", "version", "source", "sha256", "root", "tree_sha256", "files"):
            out.append(f"{k} = {json.dumps(e[k], ensure_ascii=False)}")
        out.append("")
    return "\n".join(out)


def read_lock(root):
    path = root / "extc.lock"
    data = load_toml(path)
    packages = data.get("package", [])
    if type(data.get("version")) is not int or data["version"] != 1 or not isinstance(packages, list):
        raise ProjectError(f"{path} 需要 version = 1 和 [[package]] 列表")
    lock = {}
    for entry in packages:
        if not isinstance(entry, dict):
            raise ProjectError(f"{path} 的 [[package]] 格式错误")
        name = package_name(entry.get("name"))
        if name in lock:
            raise ProjectError(f"{path} 重复记录了 {name}")
        if (any(not isinstance(entry.get(k), str) for k in ("version", "source", "root", "sha256"))
                or not isinstance(entry.get("files"), list)
                or any(not isinstance(f, str) for f in entry["files"])):
            raise ProjectError(f"{path} 中 {name} 的字段不完整")
        for key in ("sha256", "tree_sha256"):
            if key == "tree_sha256" and key not in entry:
                continue  # older v1 locks acquire this field on fetch
            if key == "sha256" and entry["source"].startswith("system:") and entry[key] == "-":
                continue
            if not isinstance(entry[key], str) or not re.fullmatch("[0-9a-f]{64}", entry[key]):
                raise ProjectError(f"{path} 中 {name} 的 {key} 格式错误")
        lock[name] = entry
    return lock


def check_hash(name, want, got):
    if want and want != got:
        raise ProjectError(f"{name} 哈希不符，期望 {want}，实得 {got}")


def same_origin(root, dep, entry):
    if entry["version"] != dep.version:
        return False
    # Older v1 locks recorded relative archives as absolute file URIs.
    return entry["source"] in (dep.source, dep.url(root))


def check_lock(root, deps, lock):
    changed = set(deps) ^ set(lock)
    changed.update(name for name in deps.keys() & lock.keys()
                   if not same_origin(root, deps[name], lock[name]))
    if changed:
        names = ", ".join(sorted(changed))
        raise ProjectError(f"packages.toml 与 extc.lock 不一致，涉及 {names}。请运行 extpkg fetch")
    for name, dep in deps.items():
        check_hash(name, dep.sha256, lock[name]["sha256"])


def unpack(archive, dst):
    """Always extract a fresh tree. The cache contains only the original archive."""
    with tarfile.open(archive, "r:*") as tf:
        roots = set()
        for member in tf.getmembers():
            path = Path(member.name)
            if path.is_absolute() or ".." in path.parts or not (member.isdir() or member.isfile()):
                raise ProjectError(f"包内仅支持普通文件与相对目录，无法解包 {member.name!r}")
            if path.parts:
                roots.add(path.parts[0])
        if len(roots) != 1:
            raise ProjectError(f"归档需要一个顶层目录，实得 {sorted(roots)}")
        tf.extractall(dst, **({"filter": "data"} if hasattr(tarfile, "data_filter") else {}))
    top = dst / roots.pop()
    if not top.is_dir() or (top / STAMP).exists():
        raise ProjectError(f"包需要顶层目录，{STAMP} 为包工具保留")
    return top


def bucket(root, dep):
    # Two projects can resolve the same dependency name and version to different origins.
    key = json.dumps([dep.name, dep.version, dep.url(root)]).encode()
    return cache_dir() / "archives" / hashlib.sha256(key).hexdigest()


@contextmanager
def archive_file(root, dep, want, offline, update=False):
    """Publish a new cache entry only after validating its digest and contents."""
    folder = bucket(root, dep)
    files = sorted(folder.glob("*.download"))
    if want:
        files = [folder / (want + ".download")]
        if re.fullmatch(r"[\w.+?-]+", dep.version):
            files.append(cache_dir() / f"{dep.name}-{dep.version}.download")
    if not update or (offline and want):
        if not want and len(files) > 1:
            raise ProjectError(f"{dep.name} 有多个缓存版本，指定 sha256 或使用 fetch --update {dep.name}")
        for path in files:
            if not path.is_file():
                continue
            got = file_hash(path)
            if path.parent != folder and got != want:
                continue  # an old name/version cache entry may belong to another origin
            check_hash(dep.name, want or path.stem, got)
            yield path, got
            return
    if offline:
        raise ProjectError(f"--offline 但缓存里没有 {dep.name}-{dep.version}，请先跑一次 extpkg fetch")
    folder.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        path = Path(tmp) / "archive"
        with urllib.request.urlopen(dep.url(root), timeout=120) as src, path.open("wb") as dest:
            shutil.copyfileobj(src, dest)
        got = file_hash(path)
        check_hash(dep.name, want, got)
        yield path, got
        path.replace(folder / (got + ".download"))


def fetch(root, deps, *, offline=False, locked=False, update=()):
    target = root / "extc.lock"
    old = read_lock(root) if target.is_file() or locked else {}
    if locked:
        check_lock(root, deps, old)
    unknown = set(update) - deps.keys()
    if unknown:
        raise ProjectError("没有这些依赖 " + ", ".join(sorted(unknown)))
    result = {}
    for name, dep in deps.items():
        prior = old.get(name)
        if name in update or (prior and not same_origin(root, dep, prior)):
            prior = None
        want = dep.sha256
        if prior:
            check_hash(name, want, prior["sha256"])
            want = prior["sha256"]
        top = "."
        if dep.kind == "archive":
            with archive_file(root, dep, want, offline, name in update) as (archive, digest):
                with tempfile.TemporaryDirectory() as tmp:
                    directory = unpack(archive, Path(tmp))
                    top = directory.name
                    contents, files = tree(directory)
            if not prior:
                print(f"  首次获取 {name} {dep.version}  sha256={digest}")
        else:
            contents, files = tree(dep.directory(root))
            digest = contents if dep.kind == "path" else "-"
            check_hash(name, want, digest)
        if prior:
            check_hash(name, prior.get("tree_sha256"), contents)
        entry = dict(name=name, version=dep.version, source=dep.source, root=top,
                     sha256=digest, tree_sha256=contents, files=files)
        if locked and entry != prior:
            raise ProjectError(f"{name} 的记录有变化，--locked 禁止修改 extc.lock。请运行 extpkg fetch")
        result[name] = entry
        print(f"  {dep.kind:<8} {name} {dep.version}  {len(files)} 个文件")
    if not locked:
        text = lock_text(result)
        if not target.is_file() or target.read_bytes() != text.encode():
            with tempfile.TemporaryDirectory(dir=root) as tmp:
                staged = Path(tmp) / "extc.lock"
                staged.write_bytes(text.encode())
                staged.replace(target)
    return result


def stamp(entry):
    return f"{entry['source']}\nsha256={entry['sha256']}\ntree_sha256={entry['tree_sha256']}\n"


def check_tree(path, dep, entry, *, installed=False):
    expected = entry.get("tree_sha256")
    if not expected and dep.kind == "path":
        expected = entry["sha256"]
    if not expected:
        raise ProjectError(f"{dep.name} 缺少文件内容记录，请先运行 extpkg fetch 更新 extc.lock")
    digest, files = tree(path, vendor=installed)
    check_hash(dep.name, expected, digest)
    if dep.kind == "path":
        check_hash(dep.name, entry["sha256"], digest)
    if files != entry["files"]:
        raise ProjectError(f"{dep.name} 的文件列表与 extc.lock 不一致")
    if installed:
        marker = path / STAMP
        origin = marker.read_text(encoding="utf-8") if marker.is_file() else ""
        if origin not in (stamp(entry), f"{entry['source']}\nsha256={entry['sha256']}\n"):
            raise ProjectError(f"{dep.name} 的 vendor 来源与 extc.lock 不一致")


def install(changes, temp):
    """Rename staged siblings on the same filesystem. Roll back earlier installs on error."""
    backups = []
    try:
        for index, (source, dest) in enumerate(changes):
            backup = temp / f"previous-{index}"
            if dest.exists():
                dest.rename(backup)
            backups.append((source, dest, backup))
            source.rename(dest)
    except BaseException:
        for source, dest, backup in reversed(backups):
            if dest.exists():
                dest.rename(source)
            if backup.exists():
                backup.rename(dest)
        raise


def materialize(root, deps, lock, *, replace=False):
    """Validate local inputs and stage missing archives without contacting a registry."""
    check_lock(root, deps, lock)
    pending = []
    for name, dep in deps.items():
        entry = lock[name]
        dest = dep.directory(root)
        if dep.kind != "archive":
            check_tree(dest, dep, entry)
            continue
        if dest.exists():
            try:
                check_tree(dest, dep, entry, installed=True)
                continue
            except ProjectError as exc:
                if not replace:
                    raise ProjectError(f"{exc}。检查本地修改后可用 extpkg vendor 同步旧副本") from exc
                if not (dest / STAMP).is_file():
                    raise ProjectError(f"{dest} 不是由 extpkg 管理的副本，保留原文件") from exc
                old = (dest / STAMP).read_text(encoding="utf-8").splitlines()
                if len(old) != 3 or old[2] != "tree_sha256=" + tree(dest, vendor=True)[0]:
                    raise ProjectError(f"{dest} 有本地修改，保留原文件，请先移走该目录") from None
        pending.append((dep, entry, dest))
    if not pending:
        return
    vendor = root / "vendor"
    vendor.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=vendor) as tmp:
        stage = Path(tmp)
        changes = []
        for i, (dep, entry, dest) in enumerate(pending):
            with archive_file(root, dep, entry["sha256"], True) as (archive, _):
                top = unpack(archive, stage / f"new-{i}")
                if entry["root"] != top.name:
                    raise ProjectError(f"{dep.name} 的归档目录与 extc.lock 不一致")
                check_tree(top, dep, entry)
                (top / STAMP).write_bytes(stamp(entry).encode())
                changes.append((top, dest))
        install(changes, stage)
