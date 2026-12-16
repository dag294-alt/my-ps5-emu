#!/usr/bin/env python3
"""claude_ref.py - fetch excerpts from Darnell's Metal/ARM reference folder for Claude.

Claude (chat side) has no filesystem access. This script is the bridge: Claude cites a
document by its ID (the file stem, e.g. wwdc2022-10102) or asks about a topic; the local
side runs this script and pastes the output back to Claude.

Usage:
  python3 scripts/claude_ref.py list
  python3 scripts/claude_ref.py show <ID> [--start N] [--count N]
  python3 scripts/claude_ref.py grep <term> [--max-per-file N] [--max-total N]

Reference root: /Users/DAG294/Downloads/MetalARMProgrammingGuide (override: PS5_REF_ROOT).
Only .txt files are indexed (every PDF on the shelf has a .txt twin).
"""
import os, sys

ROOT = os.environ.get("PS5_REF_ROOT", "/Users/DAG294/Downloads/MetalARMProgrammingGuide")

def collect():
    out = {}
    for dirpath, _dirs, files in os.walk(ROOT):
        for name in sorted(files):
            if name.endswith(".txt"):
                rel = os.path.relpath(os.path.join(dirpath, name), ROOT)
                stem = name[:-4]
                key = stem if stem not in out else rel[:-4].replace(os.sep, "/")
                out[key] = rel
    return dict(sorted(out.items()))

def cmd_list(docs):
    print("Reference shelf: " + ROOT)
    print("ID\tPATH\tBYTES")
    for key, rel in docs.items():
        print("%s\t%s\t%d" % (key, rel, os.path.getsize(os.path.join(ROOT, rel))))

def cmd_show(docs, doc_id, start, count):
    if doc_id not in docs:
        print("Unknown ID: " + doc_id + " (run: claude_ref.py list)")
        return
    path = os.path.join(ROOT, docs[doc_id])
    print("=== %s (%s), lines %d-%d ===" % (doc_id, docs[doc_id], start, start + count - 1))
    with open(path, errors="replace") as f:
        for i, line in enumerate(f, 1):
            if i < start:
                continue
            if i >= start + count:
                break
            sys.stdout.write(line)

def cmd_grep(docs, term, max_per_file, max_total):
    needle = term.lower()
    total = 0
    print("=== grep '%s' across %d documents ===" % (term, len(docs)))
    for key, rel in docs.items():
        hits = 0
        path = os.path.join(ROOT, rel)
        try:
            f = open(path, errors="replace")
        except OSError:
            continue
        with f:
            for i, line in enumerate(f, 1):
                if needle in line.lower():
                    if hits == 0:
                        print("--- %s (%s) ---" % (key, rel))
                    print("%d: %s" % (i, line.rstrip()))
                    hits += 1
                    total += 1
                    if hits >= max_per_file or total >= max_total:
                        break
        if total >= max_total:
            print("... (total cap reached)")
            break
    print("=== %d hits ===" % total)

def main(argv):
    docs = collect()
    if len(argv) < 2 or argv[1] == "list":
        cmd_list(docs)
    elif argv[1] == "show" and len(argv) >= 3:
        start = int(argv[argv.index("--start") + 1]) if "--start" in argv else 1
        count = int(argv[argv.index("--count") + 1]) if "--count" in argv else 120
        cmd_show(docs, argv[2], start, count)
    elif argv[1] == "grep" and len(argv) >= 3:
        mpf = int(argv[argv.index("--max-per-file") + 1]) if "--max-per-file" in argv else 6
        mt = int(argv[argv.index("--max-total") + 1]) if "--max-total" in argv else 60
        cmd_grep(docs, argv[2], mpf, mt)
    else:
        print(__doc__)

if __name__ == "__main__":
    main(sys.argv)
