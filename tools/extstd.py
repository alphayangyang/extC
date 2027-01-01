"""Publish a standalone host SDK. The source tree is never edited in place."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

from extmod import EXTC, ROOT, digest, native

STD = ROOT / "stdlib"
CORE = Path("std/num/integer.extc")
PRIVATE = Path("std/sys/heap.extc")


def probe(path, sdk, work):
    name = "::".join(path.with_suffix("").parts)
    with tempfile.TemporaryDirectory(dir=work) as temp:
        main = Path(temp) / "client.extc"
        main.write_text(f"use {name}\nfn main(){{}}\n")
        records = sp.check_output([EXTC, "--module-lexemes", main],
                                  cwd=temp, env=dict(os.environ, EXTC_STD=str(sdk)))
        return {Path(r["path"]).resolve().relative_to(sdk): r for r in json.loads(records)}


def seal(image, facts, mir):
    magic = b"!extc-ast-v5\n"
    start = len(magic) + 64
    graph = image[start+2:]
    key = digest(graph).encode()
    draft = b"\0\0"
    if image[:start+2] != magic + digest(key + draft).encode() + draft:
        raise SystemExit("invalid draft image")
    sections = section(facts) + section(mir)
    return magic + digest(key + sections).encode() + sections + graph


def section(facts):
    size = len(facts)
    prefix = bytearray()
    while size >= 128:
        prefix.append(128 | (size & 127))
        size >>= 7
    prefix.append(size)
    return bytes(prefix) + facts


def contents(sdk):
    return {str(p.relative_to(sdk)): digest(p.read_bytes())
            for p in sorted(sdk.rglob("*")) if p.is_file() and p != sdk / "sdk.json"}


def verify(sdk):
    manifest = json.loads((sdk / "sdk.json").read_text())
    if manifest["schema"] != 2 or manifest["compiler"] != digest(EXTC.read_bytes()):
        raise SystemExit("SDK requires its publishing compiler")
    if manifest["files"] != contents(sdk):
        raise SystemExit("SDK content mismatch")


def publish(out, jobs):
    if out.exists():
        raise SystemExit("use a new SDK path")
    modules = sorted(p.relative_to(STD) for p in STD.glob("std/**/*.extc"))
    public = [p for p in modules if p != PRIVATE]
    with tempfile.TemporaryDirectory(dir=out.parent) as work, ThreadPoolExecutor(jobs) as pool:
        sdk = Path(work) / "sdk"
        sdk.mkdir()
        os.environ["EXTC_STD"] = str(STD)
        seen = {}
        for graph in pool.map(lambda p: probe(p, STD, work), public):
            for p, record in graph.items():
                if seen.setdefault(p, record) != record:
                    raise SystemExit(f"inconsistent dependency: {p}")
        if set(seen) != set(modules):
            raise SystemExit("unobserved modules: " + str(set(modules) ^ set(seen)))
        for p in modules:
            if p == CORE:
                continue
            (sdk / p.parent).mkdir(parents=True, exist_ok=True)
            if digest((STD / p).read_bytes()) != seen[p]["sha256"]:
                raise SystemExit(f"changed source: {p}")
            (sdk / p).write_bytes(sp.check_output([EXTC, "-w", "--module-ast", STD / p]))
        for p in (STD / "std").rglob("*"):
            if p.is_file() and p.suffix != ".extc":
                shutil.copyfile(p, sdk / p.relative_to(STD))
        shutil.copyfile(STD / "INDEX", sdk / "INDEX")
        core = sdk / CORE
        exports = native(STD / CORE, core.parent, ["gcd", "isqrt"], "extc.std.num.integer.v1", archive=True)
        lib = sdk / "lib"
        lib.mkdir()
        shutil.copyfile(core.with_suffix(".a"), lib / "libextcstd.a")
        header = ["#pragma once", "#include <stdint.h>", '#ifdef __cplusplus',
                  'extern "C" {', '#endif']
        for f, symbol in exports:
            if f["returns"] != "u64" or any(t != "u64" for _, t in f["args"]):
                raise SystemExit("unexpected std integer ABI")
            args = ", ".join("uint64_t " + n for n, _ in f["args"])
            header.extend([f"uint64_t {symbol}({args});", f"#define extcstd_v1_{f['name']} {symbol}"])
        header.extend(["#ifdef __cplusplus", "}", "#endif"])
        (sdk / "include").mkdir()
        (sdk / "include/extcstd.h").write_text("\n".join(header) + "\n")
        facts = {}
        for path, graph in zip(public, pool.map(lambda p: probe(p, sdk, work), public)):
            if path not in graph or (CORE in graph and not graph[CORE].get("binary")):
                raise SystemExit(f"failed to resolve {path}")
            for p, record in graph.items():
                if p != CORE and any(record[k] != seen[p][k] for k in ("lines", "spans")):
                    raise SystemExit(f"changed token positions in {p}")
                if p != CORE and facts.setdefault(p, (record["checked"], record["mir"])) != (record["checked"], record["mir"]):
                    raise SystemExit(f"context-dependent facts: {p}")
        for p, record in facts.items():
            image = sdk / p
            image.write_bytes(seal(image.read_bytes(), *map(bytes.fromhex, record)))
        # Force every sealed CFG through a new compiler process, including
        # functions that a normal empty import would leave unreachable.
        for graph in pool.map(lambda p: probe(p, sdk, work), public):
            for p, record in graph.items():
                if p != CORE and record["mir"] != facts[p][1]:
                    raise SystemExit(f"changed checked MIR after relocation: {p}")
        manifest = dict(schema=2, checked_bytes=sum(len(v)//2 for v, _ in facts.values()),
                        mir_bytes=sum(len(v)//2 for _, v in facts.values()), host=core.with_suffix(".link").read_text().split()[1],
                        compiler=digest(EXTC.read_bytes()),
                        files=contents(sdk))
        (sdk / "sdk.json").write_text(json.dumps(manifest, indent=2) + "\n")
        sdk.rename(out)
    print(f"published {len(modules)} modules for {manifest['host']}")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("-o", type=Path, required=True)
    cli.add_argument("-j", type=int, default=4)
    cli.add_argument("--verify", action="store_true")
    args = cli.parse_args()
    if args.verify:
        verify(args.o.resolve())
    else:
        publish(args.o.resolve(), args.j)
