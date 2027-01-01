"""Publish explicitly selected extC functions for local, native consumption."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EXTC = Path(os.environ.get("EXTC", ROOT / "build/extc")).resolve()


def digest(data):
    return hashlib.sha256(data).hexdigest()


def compile_extc(cwd, *args):
    return subprocess.check_output([EXTC, "-w", *args], cwd=cwd)


SCALARS = "i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool".split()


def word(name):
    if not re.fullmatch(r"[a-zA-Z_]\w{0,126}", name, re.ASCII):
        raise SystemExit(f"unsupported module identifier {name}")
    return bytes([len(name)]) + name.encode()


def prototype(f, symbol):
    if len(f["args"]) > 64:
        raise SystemExit("too many native parameters")
    data = word(f["name"]) + word(symbol) + bytes([1 + SCALARS.index(f["returns"]), 1 + len(f["args"])])
    for n, t in f["args"]:
        data += word(n) + bytes([1 + SCALARS.index(t)])
    return data


def closed_scalar(f):
    """Only fixed scalar values cross the archive boundary, including loop bodies."""
    return (f.get("returns") in SCALARS and all(t in SCALARS for _, t in f["args"])
            and not any(f.get(k, True) for k in (
                "private", "staged", "extern", "unknown", "external", "calls", "writes",
                "traps", "neverReturns", "mutableGlobal", "alloc", "home", "first",
                "result", "retained"))
            and not any(f["stores"]) and not any(any(a.values()) for a in f["access"]))


def native(src, out, names, package, archive=False):
    name = src.stem
    if src.with_suffix(".link").exists():
        raise SystemExit("native providers with external dependencies are unsupported")
    data = compile_extc(src.parent, "--module-index", src)
    index = json.loads(data)
    if index["module"] != name or index["schema"] != 1:
        raise SystemExit("incompatible module index")
    api = ["// extc-native-v1"]
    adapter = ["use " + name]
    records = []
    exports = []
    types = []
    if len(names) > 127 or len(set(names)) != len(names):
        raise SystemExit("expected at most 127 distinct exports")
    for key in names:
        found = [(base, alias) for n, base, alias in index["scalarTypes"] if n == key and base in SCALARS]
        if found:
            base, alias = found[0]
            types.append(word(key) + bytes([1 + SCALARS.index(base), 1 + alias]))
            continue
        matches = [f for f in index["functions"] if f["name"] == key]
        f = matches[0] if len(matches) == 1 else None
        if archive and (not f or not closed_scalar(f)):
            raise SystemExit(f"{key} requires a semantic body")
        if (not f or not (archive or f.get("scalarLeaf") or "recipe" in f) or f["private"] or f["staged"]
                or f["extern"] or f["unknown"]
                or f["external"] or f["calls"] or f["writes"]
                or not re.fullmatch(r"[a-zA-Z_]\w*", key, re.ASCII)):
            raise SystemExit(f"{key} requires a semantic body")
        args = ", ".join(n + ":" + t for n, t in f["args"])
        values = ", ".join(n for n, t in f["args"])
        ret = f["returns"]
        if "recipe" in f:
            formal = f["recipe"]
            fresh = formal == "new"
            if (not all(re.fullmatch(r"(ref )?([iu](8|16|32|64)|f(32|64)|bool)", t)
                        for _, t in f["args"])
                    or f["result"] != (["fresh"] if fresh else [formal])
                    or f["home"] != fresh or f["first"] != int(fresh)
                    or bool(f["alloc"]) != fresh or any(f["stores"])):
                raise SystemExit("inconsistent return contract")
            expr = "new " + ret.removeprefix("ref ") if fresh else f["args"][formal][0]
            api.append(f"fn {key}({args})->{ret} {{ return {expr} }}")
            continue
        if not all(re.fullmatch(r"[iu](8|16|32|64)|f(32|64)|bool", t)
                   for t in [ret] + [t for _, t in f["args"]]):
            raise SystemExit("unsupported native representation")
        sig = f"({args})->{ret}"
        symbol = "extcm_" + digest(json.dumps([package, name, key, sig, index["host"]]).encode())[:32]
        exports.append((f, symbol))
        records.append(prototype(f, symbol))
        adapter.append(f"@export fn {symbol}{sig} {{ return {name}::{key}({values}) }}")
        api.extend([f'@private extern!("c") fn {symbol}{sig} effects Addr=0 Cont=0 Trap=0',
                    f"@inline fn {key}{sig} {{ return {symbol}({values}) }}"])
    if types and (not records or len(records) + len(types) != len(names)):
        raise SystemExit("scalar types require a native function in the same publication")
    if len(adapter) == 1:
        (out / src.name).write_text("\n".join(api[1:]) + "\n")
        compile_extc(out, "--check-only", out / src.name)
        return
    with tempfile.TemporaryDirectory() as tmp:
        bridge = Path(tmp) / "extcmbridge.extc"
        bridge.write_text("\n".join(adapter) + "\n")
        code = compile_extc(tmp, "-I", src.parent, "--emit-mir-c", bridge)
    obj = out / (name + ".o")
    subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-O2",
                    "-fwrapv", "-c", "-x", "c", "-", "-o", obj], input=code, check=True)
    if archive:
        lib = obj.with_suffix(".a")
        subprocess.run([*shlex.split(os.environ.get("AR", "ar")), "rcs", lib, obj], check=True)
        obj.unlink()
        obj = lib
    interface = ("\n".join(api) + "\n").encode()
    if len(records) + len(types) == len(names):
        interface = b"!extc-native-v2\n" + bytes([1 + len(types)]) + b"".join(types) + bytes([len(records)]) + b"".join(records)
    (out / src.name).write_bytes(interface)
    (out / (name + ".link")).write_text(
        f"{'archive' if archive else 'native'}-v1 {index['host']} {digest(interface)} {digest(obj.read_bytes())}\n")
    with tempfile.TemporaryDirectory() as tmp:
        client = Path(tmp) / "verify.extc"
        client.write_text(f"use {name}\nfn main(){{}}\n")
        compile_extc(tmp, "-I", out, "--check-only", client)
    return exports


def linear(src, out, names):
    index = json.loads(compile_extc(src.parent, "--module-index", src))
    if not 1 <= len(names) <= 127 or len(set(names)) != len(names):
        raise SystemExit("expected distinct MIR exports")
    data = bytearray([1, len(names)])
    for name in names:
        found = [f for f in index["functions"] if f["name"] == name]
        f = found[0] if len(found) == 1 else None
        program = (f.get("linear") or f.get("loanTree")) if f else None
        if (f and f.get("recipe") == "new" and f["returns"] == "ref i64"
                and f["result"] == ["fresh"] and f["alloc"] and f["home"] and f["first"] == 1):
            program = [["n", 0]]
        kinds = {"i64": 4, "bool": 11, "ref i64": 12}
        if (not f or f["private"] or f["staged"] or not program
                or any(t not in kinds for _, t in f["args"]) or len(f["args"]) > 64):
            raise SystemExit(f"{name} is outside the closed MIR subset")
        data.extend(word(name) + bytes([kinds[f["returns"]], len(f["args"]) + 1]))
        for n, t in f["args"]:
            data.extend(word(n) + bytes([kinds[t]]))
        data.append(len(program))
        for op, x, *rest in program:
            data.extend([ord(op), x + 1, rest[0] + 1 if rest else 1])
    (out / src.name).write_bytes(b"!extc-mir-v1\n" + digest(data).encode() + data)


def blueprint(source, record):
    """Encode a deliberately closed grammar over the compiler's checked tokens.

    Keeping a small grammar makes unsupported modifiers fail publication instead
    of silently stripping a constraint. No source text is parsed by the client.
    """
    if digest(source) != record["sha256"]:
        raise SystemExit("changed template input")
    tokens = [source[a:b].decode("ascii") for a, b in record["spans"]]
    pos = 0

    def peek():
        return tokens[pos] if pos < len(tokens) else ""

    def take(expected=None):
        nonlocal pos
        token = peek()
        if not token or (expected and expected != token):
            raise SystemExit(f"unsupported template token {token!r} at {pos}")
        pos += 1
        return token

    def accept(token):
        if peek() == token:
            take()
            return True
        return False

    def expr(priority=0, depth=0):
        if depth > 48:
            raise SystemExit("template nesting too deep")
        token = take()
        if token in ("true", "false", "null", "none", "move", "take"):
            raise SystemExit("unsupported template literal or modifier")
        if token == "(":
            result = expr(0, depth + 1)
            take(")")
        elif re.fullmatch("0|[1-9][0-9]{0,8}", token):
            result = b"i" + word("n" + token)
        elif accept("("):
            result = b"c" + word(token) + expr(0, depth + 1)
            take(")")
        else:
            result = b"v" + word(token)
        powers = {"+": 1, "-": 1, "*": 2}
        while powers.get(peek(), 0) > priority:
            op = take()
            result = op.encode() + result + expr(powers[op], depth + 1)
        return result

    functions = []
    while peek():
        private = accept("@")
        if private:
            take("private")
        host = accept("comptime")
        take("fn")
        name = take()
        generic = accept("<")
        formal = take() if generic else ""
        if generic:
            take(">")
        take("(")
        params = []
        while peek() != ")":
            param = take()
            take(":")
            fragment = accept("macro")
            if fragment:
                take("(")
            ty = take()
            if fragment:
                take(")")
            params.append(word(param) + (b"m" if fragment else b"t") + word(ty))
            if not accept(","):
                break
        take(")")
        ret = take() if accept("->") else "void"
        take("{")
        returns = accept("return")
        value = expr()
        take("}")
        if len(params) > 64 or (host and generic):
            raise SystemExit("unsupported template signature")
        flags = 1 + private + 2 * host + 4 * generic + 8 * returns
        functions.append(bytes([flags]) + word(name) + (word(formal) if generic else b"")
                         + word(ret) + bytes([len(params)+1]) + b"".join(params) + value)
    if not 1 <= len(functions) <= 127:
        raise SystemExit("expected 1..127 function templates")
    data = bytes([len(functions)]) + b"".join(functions)
    return b"!extc-template-v1\n" + digest(data).encode() + data


def templates(src, out):
    if src.with_suffix(".link").exists():
        raise SystemExit("template sidecar not supported")
    with tempfile.TemporaryDirectory() as tmp:
        driver = Path(tmp) / "consumer.extc"
        driver.write_text(f"use {src.stem}\nfn main(){{}}\n")
        deps = json.loads(compile_extc(tmp, "--module-lexemes", "-I", src.parent, driver))
        if len(deps) != 1 or Path(deps[0]["path"]).resolve() != src:
            raise SystemExit("templates must be self-contained")
        (out / src.name).write_bytes(blueprint(src.read_bytes(), deps[0]))
        compile_extc(tmp, "--check-only", "-I", out, driver)


def image(file, record):
    """Intern exact spellings. Preserve byte offsets and line endings for diagnostics."""
    if record.get("binary"):
        raise SystemExit(f"cannot republish a compiled dependency: {file}")
    source = file.read_bytes()
    if digest(source) != record["sha256"] or len(source) > 64 << 20:
        raise SystemExit(f"changed, already packed or too large: {file}")
    words = {}
    stream = bytearray()
    end = 0
    for start, stop in record["spans"]:
        if not end <= start < stop <= len(source):
            raise SystemExit("invalid token positions")
        stream.extend(re.sub(rb"[^ \n\t\r]", b" ", source[end:start]))
        token = source[start:stop]
        if token in words:
            stream.extend(f"{words[token]};".encode())
        else:
            words[token] = len(words)
            stream.extend(f"{len(token)}:".encode())
            stream.extend(token)
        end = stop
    stream.extend(re.sub(rb"[^ \n\t\r]", b" ", source[end:]))
    return f"!extc-staged-v1 {len(source)} {digest(stream)}\n".encode() + stream


def staged(src, out, imports):
    """Publish local dependencies, or the complete imported graph of a client."""
    std = Path(os.environ.get("EXTC_STD", ROOT / "stdlib")).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        driver = Path(tmp) / "extcmcheck.extc"
        if imports:
            driver.write_bytes(src.read_bytes())
        else:
            driver.write_text(f"use {src.stem}\nfn main(){{}}\n")
        records = json.loads(compile_extc(tmp, "--module-lexemes", "-I", src.parent, driver))
        expected = {}
        for record in records:
            path = Path(record["path"]).resolve()
            if path.is_relative_to(src.parent):
                rel = path.relative_to(src.parent)
            elif path.is_relative_to(std):
                if not imports:
                    continue
                rel = path.relative_to(std)
            else:
                raise SystemExit(f"dependency outside package: {path}")
            if rel in expected or path.with_suffix(".link").exists():
                raise SystemExit(f"duplicate or external link requirements: {rel}")
            expected[rel] = (record["spans"], record["lines"])
            target = out / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(image(path, record))
        if not expected:
            raise SystemExit("no publishable imports")
        # Force a second, relocated load. Reject missing or changed token boundaries.
        env = dict(os.environ)
        if imports:
            env["EXTC_STD"] = str(out)
        check = subprocess.check_output([EXTC, "-w", "--module-lexemes", "-I", out, driver],
                                        cwd=tmp, env=env)
        actual = {Path(x["path"]).resolve().relative_to(out): (x["spans"], x["lines"])
                  for x in json.loads(check) if Path(x["path"]).resolve().is_relative_to(out)}
        if expected != actual:
            raise SystemExit("module graph or token positions changed during publication")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("source", type=Path)
    cli.add_argument("-o", required=True, type=Path)
    cli.add_argument("--package", default="", help="stable package identity for native symbols")
    modes = cli.add_mutually_exclusive_group(required=True)
    modes.add_argument("--tables", action="store_true", help="publish immutable integer arrays")
    modes.add_argument("--templates", action="store_true", help="publish expression templates")
    modes.add_argument("--mir", action="append", help="publish a checked, relocatable i64 procedure")
    modes.add_argument("--archive", action="append", help="publish independent scalar ABI in a static archive")
    modes.add_argument("--export", action="append")
    modes.add_argument("--staged", action="store_true", help="publish local templates and their dependencies")
    modes.add_argument("--imports", action="store_true", help="package all dependencies of a client")
    opts = cli.parse_args()
    src, dest = opts.source.resolve(), opts.o.absolute()
    if dest.exists() or src.suffix != ".extc" or not re.fullmatch("[a-zA-Z_]\\w*", src.stem, re.ASCII):
        cli.error("expected a simple module name and a new output directory")
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        out = Path(tmp) / "modules"
        out.mkdir()
        if opts.tables:
            if src.with_suffix(".link").exists():
                cli.error("tables cannot depend on native objects")
            (out / src.name).write_bytes(compile_extc(src.parent, "--module-data", src))
        elif opts.templates:
            templates(src, out)
        elif opts.mir:
            linear(src, out, opts.mir)
        elif opts.archive:
            native(src, out, opts.archive, opts.package, archive=True)
        elif opts.export:
            native(src, out, opts.export, opts.package)
        else:
            staged(src, out, opts.imports)
        out.rename(dest)


if __name__ == "__main__":
    main()
