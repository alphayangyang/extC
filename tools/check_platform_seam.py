#!/usr/bin/env python3
"""The platform seam ledger.

The compiler emits C that calls a handful of non-ISO platform APIs: pthreads,
eventfd, mmap, epoll, ioctl, poll, clock_gettime, socket calls, and the stack
queries behind the recursion guard.  Each of those seams is allowed to live in
exactly one of two places:

  * a C body in the standard library (kind "body"), where every build compiles
    it with the C compiler and the inline-C gate checks it; or
  * a string literal in the compiler (kind "text"), where the emitted text
    carries it.

This gate keeps the ledger honest: it searches the standard library's C bodies
and the emitted string literals for non-ISO headers and symbols, then requires
that the set of files it finds equals the set of rows in the ledger, that each
row says why it is where it is, and that each row points at a test that exists.
A file that grows a new platform call without a row fails the gate, and a row
whose file has lost its platform call fails as stale.

Usage:
  python3 tools/check_platform_seam.py --gate
  python3 tools/check_platform_seam.py --selftest
"""

import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "stdlib" / "platform-seam.tsv"
EXTC = ROOT / "build" / "extc"

ISO_HEADERS = {
    "assert.h", "complex.h", "ctype.h", "errno.h", "fenv.h", "float.h",
    "inttypes.h", "iso646.h", "limits.h", "locale.h", "math.h", "setjmp.h",
    "signal.h", "stdalign.h", "stdarg.h", "stdatomic.h", "stdbool.h",
    "stddef.h", "stdint.h", "stdio.h", "stdlib.h", "stdnoreturn.h", "string.h",
    "tgmath.h", "threads.h", "time.h", "uchar.h", "wchar.h", "wctype.h",
}

# Prefixes and names that belong to POSIX or Linux rather than ISO C.  getenv
# and setenv are deliberately absent: they are ISO C and appear in emitted text
# for build-time plumbing, not as a platform dependency.
FOREIGN_PREFIXES = (
    "pthread_", "eventfd_", "epoll_", "sched_",
)
FOREIGN_NAMES = {
    "sysconf", "mmap", "munmap", "madvise", "getrlimit", "setrlimit",
    "clock_gettime", "clock_getres", "nanosleep", "poll", "sigaction", "kill",
    "fork", "execv", "execvp", "dup2", "pipe", "pipe2", "waitpid", "socket",
    "bind", "listen", "accept", "connect", "send", "recv", "getsockopt",
    "setsockopt", "getaddrinfo", "inet_pton", "inet_ntop", "ioctl", "unlink",
    "mkdir", "rmdir", "opendir", "readdir", "closedir", "dlopen", "dlsym",
    "getpid", "getppid", "ttyname", "isatty", "tcgetattr", "tcsetattr",
    "mkstemp", "fstat", "stat", "open", "close", "read", "write", "lseek",
}

INCLUDE_RE = re.compile(r"#include\s*<([^>]+)>")
CALL_RE = re.compile(r"(?<![A-Za-z0-9_])([A-Za-z_][A-Za-z0-9_]*)\s*\(")


def is_foreign_symbol(name):
    """Is this identifier a POSIX or Linux function rather than ISO C?"""
    if name in FOREIGN_NAMES:
        return True
    return any(name.startswith(p) for p in FOREIGN_PREFIXES)


def strip_c_comments(blob):
    """Remove C comments from a blob of source or emitted text."""
    out = []
    i = 0
    n = len(blob)
    while i < n:
        if blob.startswith("/*", i):
            end = blob.find("*/", i + 2)
            i = n if end < 0 else end + 2
            out.append(" ")
        elif blob.startswith("//", i):
            end = blob.find("\n", i + 2)
            i = n if end < 0 else end
            out.append(" ")
        else:
            out.append(blob[i])
            i += 1
    return "".join(out)


def string_literals(text):
    """Concatenate every C string literal in a source file, in order."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            end = text.find("\n", i)
            i = n if end < 0 else end
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
        elif c == "'":
            i += 1
            while i < n and text[i] != "'":
                if text[i] == "\\":
                    i += 1
                i += 1
            i += 1
        elif c == '"':
            i += 1
            buf = []
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n:
                    buf.append(text[i + 1])
                    i += 2
                    continue
                buf.append(text[i])
                i += 1
            i += 1
            out.append("".join(buf))
        else:
            i += 1
    return "\n".join(out)


def foreign_surface(blob):
    """Return the foreign headers and foreign symbols named by one blob."""
    clean = strip_c_comments(blob)
    headers = sorted({h for h in INCLUDE_RE.findall(clean) if h not in ISO_HEADERS})
    symbols = sorted({m.group(1) for m in CALL_RE.finditer(clean) if is_foreign_symbol(m.group(1))})
    return headers, symbols


def stdlib_files_with_c(root):
    """Every standard library module that carries an inline C body."""
    return sorted(p for p in (root / "stdlib").rglob("*.extc") if "inline_c" in p.read_text())


def body_rows(root):
    """Detected kind=body rows: standard library files whose C bodies name a foreign API."""
    found = {}
    for path in stdlib_files_with_c(root):
        headers = set()
        symbols = set()
        for record in dump_bodies(path):
            h, s = foreign_surface(record["sig"].decode("utf-8", "replace") + record["body"].decode("utf-8", "replace"))
            headers.update(h)
            symbols.update(s)
        if headers or symbols:
            found[str(path.relative_to(root))] = (sorted(headers), sorted(symbols))
    return found


def dump_bodies(path):
    """Run --dump-c-bodies on one module and return its records."""
    proc = subprocess.run([str(EXTC), "--dump-c-bodies", str(path)], capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError("dump failed for %s: %s" % (path, proc.stderr.decode("utf-8", "replace")))
    return parse_records(proc.stdout)


HEADER_RE = re.compile(rb"^##### body (.*):(\d+) (function|prologue) (\S+) (\d+) (\d+)$")


def parse_records(blob):
    """Split a --dump-c-bodies stream into records, by the byte counts it states."""
    records = []
    pos = 0
    n = len(blob)
    while pos < n:
        end = blob.find(b"\n", pos)
        if end < 0:
            raise RuntimeError("dump ends in the middle of a header")
        header = blob[pos:end]
        m = HEADER_RE.match(header)
        if not m:
            raise RuntimeError("dump header does not parse: %r" % header[:120])
        sig_len = int(m.group(5))
        body_len = int(m.group(6))
        cur = end + 1
        sig = blob[cur:cur + sig_len]
        cur += sig_len
        if blob[cur:cur + 1] != b"\n":
            raise RuntimeError("signature length does not end on a newline")
        cur += 1
        body = blob[cur:cur + body_len]
        cur += body_len
        if blob[cur:cur + 1] != b"\n":
            raise RuntimeError("body length does not end on a newline")
        cur += 1
        records.append({"path": m.group(1).decode("utf-8", "replace"), "line": int(m.group(2)),
                        "kind": m.group(3).decode("ascii"), "name": m.group(4).decode("utf-8", "replace"),
                        "sig": sig, "body": body})
        pos = cur
    return records


def text_rows(root):
    """Detected kind=text rows: compiler files whose emitted strings name a foreign API."""
    found = {}
    back = root / "src" / "back"
    files = sorted(list(back.rglob("*.c")) + list(back.rglob("*.inc")))
    for path in files:
        blob = string_literals(path.read_text(errors="replace"))
        headers, symbols = foreign_surface(blob)
        if headers or symbols:
            found[str(path.relative_to(root))] = (headers, symbols)
    return found


def read_manifest(path):
    """Read the ledger: (kind, where, reason, test) rows, comments skipped."""
    rows = []
    if not path.exists():
        return rows
    for lineno, line in enumerate(path.read_text().splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) != 4:
            raise RuntimeError("%s:%d: expected four tab-separated fields, found %d" % (path, lineno, len(parts)))
        rows.append({"kind": parts[0].strip(), "where": parts[1].strip(),
                     "reason": parts[2].strip(), "test": parts[3].strip(), "line": lineno})
    return rows


def compare(manifest, detected_body, detected_text, root):
    """Check the ledger against the detection result and return failure lines."""
    fails = []
    body_set = set(detected_body)
    text_set = set(detected_text)
    seen = {"body": set(), "text": set()}
    for row in manifest:
        kind = row["kind"]
        if kind not in ("body", "text"):
            fails.append("ledger line %d: kind must be body or text" % row["line"])
            continue
        if row["where"] in seen[kind]:
            fails.append("ledger line %d: %s is listed twice for kind %s" % (row["line"], row["where"], kind))
        seen[kind].add(row["where"])
        if not row["reason"]:
            fails.append("ledger line %d: %s has an empty reason" % (row["line"], row["where"]))
        if not row["test"]:
            fails.append("ledger line %d: %s has no test" % (row["line"], row["where"]))
        elif not (root / row["test"]).exists():
            fails.append("ledger line %d: the test %s does not exist" % (row["line"], row["test"]))
        if kind == "body" and row["where"] not in body_set:
            fails.append("ledger line %d: %s is filed as a C body but its bodies name no platform API (stale row)"
                         % (row["line"], row["where"]))
        if kind == "text" and row["where"] not in text_set:
            fails.append("ledger line %d: %s is filed as emitted text but its strings name no platform API (stale row)"
                         % (row["line"], row["where"]))
    for where in sorted(body_set - seen["body"]):
        fails.append("%s: its C bodies call a platform API and the ledger has no body row for it" % where)
    for where in sorted(text_set - seen["text"]):
        fails.append("%s: its emitted text calls a platform API and the ledger has no text row for it" % where)
    return fails


def check(root):
    """Full gate: detect both surfaces, then compare against the ledger."""
    if not EXTC.exists():
        return ["the compiler is not built: %s is missing" % EXTC]
    try:
        detected_body = body_rows(root)
        detected_text = text_rows(root)
        manifest = read_manifest(MANIFEST)
    except RuntimeError as exc:
        return [str(exc)]
    return compare(manifest, detected_body, detected_text, root)


def selftest():
    """Prove the comparison catches the four failure shapes."""
    root = ROOT
    good = [{"kind": "body", "where": "stdlib/a.extc", "reason": "why", "test": "tests/inline-c/run.sh", "line": 2},
            {"kind": "text", "where": "src/back/b.inc", "reason": "why", "test": "tests/threads/run.sh", "line": 3}]
    cases = [
        ("clean ledger", good, {"stdlib/a.extc"}, {"src/back/b.inc"}, []),
        ("unlisted body", good, {"stdlib/a.extc", "stdlib/c.extc"}, {"src/back/b.inc"},
         ["stdlib/c.extc: its C bodies call a platform API and the ledger has no body row for it"]),
        ("stale row", good, set(), {"src/back/b.inc"},
         ["ledger line 2: stdlib/a.extc is filed as a C body but its bodies name no platform API (stale row)"]),
        ("empty reason", [{"kind": "text", "where": "src/back/b.inc", "reason": "", "test": "tests/threads/run.sh", "line": 2}],
         set(), {"src/back/b.inc"}, ["ledger line 2: src/back/b.inc has an empty reason"]),
        ("missing test", [{"kind": "text", "where": "src/back/b.inc", "reason": "why", "test": "tests/nowhere.extc", "line": 2}],
         set(), {"src/back/b.inc"}, ["ledger line 2: the test tests/nowhere.extc does not exist"]),
    ]
    bad = 0
    for name, manifest, body, text, expected in cases:
        fails = compare(manifest, body, text, root)
        if fails != expected:
            bad += 1
            print("selftest %s: expected %r, got %r" % (name, expected, fails))
    if bad:
        print("selftest FAILED: %d of %d cases" % (bad, len(cases)))
        return 1
    print("ok  platform seam selftest: %d cases" % len(cases))
    return 0


def main(argv):
    """Command line: --gate checks the repository, --selftest the comparison."""
    if "--selftest" in argv:
        return selftest()
    if "--gate" not in argv:
        print("usage: check_platform_seam.py --gate | --selftest")
        return 2
    fails = check(ROOT)
    if fails:
        print("FAIL platform seam ledger")
        for line in fails:
            print("  " + line)
        return 1
    manifest = read_manifest(MANIFEST)
    print("ok  platform seam: %d rows (%d C bodies, %d emitted text) cover every non-ISO call"
          % (len(manifest), sum(1 for r in manifest if r["kind"] == "body"),
             sum(1 for r in manifest if r["kind"] == "text")))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
