"""Local project metadata shared by extpkg and the language server.

Parsing a project must never download, generate, compile or hash a dependency.
"""
from dataclasses import dataclass
from pathlib import Path
import re


class ProjectError(ValueError):
    """A project error that can be shown directly at the command line or in the editor."""


def toml_parser():
    try:
        import tomllib
        return tomllib
    except ModuleNotFoundError:
        try:
            import tomli
            return tomli
        except ModuleNotFoundError as exc:
            raise ProjectError("reading packages.toml requires Python 3.11+ or tomli") from exc


def parse_toml(text, path):
    parser = toml_parser()
    try:
        return parser.loads(text)
    except parser.TOMLDecodeError as exc:
        raise ProjectError(f"{path} — {exc}") from exc


def load_toml(path):
    try:
        return parse_toml(path.read_text(encoding="utf-8"), path)
    except (OSError, UnicodeError) as exc:
        raise ProjectError(f"cannot read {path} — {exc}") from exc


def table(data, key):
    value = data.get(key, {})
    if not isinstance(value, dict):
        raise ProjectError(f"expected a [{key}] table")
    return value


def package_name(name):
    if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.+-]*", name):
        raise ProjectError(f"invalid package name {name!r}")
    return name


@dataclass(frozen=True)
class Dependency:
    name: str
    version: str
    source: str
    sha256: str = ""

    @property
    def kind(self):
        if self.source.startswith("path:"):
            return "path"
        if self.source.startswith("system:"):
            return "system"
        return "archive"

    def directory(self, root):
        if self.kind == "path":
            return (root / self.source[5:]).resolve()
        return root / "vendor" / self.name

    def url(self, root):
        if self.source.startswith("archive:"):
            return (root / self.source[8:]).resolve().as_uri()
        return self.source


def dependencies(manifest):
    """Preserve relative origins in the lock. Absolute locations are process-local."""
    result = {}
    for name, spec in sorted(table(manifest, "dependencies").items()):
        package_name(name)
        if not isinstance(spec, dict):
            raise ProjectError(f"expected a dependency table for {name}")
        keys = [k for k in ("system", "path", "source", "url") if k in spec and spec[k] is not False]
        if len(keys) != 1:
            raise ProjectError(f"{name} needs exactly one of path, source or system = true")
        key, value = keys[0], spec[keys[0]]
        if key == "system" and value is True:
            source = "system:pkgconfig:" + name
        elif key == "system" or not isinstance(value, str) or not value or "\0" in value:
            raise ProjectError(f"invalid {key} for {name}")
        elif key == "path":
            source = "path:" + value
        elif value.startswith(("http://", "https://", "file://")):
            source = value
        elif Path(value).is_absolute():
            source = Path(value).as_uri()
        else:
            source = "archive:" + value
        version = spec.get("version", "?")
        if type(version) not in (str, int) or str(version) == "":
            raise ProjectError(f"invalid version for {name}")
        digest = spec.get("sha256", "")
        if not isinstance(digest, str) or digest and not re.fullmatch("[0-9A-Fa-f]{64}", digest):
            raise ProjectError(f"expected a SHA-256 digest for {name}")
        if digest and key == "system":
            raise ProjectError(f"{name} is a system package and has no archive")
        result[name] = Dependency(name, str(version), source, digest.lower())
    return result


def project_root(path):
    for root in Path(path).absolute().parents:
        if (root / "packages.toml").is_file():
            return root
    return None


def search_dirs(path):
    root = project_root(path)
    if root is None:
        return ()
    deps = dependencies(load_toml(root / "packages.toml"))
    return tuple(dep.directory(root) for dep in deps.values())


def entry_file(root, manifest):
    """Same precedence as findProjectEntry in src/driver/project.c."""
    build = table(manifest, "build")
    if "entry" in build:
        name = build["entry"]
        if not isinstance(name, str) or not name or "\0" in name or not (root / name).is_file():
            raise ProjectError(f"{root / 'packages.toml'} — invalid [build] entry {name!r}")
        return root / name
    for file in (root / "src/main.extc", root / "main.extc"):
        if file.is_file():
            return file
    files = [f for f in root.glob("*.extc") if f.is_file() and f.name != ".extc"]
    if len(files) == 1:
        return files[0]
    raise ProjectError(f"no unambiguous entry in {root}, set [build] entry in packages.toml")
