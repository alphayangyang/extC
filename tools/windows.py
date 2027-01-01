"""Build extC from the repository root with native MinGW-w64 GCC and Python."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile, ZIP_DEFLATED

CC = os.environ.get("CC") or "gcc"
BUILD = Path("build")
EXE = BUILD / "extc.exe"
VERSION = Path("VERSION").read_text(encoding="ascii").strip()


def run(*args):
    subprocess.run(args, check=True)


def generate():
    BUILD.mkdir(exist_ok=True)
    embed = BUILD / "embed.exe"
    run(CC, "-std=c11", "tools/embed.c", "-o", embed)
    (BUILD / "version.h").write_text(f'#define EXTC_VERSION "{VERSION}"\n', encoding="ascii")
    run(embed, "stdlib/prelude.extc", BUILD / "prelude_data.c", "extc_prelude")
    run(embed, "stdlib/std/sys/process.extabi", BUILD / "prelude_data.c", "extc_process", "--append")
    for name in ("console", "display", "channels", "shared"):
        stem = ("std_" if name in ("console", "display") else "rt_") + name
        run(embed, f"stdlib/std/sys/{name}.h", BUILD / (stem + ".inc"), "extc_" + stem)
    for path in Path("runtime/gc").rglob("*.c"):
        output = BUILD / path.relative_to("runtime").with_suffix(".inc")
        output.parent.mkdir(parents=True, exist_ok=True)
        run(embed, "--lines", path, output)
    for path in [*Path("runtime").glob("*.c"), *Path("runtime/platform").glob("*.h")]:
        name = "mode" if path.name == "terminal.h" else path.stem
        run(embed, path, BUILD / f"rt_{name}.inc", "extc_rt_" + name)


def build():
    generate()
    flags = ["-O1", "-std=c11", "-Ibuild"]
    flags += sorted({"-I" + str(h.parent) for h in Path("src").rglob("*.h")})

    def compile_unit(path):
        obj = BUILD / "obj" / path.with_suffix(".o")
        obj.parent.mkdir(parents=True, exist_ok=True)
        run(CC, *flags, "-c", path, "-o", obj)
        return obj

    sources = sorted(Path("src").rglob("*.c")) + [BUILD / "prelude_data.c"]
    with ThreadPoolExecutor(max_workers=6) as pool:
        objects = list(pool.map(compile_unit, sources))
    run(CC, "-static", *objects, "-o", EXE)
    run(EXE, "--version")


def package():
    if not subprocess.check_output([CC, "-dumpmachine"]).startswith(b"x86_64-w64-mingw32"):
        raise SystemExit("Windows packages require x86_64 MinGW-w64")
    name = f"extC-{VERSION}-windows-x86_64"
    dist = Path("dist")
    dist.mkdir(exist_ok=True)
    archive = dist / (name + ".zip")
    with ZipFile(archive, "w", compression=ZIP_DEFLATED) as out:
        out.write(EXE, name + "/bin/extc.exe")
        for path in [Path("LICENSE"), Path("NOTICE"), Path("VERSION"), *sorted(Path("stdlib").rglob("*"))]:
            if path.is_file():
                out.write(path, Path(name) / path)
    with tempfile.TemporaryDirectory(prefix="extC install ") as work:
        with ZipFile(archive) as bundle:
            bundle.extractall(work)
        exe = Path(work) / name / "bin/extc.exe"
        env = os.environ.copy()
        for key in ("EXTC_STD", "EXTC_BACKEND", "EXTC_RUN_DIR"):
            env.pop(key, None)
        (Path(work) / "main.extc").write_text(
            'use std::console::{println}\nfn main() { println("installed ok") }\n', encoding="ascii")
        for args, expected in [(["--version"], "extc " + VERSION), (["--run", "main.extc"], "installed ok")]:
            actual = subprocess.check_output([exe, *args], cwd=work, env=env, text=True)
            if (actual.partition("\n")[0] if args == ["--version"] else actual.rstrip("\n")) != expected:
                raise SystemExit(f"Installed compiler failed {args}")
    print("Verified", archive)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", action="store_true", help="also create and verify a Windows zip")
    if os.name != "nt":
        parser.error("run with Windows Python")
    options = parser.parse_args()
    build()
    if options.package:
        package()
