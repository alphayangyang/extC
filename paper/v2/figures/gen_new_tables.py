#!/usr/bin/env python3
"""Tables for the two subsystems added after the first paper: concurrency and build-time evaluation.

Inputs: paper/v2/data/{concurrency,comptime-fib,comptime-table,contracts}.tsv
Outputs: paper/v2/tables/{concurrency,comptimefib,comptimetable,contracts}.tex

Kept separate from gen_tables.py so each table group can be regenerated on its own; both read only
committed TSV files and write only committed .tex files.
"""
import csv, os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
PAPER = os.path.join(ROOT, "paper", "v2")
DATA = os.path.join(PAPER, "data")
TAB = os.path.join(PAPER, "tables")
R = chr(92)

def load(name):
    with open(os.path.join(DATA, name)) as f:
        return list(csv.DictReader(f, delimiter="\t"))

def fnum(x, nd=1):
    return ("%." + str(nd) + "f") % float(x)

def row(*cells):
    return " & ".join(str(c) for c in cells) + " " + R + R

def write(name, lines):
    os.makedirs(TAB, exist_ok=True)
    with open(os.path.join(TAB, name), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote tables/" + name)

SHRINK = (R + "resizebox{" + R + "ifdim" + R + "width>" + R + "linewidth" + R + "linewidth" +
          R + "else" + R + "width" + R + "fi}{!}{")

def table(label, caption, colspec, head, body, size="small", wide=True):
    env = "table*" if wide else "table"
    lines = [R + "begin{" + env + "}[t]", R + "centering",
             R + "setlength{" + R + "tabcolsep}{4pt}", R + size,
             R + "caption{" + caption + "}", R + "label{" + label + "}", SHRINK,
             R + "begin{tabular}{" + colspec + "}", R + "toprule"]
    lines += head
    lines.append(R + "midrule")
    lines += body
    lines += [R + "bottomrule", R + "end{tabular}}", R + "end{" + env + "}"]
    return lines

def concurrency():
    v = {}
    for r in load("concurrency.tsv"):
        v[(r["bench"], r["lang"], r["metric"])] = float(r["value"])
    def cells(b, m, nd=1):
        return [fnum(v[(b, l, m)], nd) for l in ("extc", "c", "go", "rust")]
    body = []
    for b, m, nd, label in [
            ("spawn", "us", 1, "task spawn and join ($" + R + "mu$s)"),
            ("pingpong", "ns", 0, "unbuffered rendezvous, round trip (ns)"),
            ("chan", "ms", 1, "one million messages (ms)"),
            ("chan", "mops", 1, "message throughput (M/s)"),
            ("speedup1", "ms", 0, "CPU-bound work, 1 task (ms)"),
            ("speedup2", "ms", 0, "CPU-bound work, 2 tasks (ms)"),
            ("speedup4", "ms", 0, "CPU-bound work, 4 tasks (ms)"),
            ("speedup8", "ms", 0, "CPU-bound work, 8 tasks (ms)")]:
        body.append(row(label, *cells(b, m, nd)))
    head = [row("microbenchmark", R + "multicolumn{4}{c}{same program, four languages}"),
            R + "cmidrule(lr){2-5}",
            row("", "extC", "pthreads (C)", "goroutines (Go)", "std threads (Rust)")]
    cap = ("One microbenchmark per row, written four times: extC, a pthreads program in C, Go",
           " goroutines, and Rust std threads; four pinned cores.  Every language computes the same",
           " checksum, checked across languages for the channel and speedup rows; the speedup rows use",
           " the same $8" + R + "times10^{8}$-step loop, so four tasks on four cores is the interesting",
           " point.")
    write("concurrency.tex", table("tab:concurrency", " ".join(cap), "@{}lrrrr@{}", head, body))

def comptime():
    d = {}
    for r in load("comptime-fib.tsv"):
        d[(r["bench"], r["lang"], r["K"])] = r
    body = []
    for K in ["1000", "10000", "100000", "1000000"]:
        e = d[("fib", "extc", K)]
        c = d[("fib", "cpp-constexpr", K)]
        z = d.get(("fib", "zig-comptime", K))
        body.append(row("{:,}".format(int(K)).replace(",", "{,}"), fnum(e["ms"]), fnum(c["ms"]),
                        fnum(z["ms"]) if z else "--"))
    cold = d[("fib-cache", "extc", "1000000")]["ms"]
    warm = d[("fib-cache", "extc-warm", "1000000")]["ms"]
    head = [row("$k$", "extC", "g++ " + R + "texttt{constexpr}", "Zig " + R + "texttt{comptime}")]
    cap = ("Build-time evaluation of $k$ independent Fibonacci numbers (fast doubling, 64-bit;",
           " the same kernel in all three languages), build wall clock in milliseconds, including the",
           " native compile.  A warm extC cache builds the $k=10^6$ case in " + warm + R + ",ms instead of",
           " " + cold + R + ",ms, and both builds emit byte-identical C.")
    write("comptimefib.tex", table("tab:comptimefib", " ".join(cap), "@{}lrrr@{}", head, body, wide=False))

    t = {r["variant"]: r for r in load("comptime-table.tsv")}
    body2 = []
    for name, label in [("extc-comptime", "extC " + R + "texttt{@comptime}, cold cache"),
                        ("extc-warm", "extC, cache hit"),
                        ("cpp-constexpr", "g++ " + R + "texttt{constexpr}"),
                        ("zig-comptime", "Zig " + R + "texttt{comptime}"),
                        ("extc-runtime", "extC, table filled at run time")]:
        r = t[name]
        body2.append(row(label, fnum(r["build_ms"], 0), fnum(int(r["bytes"]) / 1024.0, 0),
                         "--" if float(r["run_ms"]) == 0 else fnum(r["run_ms"], 0)))
    head2 = [row("build of a $10^6$-entry table", "build (ms)", "artifact (KiB)", "startup (ms)")]
    cap2 = ("One million 32-bit entries (4" + R + ",MiB of static data) produced at build time; the three",
            " producing languages emit the same 4" + R + ",MB read-only image, every row prints the same",
            " checksum, and the last row computes the table on each start instead.")
    write("comptimetable.tex", table("tab:comptimetable", " ".join(cap2), "@{}lrrr@{}", head2, body2))

def contracts():
    body = []
    for r in load("contracts.tsv"):
        flag = r["flags"].replace("_", R + "_").replace("#", R + "#")
        msg = "the live-page summary is too small for a block that big" if r["message"] else ""
        body.append(row(R + "texttt{" + flag + "}", r["status"], R + "texttt{" + msg + "}" if msg else ""))
    head = [row("generated-C flag", "build", "first error")]
    cap = ("The runtime constants are compile-time contracts: the same generated C is compiled",
           " with each override, and the runtime refuses a value that would break its invariant",
           " instead of silently accepting a slower configuration.")
    write("contracts.tex", table("tab:contracts", " ".join(cap), "@{}lll@{}", head, body))

def main():
    concurrency()
    comptime()
    contracts()

if __name__ == "__main__":
    main()
