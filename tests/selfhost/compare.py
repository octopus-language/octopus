#!/usr/bin/env python3
"""Compares two Octopus compilers' output, case by case: the dumps, the diagnostics and exit
codes, object file bytes, or the behaviour of the built programs.

    compare.py --ref <oc> --new <oc> --mode tokens|ast|modules|types|ir|asm|obj|run|cli [-O0|-O1]
               [--allow allow.txt] [--repo <dir>] [-j N] <file-or-dir>...

A directory holding an `origin.txt` is one case (a program from the corpus, see
make_corpus.py): only the file named on its `entry:` line is compiled. Elsewhere every `.oct`
file is a case. Each case is compiled from its own directory with `-I <repo>`, so `std`
resolves. Cases are named by their path relative to the argument they were found under; an
`--allow` file lists intended differences as `<case> <mode> <reason>` lines (`*` matches any
mode, `#` starts a comment).

In `cli` mode the arguments are text files of command lines instead: each line (`#` starts a
comment) is one case, split like a POSIX shell would and run as `<oc> <arguments>` from the
repository root, without `-O` or `-I`. Cases are named `<file>:<line>`.

Text output is compared after turning CRLF into LF; nothing else is normalized. Exits 1 if any
case differs (a timeout counts as a difference).
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
import shlex
import shutil
import subprocess
import sys
import tempfile

TIMEOUT = 120
CONTEXT = 3
DUMP_FLAGS = {
    "tokens": "--dump-tokens",
    "ast": "--dump-ast",
    "modules": "--dump-modules",
    "types": "--dump-types",
    "ir": "--dump-ir",
    "asm": "--dump-asm",
}
EXE_SUFFIX = ".exe" if os.name == "nt" else ""


class Case:
    def __init__(self, name, cwd, entry, argv=None):
        self.name = name    # path relative to the argument it came from, '/'-separated
        self.cwd = cwd      # directory to compile in
        self.entry = entry  # file to compile, relative to cwd
        self.argv = argv    # `cli` mode: the whole argument list


def collect_cli(path, repo):
    """The command lines in a `cli` case file."""
    cases = []
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            if line and not line.startswith("#"):
                cases.append(Case(f"{os.path.basename(path)}:{n}", repo, None, shlex.split(line)))
    return cases


def read_entry(origin_path):
    with open(origin_path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("entry:"):
                return line[len("entry:"):].strip()
    return None


def collect(arg):
    """The cases under one command-line argument, in sorted order."""
    arg = os.path.abspath(arg)
    if os.path.isfile(arg):
        return [Case(os.path.basename(arg), os.path.dirname(arg), os.path.basename(arg))]
    cases = []
    for dirpath, dirnames, filenames in os.walk(arg):
        dirnames.sort()
        rel = os.path.relpath(dirpath, arg).replace(os.sep, "/")
        if "origin.txt" in filenames:
            entry = read_entry(os.path.join(dirpath, "origin.txt"))
            if entry is not None:
                cases.append(Case(rel, dirpath, entry))
            dirnames[:] = []  # the other files are the entry's modules
            continue
        for name in sorted(filenames):
            if name.endswith(".oct"):
                cases.append(Case(name if rel == "." else rel + "/" + name, dirpath, name))
    return cases


def load_allow(path):
    allowed = set()
    if path is None:
        return allowed
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split(None, 2)
            if len(parts) < 2:
                sys.exit(f"compare.py: bad line in {path}: {line}")
            allowed.add((parts[0], parts[1]))
    return allowed


def text(data):
    return data.decode("utf-8", "replace").replace("\r\n", "\n")


def run(cmd, cwd, timeout=TIMEOUT):
    """(exit code, stdout, stderr) of `cmd`, or None on timeout."""
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None
    return (p.returncode, text(p.stdout), text(p.stderr))


def outcome(oc, case, args, work):
    """What one compiler does with a case: a list of (label, value) pairs to compare."""
    mode = args.mode
    if mode == "cli":
        r = run([oc] + case.argv, case.cwd, args.timeout)
        return [("timeout", True)] if r is None else results("", r)
    base = [oc, args.opt, "-I", args.repo]
    if mode in DUMP_FLAGS:
        r = run(base + [DUMP_FLAGS[mode], case.entry], case.cwd, args.timeout)
        return [("timeout", True)] if r is None else results("", r)

    out_path = os.path.join(work, "out.obj" if mode == "obj" else "prog" + EXE_SUFFIX)
    if os.path.exists(out_path):
        os.remove(out_path)
    flags = ["-c"] if mode == "obj" else []
    r = run(base + flags + [case.entry, "-o", out_path], case.cwd, args.timeout)
    if r is None:
        return [("timeout", True)]
    res = results("compile ", r)
    if r[0] != 0 or not os.path.exists(out_path):
        return res
    if mode == "obj":
        with open(out_path, "rb") as f:
            res.append(("object bytes", f.read()))
        return res
    r = run([out_path], case.cwd, args.timeout)
    if r is None:
        return res + [("run timeout", True)]
    return res + results("run ", r)


def results(prefix, r):
    return [(prefix + "exit code", r[0]), (prefix + "stdout", r[1]), (prefix + "stderr", r[2])]


def first_difference(a, b):
    """A short report of where two values first differ."""
    if isinstance(a, bytes) and isinstance(b, bytes):
        n = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
        return [f"    first difference at byte {n} (sizes {len(a)} and {len(b)})"]
    if not isinstance(a, str) or not isinstance(b, str):
        return [f"    ref: {a!r}", f"    new: {b!r}"]
    la, lb = a.split("\n"), b.split("\n")
    n = next((i for i in range(min(len(la), len(lb))) if la[i] != lb[i]), min(len(la), len(lb)))
    lines = [f"    first difference at line {n + 1}"]
    for side, ls in (("ref", la), ("new", lb)):
        lo = max(0, n - CONTEXT)
        for i in range(lo, min(len(ls), n + CONTEXT + 1)):
            mark = ">" if i == n else " "
            lines.append(f"    {side} {mark}{i + 1:5} | {ls[i]}")
    return lines


def compare_case(case, args):
    """None if both compilers agree, else the report lines."""
    work = tempfile.mkdtemp(prefix="oc-compare-")
    try:
        # Both compilers write to the same output path, so messages naming it still match
        ref = outcome(args.ref, case, args, work)
        new = outcome(args.new, case, args, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if ref == new:
        return None
    report = [f"MISMATCH {case.name} ({args.mode} {args.opt})"]
    ref_d, new_d = dict(ref), dict(new)
    for label in list(dict.fromkeys([k for k, _ in ref] + [k for k, _ in new])):
        a, b = ref_d.get(label, "<missing>"), new_d.get(label, "<missing>")
        if a != b:
            report.append(f"  {label} differs:")
            report.extend(first_difference(a, b))
    return report


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description="Compare two Octopus compilers' output.")
    ap.add_argument("--ref", required=True, help="the reference compiler")
    ap.add_argument("--new", required=True, help="the compiler under test")
    ap.add_argument("--mode", required=True, choices=sorted(DUMP_FLAGS) + ["obj", "run", "cli"])
    ap.add_argument("-O0", dest="opt", action="store_const", const="-O0", default="-O0")
    ap.add_argument("-O1", dest="opt", action="store_const", const="-O1")
    ap.add_argument("--allow", help="file of intended differences")
    ap.add_argument("--repo", default=os.path.normpath(os.path.join(here, "..", "..")),
                    help="directory passed as -I (default: this repository)")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 1, help="parallel cases")
    ap.add_argument("--timeout", type=int, default=TIMEOUT, help="per-process timeout in seconds")
    ap.add_argument("paths", nargs="+")
    args = ap.parse_args()
    args.ref = os.path.abspath(args.ref)
    args.new = os.path.abspath(args.new)
    args.repo = os.path.abspath(args.repo)

    allowed = load_allow(args.allow)
    cases = []
    for p in args.paths:
        if not os.path.exists(p):
            sys.exit(f"compare.py: no such file or directory: {p}")
        cases.extend(collect_cli(p, args.repo) if args.mode == "cli" else collect(p))
    skipped = [c for c in cases if (c.name, args.mode) in allowed or (c.name, "*") in allowed]
    todo = [c for c in cases if c not in skipped]

    with ThreadPoolExecutor(max_workers=max(1, args.j)) as pool:
        reports = list(pool.map(lambda c: compare_case(c, args), todo))
    mismatches = 0
    for report in reports:
        if report is not None:
            mismatches += 1
            print("\n".join(report))
    extra = f" ({len(skipped)} allowed)" if skipped else ""
    print(f"{len(todo)} files, {mismatches} mismatches{extra}")
    return 1 if mismatches else 0


if __name__ == "__main__":
    sys.exit(main())
