#!/usr/bin/env python3
"""Turn a recorded game database into one position per line, in the probe's input format.

Each output line is a position count followed by triples (x, y, colour); the probe reads one
line per search, so the file also fixes how many searches a run performs.
"""
import argparse, json


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("jsonl", help="recorded positions, one JSON object per line")
    ap.add_argument("-n", "--positions", type=int, default=300)
    ap.add_argument("-o", "--output", default="-")
    args = ap.parse_args()

    taken = []
    with open(args.jsonl) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            rec = json.loads(line)
            if "stones" not in rec:
                continue
            taken.append(rec)
            if len(taken) >= args.positions:
                break
    if len(taken) < args.positions:
        raise SystemExit("only %d positions in %s" % (len(taken), args.jsonl))

    out = []
    for rec in taken:
        toks = [str(len(rec["stones"]))]
        for x, y, colour in rec["stones"]:
            toks += [str(x), str(y), str(colour)]
        out.append(" ".join(toks))
    text = "\n".join(out) + "\n"
    if args.output == "-":
        import sys
        sys.stdout.write(text)
    else:
        with open(args.output, "w") as f:
            f.write(text)


if __name__ == "__main__":
    main()
