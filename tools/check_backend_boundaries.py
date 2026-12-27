"""Check actual compiler include and symbol dependencies across the two pipelines."""
import argparse
import re
import subprocess
from pathlib import Path


def owner(path):
    path = Path(path)
    if path.parts[0] in ("mir", "legacy", "driver"):
        return path.parts[0]
    if path.name == "main.c" or path.name == "main.o":
        return "driver"
    return "common"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("objects", type=Path, nargs="?", default=Path("build/obj"))
    parser.add_argument("--only", choices=("mir", "legacy"))
    args = parser.parse_args()
    errors = set()
    objects = {}
    definitions = {}
    uses = []

    def check(src, dst):
        if owner(src) not in ("driver", owner(dst)) and owner(dst) != "common":
            errors.add(f"{src} depends on {dst}")

    for source in Path("src").rglob("*.c"):
        rel = source.relative_to("src")
        if args.only and owner(rel) not in ("common", "driver", args.only):
            continue
        obj = args.objects / rel.with_suffix(".o")
        objects[str(obj)] = rel
        deps = obj.with_suffix(".d").read_text().replace("\\\n", " ").splitlines()[0]
        for dep in deps.split()[1:]:
            if dep.startswith("src/"):
                check(rel, Path(dep).relative_to("src"))

    lines = subprocess.check_output(["nm", "-A", "-g", *objects], text=True)
    for line in lines.splitlines():
        path, _, data = line.partition(":")
        if path not in objects:
            continue
        match = re.search(r"\b([A-Za-z]) (\S+)$", data)
        if match:
            kind, symbol = match.groups()
            if kind == "U":
                uses.append((objects[path], symbol))
            elif kind.isupper():
                definitions[symbol] = objects[path]
    if not definitions:
        raise SystemExit("no object symbols found")
    for src, symbol in uses:
        if symbol in definitions:
            check(src, definitions[symbol])
    for error in sorted(errors):
        print(error)
    print(f"{len(objects)} objects, {len(errors)} forbidden dependencies")
    return int(bool(errors))


if __name__ == "__main__":
    raise SystemExit(main())
