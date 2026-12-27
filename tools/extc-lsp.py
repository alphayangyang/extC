#!/usr/bin/env python3
"""A language server for extC: diagnostics, outline, hover, go-to-definition, completion.

A workspace query checks the current unsaved source and its imports together.
The compiler returns the search paths it actually probed and the direct import
table. Edits invalidate those importers, including files created after an unsuccessful lookup.
Editor requests reuse the resulting declaration tables. No source files are saved.
"""

from collections import Counter
from pathlib import Path
import json
import os
import re
import subprocess
import sys
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from extc_project import search_dirs

# Symbol kinds (LSP's SymbolKind numbers).
K_FUNCTION, K_METHOD, K_STRUCT, K_ENUM, K_VARIABLE, K_INTERFACE = 12, 6, 23, 10, 13, 11

KEYWORDS = """fn let var if else while for in match return break continue struct type trait impl
use pub module trap yield drop par new dyn any ref mut const true false global self as""".split()

BUILTIN_TYPES = """i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 bool str void
slice buf vector hashMap map option result coroutine""".split()


def find_extc():
    env = os.environ.get("EXTC")
    if env:
        return env
    for cand in ("build/extc", "build-an/extc"):
        p = os.path.join(ROOT, cand)
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return "extc"


EXTC = find_extc()


def uri_to_path(uri):
    if uri.startswith("file://"):
        from urllib.parse import unquote, urlparse
        u = urlparse(uri)
        return unquote(u.path)
    return uri


def path_to_uri(path):
    from urllib.parse import quote
    return "file://" + quote(os.path.abspath(path))


def diagnostic_uri(path):
    if path == "<extc prelude>":
        path = os.path.join(ROOT, "stdlib", "prelude.extc")
    return path_to_uri(path)


def input_bytes(path, text, buffers):
    """A checked edit overrides just its own buffer within the same snapshot."""
    if buffers is None:
        return text.encode("utf-8")
    payload = bytearray()
    for filename, source in {**buffers, os.fspath(path): text}.items():
        if "\0" in filename or "\0" in source:
            raise ValueError("NUL in an editor buffer")
        payload.extend(filename.encode("utf-8") + b"\0")
        payload.extend(source.encode("utf-8") + b"\0")
    return payload


def run_compiler(text, path, flags, *, buffers=None, report=None, includes=None):
    """Run one compiler query over `text` (the buffer) and return its stdout lines."""
    strict = "--diagnostics-json" in flags
    try:
        mode = "--source-stdin" if buffers is None else "--workspace-stdin"
        if includes is None:
            includes = search_dirs(path)
        search = [arg for directory in includes for arg in ("-I", str(directory))]
        proc = subprocess.run([EXTC, *flags, mode, *search, path], input=input_bytes(path, text, buffers),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
        rows = [json.loads(line) for line in proc.stdout.splitlines() if line.strip()]
        if strict:
            if buffers is not None:
                metadata = [d for d in rows if isinstance(d, dict) and d.get("kind") == "workspace"]
                if len(metadata) != 1:
                    raise ValueError("expected one compiler workspace record")
                data = metadata[0]
                rows.remove(data)
                if (not all(isinstance(data.get(k), list) for k in ("inputs", "imports", "symbols"))
                        or not all(isinstance(f, str) for f in data["inputs"])):
                    raise ValueError("invalid workspace record")
                if report is not None:
                    report.update(data)
            for d in rows:
                if (not isinstance(d, dict) or d.get("severity") not in ("warning", "error")
                        or not isinstance(d.get("message"), str) or not isinstance(d.get("file"), str)
                        or any(type(d.get(key)) is not int for key in ("line", "col"))):
                    raise ValueError("invalid diagnostic record")
                keys = ("utf16Start", "utf16End", "endLine")
                if any(key in d for key in keys):
                    if (any(type(d.get(key)) is not int or d[key] < 0 for key in keys)
                            or (d["endLine"], d["utf16End"]) < (d["line"], d["utf16Start"])):
                        raise ValueError("invalid diagnostic range")
            if proc.returncode and not any(d["severity"] == "error" for d in rows):
                raise ValueError(f"compiler exited with status {proc.returncode} without diagnostics")
        return rows
    except (OSError, subprocess.TimeoutExpired, ValueError) as exc:
        if strict:
            raise RuntimeError(f"extC diagnostics unavailable: {exc}") from exc
        return []


def diagnostics_for(text, path, **options):
    """Compiler diagnostics and, for editor queries, a separate dependency index."""
    return run_compiler(text, path, ["--diagnostics-json", "--check-only"], **options)


WORD_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


QUALIFIED = re.compile(r"((?:[A-Za-z_][A-Za-z0-9_]*::)+)[A-Za-z0-9_]*$")


def cursor(text, line, char):
    """Convert LSP UTF-16 code units to a Python string index."""
    lines = text.split("\n")
    if line < 0 or line >= len(lines) or char < 0:
        return "", 0
    ln = lines[line]
    if ln.isascii():
        return ln, min(char, len(ln))
    units = 0
    for i, c in enumerate(ln):
        units += 2 if ord(c) > 0xFFFF else 1
        if units > char:
            return ln, i
    return ln, len(ln)


def word_at(text, line, char):
    ln, index = cursor(text, line, char)
    for m in WORD_RE.finditer(ln):
        if m.start() <= index <= m.end():
            return m.group(0)
    return None


def qualifier(text, position):
    ln, index = cursor(text, position["line"], position["character"])
    match = QUALIFIED.search(ln[:index])
    return match.group(1)[:-2] if match else None


def visible_symbols(report, prefix=None):
    """Yield local symbols first. Imports require a qualifier or an explicit open."""
    if not prefix:
        yield from report.get("symbols", ())
    for dep in report.get("imports", ()):
        if prefix and prefix not in (dep["name"], dep["module"]):
            continue
        for symbol in dep["symbols"]:
            if prefix or dep["wildcard"] or symbol["name"] in dep["names"]:
                yield {**symbol, "file": dep["file"]}


def verified_edit(text, path, rows, target, **options):
    """Recheck a single proposed edit. Other errors may remain at shifted offsets."""
    fix = target["fix"]
    start, end = fix["byteStart"], fix["byteEnd"]
    raw = text.encode()
    replacement = fix["replacement"].encode()
    if not 0 <= start <= end <= len(raw) or raw[start:end] == replacement:
        return False
    try:
        changed = (raw[:start] + replacement + raw[end:]).decode()
        after = diagnostics_for(changed, path, **options)
    except (RuntimeError, UnicodeError):
        return False

    def key(d, shift=0):
        return (d["file"], d["severity"], d.get("code"), d["message"],
                d.get("byteStart", -1) + shift, d.get("byteEnd", -1) + shift)

    delta = len(replacement) - (end - start)
    remaining = Counter()
    for d in rows:
        if d is target:
            continue
        local = (d["file"] or path) == (target["file"] or path)
        remaining[key(d, delta if local and d.get("byteStart", -1) >= end else 0)] += 1
    return not (Counter(map(key, after)) - remaining)


class Server:
    def __init__(self, stdin, stdout):
        self.stdin, self.stdout = stdin, stdout
        self.docs = {}          # uri -> text
        self.published = {}  # entry URI -> {target URI: diagnostics}
        self.fixes = {}
        self.reports = {}   # entry URI -> compiler declaration table and search paths
        self.dependents = {}  # candidate path -> open documents that tried it
        self.pending = None
        self.versions = {}
        self.versioned_edits = False
        self.shutdown = False

    # ---- transport -----------------------------------------------------
    def send(self, msg):
        body = json.dumps(msg).encode("utf-8")
        self.stdout.write(b"Content-Length: %d\r\n\r\n" % len(body))
        self.stdout.write(body)
        self.stdout.flush()

    def reply(self, ident, result=None, error=None):
        msg = {"jsonrpc": "2.0", "id": ident}
        if error is not None:
            msg["error"] = error
        else:
            msg["result"] = result
        self.send(msg)

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def read_message(self):
        headers = {}
        while True:
            line = self.stdin.readline()
            if not line:
                return None
            line = line.decode("ascii", "replace").strip()
            if not line:
                break
            if ":" in line:
                k, v = line.split(":", 1)
                headers[k.strip().lower()] = v.strip()
        try:
            length = int(headers.get("content-length", "0"))
        except ValueError:
            return None
        if length <= 0:
            return None
        data = self.stdin.read(length)
        try:
            return json.loads(data.decode("utf-8", "replace"))
        except json.JSONDecodeError:
            return None

    # ---- diagnostics ---------------------------------------------------
    def replace_diagnostics(self, entry, current):
        previous = self.published.pop(entry, {})
        if current:
            self.published[entry] = current
        targets = previous.keys() | current.keys()
        if self.pending is not None:
            self.pending.update(targets)
        else:
            self.flush(targets)

    def flush(self, targets):
        for target in sorted(targets):
            merged = []
            for result in self.published.values():
                for item in result.get(target, []):
                    if item not in merged:
                        merged.append(item)
            params = {"uri": target, "diagnostics": merged}
            if self.versions.get(target) is not None:
                params["version"] = self.versions[target]
            self.notify("textDocument/publishDiagnostics", params)

    def inputs(self):
        return {uri_to_path(uri): source for uri, source in self.docs.items()}

    def forget(self, uri):
        self.fixes.pop(uri, None)
        for path in set(self.reports.pop(uri, {}).get("inputs", ())):
            users = self.dependents[path]
            users.discard(uri)
            if not users:
                del self.dependents[path]

    def refresh(self, uri):
        entries = set(self.dependents.get(uri_to_path(uri), ()))
        entries.add(uri)
        self.refresh_entries(entries)

    def watched_files(self, changes):
        """Refresh open roots affected by manifest edits or on-disk imports."""
        entries = set()
        for change in changes:
            filename = uri_to_path(change["uri"])
            path = Path(filename)
            if path.name == "packages.toml":
                entries.update(uri for uri in self.docs if path.parent in Path(uri_to_path(uri)).parents)
            elif change["uri"] not in self.docs:
                entries.update(self.dependents.get(filename, ()))
        if entries:
            self.refresh_entries(entries)

    def refresh_entries(self, entries):
        """Publish one coherent revision even when several roots diagnose the same file."""
        self.pending = set()
        try:
            for entry in sorted(entries):
                if entry in self.docs:
                    self.publish(entry)
                else:
                    self.forget(entry)
                    self.replace_diagnostics(entry, {})
        finally:
            targets, self.pending = self.pending, None
            self.flush(targets)

    def publish(self, uri):
        self.fixes.pop(uri, None)
        report = {}
        text = self.docs.get(uri, "")
        path = uri_to_path(uri)
        try:
            rows = diagnostics_for(text, path, buffers=self.inputs(), report=report)
        except RuntimeError as exc:
            # Preserve the last diagnostic set and its dependency edges on
            # transport failure. Never offer edits or navigation from stale text.
            if uri in self.reports:
                self.reports[uri] = {"inputs": self.reports[uri]["inputs"]}
            self.notify("window/showMessage", {"type": 1, "message": str(exc)})
            return
        self.forget(uri)
        self.reports[uri] = report
        for candidate in report["inputs"]:
            self.dependents.setdefault(candidate, set()).add(uri)
        by_file = {uri: []}
        for d in rows:
            target = diagnostic_uri(d["file"] or path)
            line = max(1, d["line"]) - 1
            col = d.get("utf16Start", max(1, d["col"]) - 1)
            last = max(1, d.get("endLine", d["line"])) - 1
            end = d.get("utf16End", col + int(d.get("columnKnown", True)))
            msg = "\n".join(filter(None, (d["message"], d.get("note"), d.get("help"))))
            diagnostic = {
                "range": {"start": {"line": line, "character": col},
                          "end": {"line": last, "character": end}},
                "severity": 1 if d["severity"] == "error" else 2,
                "source": "extc", "code": d.get("code"), "message": msg,
            }
            if r := d.get("related"):
                diagnostic["relatedInformation"] = [{
                    "location": {"uri": diagnostic_uri(r["file"]) if r.get("file") else target, "range": {
                        "start": {"line": r["line"] - 1, "character": r["utf16Start"]},
                        "end": {"line": r["endLine"] - 1, "character": r["utf16End"]},
                    }},
                    "message": r["message"],
                }]
            by_file.setdefault(target, []).append(diagnostic)
            fix = d.get("fix")
            if (target == uri and d["severity"] == "error" and isinstance(fix, dict)
                    and fix.get("applicability") == "needs-review"
                    and isinstance(fix.get("replacement"), str)
                    and all(type(d.get(k)) is int and fix.get(k) == d[k]
                            for k in ("byteStart", "byteEnd", "line", "endLine", "utf16Start", "utf16End"))):
                self.fixes.setdefault(uri, []).append((diagnostic, d, rows))
        self.replace_diagnostics(uri, by_file)

    # ---- requests ------------------------------------------------------
    def code_actions(self, params):
        uri = params["textDocument"]["uri"]
        only = params.get("context", {}).get("only")
        if only and "quickfix" not in only:
            return []
        selection = params["range"]
        actions = []

        def pos(p):
            return p["line"], p["character"]

        for diagnostic, d, rows in self.fixes.get(uri, []):
            span = diagnostic["range"]
            if (pos(selection["end"]) < pos(span["start"]) or
                    pos(selection["start"]) > pos(span["end"])):
                continue
            if not verified_edit(self.docs[uri], uri_to_path(uri), rows, d, buffers=self.inputs()):
                continue
            replacement = d["fix"]["replacement"]
            edits = [{"range": span, "newText": replacement}]
            if self.versioned_edits:
                doc = {"uri": uri, "version": self.versions.get(uri)}
                edit = {"documentChanges": [{"textDocument": doc, "edits": edits}]}
            else:
                edit = {"changes": {uri: edits}}
            verb = "Insert" if span["start"] == span["end"] else "Replace with"
            actions.append({"title": f"{verb} `{replacement}`", "kind": "quickfix",
                            "diagnostics": [diagnostic], "edit": edit})
        return actions

    def on_initialize(self, ident, params):
        workspace = params.get("capabilities", {}).get("workspace", {})
        self.versioned_edits = workspace.get("workspaceEdit", {}).get("documentChanges", False)
        self.reply(ident, {
            "capabilities": {
                "textDocumentSync": 1,      # full text on every change
                "codeActionProvider": True,
                "documentSymbolProvider": True,
                "hoverProvider": True,
                "definitionProvider": True,
                "completionProvider": {"triggerCharacters": [".", ":"]},
            },
            "serverInfo": {"name": "extc-lsp", "version": "0.1"},
        })

    def on_document_symbol(self, ident, params):
        uri = params["textDocument"]["uri"]
        syms = self.reports.get(uri, {}).get("symbols", ())
        out = []
        for s in syms:
            kind = {"fn": K_FUNCTION, "method": K_METHOD, "struct": K_STRUCT,
                    "type": K_ENUM, "global": K_VARIABLE, "trait": K_INTERFACE}.get(
                        s.get("kind"), K_VARIABLE)
            line = max(1, int(s.get("line") or 1)) - 1
            name = s.get("name") or "?"
            detail = ""
            if s.get("kind") == "fn":
                detail = "fn / %s params" % s.get("params", 0)
            elif s.get("kind") == "struct":
                detail = "struct / %s fields" % s.get("fields", 0)
            elif s.get("kind") == "type":
                detail = "type / %s variants" % s.get("variants", 0)
            out.append({
                "name": name,
                "kind": kind,
                "detail": detail,
                "range": {"start": {"line": line, "character": 0},
                          "end": {"line": line, "character": 0}},
                "selectionRange": {"start": {"line": line, "character": 0},
                                   "end": {"line": line, "character": 0}},
            })
        self.reply(ident, out)

    def on_hover(self, ident, params):
        uri = params["textDocument"]["uri"]
        pos = params["position"]
        text = self.docs.get(uri, "")
        word = word_at(text, pos["line"], pos["character"])
        if not word:
            self.reply(ident, None)
            return
        for s in visible_symbols(self.reports.get(uri, {}), qualifier(text, pos)):
            if s.get("name") == word:
                kind = s.get("kind")
                if kind == "fn":
                    body = "fn %s / %s parameter(s)" % (word, s.get("params", 0))
                elif kind == "struct":
                    body = "struct %s / %s field(s)" % (word, s.get("fields", 0))
                elif kind == "type":
                    body = "type %s / %s variant(s)" % (word, s.get("variants", 0))
                elif kind == "method":
                    body = "method %s on `%s`" % (word, s.get("container", "?"))
                elif kind == "trait":
                    body = "trait %s" % word
                else:
                    body = "global %s" % word
                self.reply(ident, {"contents": {"kind": "markdown",
                                                "value": "```extc\n%s\n```" % body}})
                return
        if word in KEYWORDS:
            self.reply(ident, {"contents": {"kind": "plaintext", "value": "extC keyword"}})
        elif word in BUILTIN_TYPES:
            self.reply(ident, {"contents": {"kind": "plaintext", "value": "extC type"}})
        else:
            self.reply(ident, None)

    def on_definition(self, ident, params):
        uri = params["textDocument"]["uri"]
        pos = params["position"]
        text = self.docs.get(uri, "")
        word = word_at(text, pos["line"], pos["character"])
        if not word:
            self.reply(ident, None)
            return
        for s in visible_symbols(self.reports.get(uri, {}), qualifier(text, pos)):
            if s.get("name") == word:
                line = max(1, int(s.get("line") or 1)) - 1
                target = diagnostic_uri(s["file"]) if "file" in s else uri
                self.reply(ident, {"uri": target, "range": {
                    "start": {"line": line, "character": 0},
                    "end": {"line": line, "character": 0}}})
                return
        self.reply(ident, None)

    def on_completion(self, ident, params):
        uri = params["textDocument"]["uri"]
        text = self.docs.get(uri, "")
        items = []
        names = set()
        position = params["position"]
        prefix = qualifier(text, position)
        report = self.reports.get(uri, {})
        if prefix and not report.get("imports"):
            # After the second colon, the incomplete expression may have prevented
            # parsing. A placeholder lets the compiler resolve the same imports.
            ln, index = cursor(text, position["line"], position["character"])
            if ln[:index].endswith("::"):
                lines = text.split("\n")
                lines[position["line"]] = ln[:index] + "_completion" + ln[index:]
                temporary = {}
                try:
                    diagnostics_for("\n".join(lines), uri_to_path(uri),
                                    buffers=self.inputs(), report=temporary)
                    report = temporary
                except RuntimeError:
                    pass
        for s in visible_symbols(report, prefix):
            n = s.get("name")
            if n and n not in names:
                names.add(n)
                items.append({"label": n, "kind": 3})
        if prefix:
            self.reply(ident, items)
            return
        for w in KEYWORDS + BUILTIN_TYPES:
            if w not in names:
                names.add(w)
                items.append({"label": w, "kind": 14})
        for m in WORD_RE.finditer(text):
            w = m.group(0)
            if len(w) >= 3 and w not in names:
                names.add(w)
                items.append({"label": w, "kind": 1})
        self.reply(ident, items)

    # ---- dispatch ------------------------------------------------------
    def handle(self, msg):
        method = msg.get("method")
        ident = msg.get("id")
        params = msg.get("params") or {}
        if method == "initialize":
            self.on_initialize(ident, params)
        elif method == "initialized":
            pass
        elif method == "workspace/didChangeWatchedFiles":
            self.watched_files(params.get("changes", ()))
        elif method == "shutdown":
            self.reply(ident, None)
            self.shutdown = True
        elif method == "exit":
            return False
        elif method == "textDocument/didOpen":
            doc = params["textDocument"]
            self.versions[doc["uri"]] = doc.get("version")
            self.docs[doc["uri"]] = doc.get("text", "")
            self.refresh(doc["uri"])
        elif method == "textDocument/didChange":
            uri = params["textDocument"]["uri"]
            version = params["textDocument"].get("version")
            previous = self.versions.get(uri)
            if isinstance(previous, int) and isinstance(version, int) and version < previous:
                return True
            self.versions[uri] = version
            for ch in params.get("contentChanges", []):
                if "text" in ch:
                    self.docs[uri] = ch["text"]
            self.refresh(uri)
        elif method == "textDocument/didClose":
            uri = params["textDocument"]["uri"]
            self.versions.pop(uri, None)
            self.docs.pop(uri, None)
            self.refresh(uri)
        elif method == "textDocument/codeAction":
            self.reply(ident, self.code_actions(params))
        elif method == "textDocument/documentSymbol":
            self.on_document_symbol(ident, params)
        elif method == "textDocument/hover":
            self.on_hover(ident, params)
        elif method == "textDocument/definition":
            self.on_definition(ident, params)
        elif method == "textDocument/completion":
            self.on_completion(ident, params)
        elif ident is not None:
            self.reply(ident, error={"code": -32601, "message": "not implemented: %s" % method})
        return True

    def run(self):
        while True:
            msg = self.read_message()
            if msg is None:
                return 0
            if not self.handle(msg):
                return 0


def main():
    stdin = os.fdopen(sys.stdin.fileno(), "rb", buffering=0)
    stdout = os.fdopen(sys.stdout.fileno(), "wb", buffering=0)
    return Server(stdin, stdout).run()


if __name__ == "__main__":
    sys.exit(main())
