#!/usr/bin/env python3
"""Builds the comparison corpus: every program the test suite compiles, the standard
library, the examples, the benchmarks and a fixed set of fuzzer programs, as plain `.oct`
files in one directory tree.

    make_corpus.py <oc_tests> <repo> <out_dir> [--fuzz N]

<out_dir>/tests/   from running <oc_tests> with OC_CORPUS_DIR set (see tests/corpus.c):
                   one directory per program, with an `origin.txt` naming its entry file
<out_dir>/std/, examples/, bench/   copies of the repository's .oct files
<out_dir>/fuzz/    fuzz-<seed>.oct for seeds 1..N (default 100)

Compile any of them with `-I <repo>` so `std` resolves. The output directory is replaced.
"""

import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "fuzz"))
import gen_full  # noqa: E402


def copy_tree_oct(src, dst):
    count = 0
    for dirpath, dirnames, filenames in os.walk(src):
        dirnames[:] = sorted(d for d in dirnames if not d.startswith("."))
        for name in sorted(filenames):
            if not name.endswith(".oct"):
                continue
            rel = os.path.relpath(os.path.join(dirpath, name), src)
            target = os.path.join(dst, rel)
            os.makedirs(os.path.dirname(target), exist_ok=True)
            shutil.copyfile(os.path.join(dirpath, name), target)
            count += 1
    return count


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("oc_tests", help="path to the oc_tests executable")
    ap.add_argument("repo", help="repository root (holds std/)")
    ap.add_argument("out_dir", help="directory to create (replaced if it exists)")
    ap.add_argument("--fuzz", type=int, default=100, help="number of fuzzer programs (seeds 1..N)")
    args = ap.parse_args()

    out = os.path.abspath(args.out_dir)
    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(out)

    # The test suite writes its programs while it runs; run it from a scratch directory,
    # since tests create temporary files in the working directory.
    tests_dir = os.path.join(out, "tests")
    work = os.path.join(out, ".work")
    os.makedirs(work)
    env = dict(os.environ, OC_CORPUS_DIR=tests_dir)
    proc = subprocess.run([os.path.abspath(args.oc_tests)], cwd=work, env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          errors="replace")
    shutil.rmtree(work, ignore_errors=True)
    summary = [line for line in proc.stdout.splitlines() if line.startswith("Summary:")]
    print("oc_tests:", summary[-1] if summary else "no summary (exit %d)" % proc.returncode)

    copied = 0
    for sub in ("std", "examples", "bench"):
        copied += copy_tree_oct(os.path.join(args.repo, sub), os.path.join(out, sub))

    fuzz_dir = os.path.join(out, "fuzz")
    os.makedirs(fuzz_dir)
    for seed in range(1, args.fuzz + 1):
        o_code, _ = gen_full.G(seed).program()
        with open(os.path.join(fuzz_dir, "fuzz-%d.oct" % seed), "w", encoding="utf-8",
                  newline="\n") as f:
            f.write(o_code)

    progs = sum(1 for d in os.listdir(tests_dir) if d.startswith("prog-"))
    frags = sum(1 for d in os.listdir(tests_dir) if d.startswith("frag-"))
    print("corpus: %d test programs, %d fragments, %d repo files, %d fuzz programs -> %s"
          % (progs, frags, copied, args.fuzz, out))
    return 0 if proc.returncode == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
