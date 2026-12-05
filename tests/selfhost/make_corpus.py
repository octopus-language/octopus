#!/usr/bin/env python3
"""Builds the comparison corpus: every program the test suite compiles, the standard
library, the examples, the benchmarks and a fixed set of fuzzer programs, as plain `.oct`
files in one directory tree.

    make_corpus.py <oc_tests> <repo> <out_dir> [--fuzz N]

<out_dir>/tests/   from running <oc_tests> with OC_CORPUS_DIR set (see tests/corpus.c):
                   one directory per program, with an `origin.txt` naming its entry file
<out_dir>/std/, examples/, bench/   copies of the repository's .oct files
<out_dir>/fuzz/    fuzz-<seed>.oct for seeds 1..N (default 100)
<out_dir>/lex/     lexer edge cases (case-*.oct) and random byte soups (soup-*.oct, --lex N,
                   default 500) made of the bytes the lexer treats specially, NUL included
<out_dir>/parse/   parser edge cases: deep nesting (nest-*.oct) and token-level mutations of the
                   repository's sources (mut-*.oct, --parse N, default 1000)

Compile any of them with `-I <repo>` so `std` resolves. The output directory is replaced.
"""

import argparse
import os
import random
import re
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


# Inputs that reach every lexer error path
LEX_CASES = [
    b'"abc', b'"a\\qb"', b'"\\x4"', b'"\\x4g"', b'"\\u{110000}"', b'"\\u{D800}"', b'"\\u{}"',
    b'"\\u{1234567}"', b'"\\u12"', b'"\\u{12', b'"\\', b"'", b"''", b"'ab'", b"'\\n'", b"'\\q'",
    b"'\xc3\xa9'", b"'\xe2\x82", b"'a\n'", b'"a\r\nb"', b'0x', b'0xg', b'0b102', b'0o78', b'0x_',
    b'0x1_', b'1_', b'1._5', b'1.5_', b'1e', b'1e+', b'1e_', b'1e5_', b'1.2.3', b'0..10',
    b'42.abs()', b'123abc', b'1.5e3x', b'0X1F 0B11 0O17', b'/* open', b'/* a /* b */ c',
    b'/* a /* b */ c */ d', b'/// doc\n//// not doc\n// plain', b'///', b'a\x00b', b'\x00',
    b'\xef\xbb\xbffn', b'\xef\xbbfn', b'\x80\xff', b'$ # `', b'\r', b'\r\r\n\n',
    b'(\n)\n[\n]\n', b')))\n', b'\t\x0b\x0c x',
    b'a+%=b -%c *%d <<= >>= ..= .* => -> != == && || &= |= ^= %=',
    b'"\x00"', b"'\x00'", b'"unterminated\n', b'x /', b'x /=', b'\n\n\nfn\n\n', b'0', b'_',
    b'__a1', b'9' * 40, b'0b', b'0o', b'"\\u{0}"', b'"\\u{10FFFF}"', b"'\\u{1F600}'",
]
LEX_ALPHABET = [bytes([b]) for b in
                b'abcxeEfnuXBO019_ \t\r\n"\'\\/*{}()[].,:;?@~+-%&|^!=<>$\x00\x80\xc3\xa9#'] + [
    b'fn', b'let', b'0x', b'\\u{', b'/*', b'*/', b'//', b'///', b'..', b'1e', b'\\x', b'\r\n']


def write_lex(out, count):
    os.makedirs(out)
    for i, text in enumerate(LEX_CASES):
        with open(os.path.join(out, "case-%03d.oct" % i), "wb") as f:
            f.write(text)
    rng = random.Random(1)
    for i in range(count):
        soup = b"".join(rng.choice(LEX_ALPHABET) for _ in range(rng.randint(1, 120)))
        with open(os.path.join(out, "soup-%04d.oct" % i), "wb") as f:
            f.write(soup)


# Deeply nested inputs, around the parser's nesting limit (512)
def nest_cases():
    cases = []
    for n in (100, 511, 512, 513, 2000):
        cases.append("fn f() -> i32 { return %s1%s }\n" % ("(" * n, ")" * n))
        cases.append("fn f() { let x = %s1%s }\n" % ("[" * n, "]" * n))
        cases.append("fn f() %s %s\n" % ("{" * n, "}" * n))
        cases.append("fn f() -> i32 { return %s1 }\n" % ("-" * n))
        cases.append("fn f() { %s %s }\n" % ("if a {" * n, "}" * n))
        cases.append("fn f(x: %si32) {}\n" % ("*" * n))
        cases.append("fn f(x: %si32%s) {}\n" % ("A[" * n, "]" * n))
        cases.append("const X = %s1\n" % ("1 + " * n))
        cases.append("const X = %s\n" % ("(" * n))
    return cases


# Tokens the mutator inserts: the ones that open, close or end constructs
PARSE_INSERTS = ["(", ")", "[", "]", "{", "}", ",", ":", ";", "\n", ".", "..", "..=", "=", "=>",
                 "->", "!", "?", "*", "&", "|", "@", "fn", "let", "var", "const", "if", "else",
                 "match", "for", "while", "loop", "break", "continue", "return", "struct",
                 "enum", "error", "impl", "interface", "pub", "extern", "export", "catch",
                 "orelse", "as", "in", "x", "0", "1.5", "0.1.2", '"s"', "'c'", "_", "label:",
                 "/// doc\n", "comptime", "unsafe", "with", "defer", "assert", "mut", "self",
                 "take", "dyn", "union", "...", "<", ">", "+=", "unreachable", "sizeof"]
PARSE_TOKEN = re.compile(r'"(?:[^"\\\n]|\\.)*"|\'(?:[^\'\\\n]|\\.)*\'|//[^\n]*|\w+|\s+|\.\.=|'
                         r'\.\.|[-=]>|[^\w\s]')


def mutate(rng, toks):
    toks = list(toks)
    for _ in range(rng.randint(1, 4)):
        if not toks:
            break
        i = rng.randrange(len(toks))
        op = rng.randrange(5)
        if op == 0:
            del toks[i]
        elif op == 1:
            toks.insert(i, toks[i])
        elif op == 2 and i + 1 < len(toks):
            toks[i], toks[i + 1] = toks[i + 1], toks[i]
        elif op == 3:
            toks.insert(i, " " + rng.choice(PARSE_INSERTS) + " ")
        else:
            del toks[i:i + rng.randint(1, 40)]
    return toks


# Parser inputs: nesting cases and token-level mutations of the repository's sources
def write_parse(out, repo, count):
    os.makedirs(out)
    for i, text in enumerate(nest_cases()):
        with open(os.path.join(out, "nest-%03d.oct" % i), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    sources = []
    for sub in ("std", "examples", "bench", "compiler"):
        for dirpath, dirnames, filenames in os.walk(os.path.join(repo, sub)):
            dirnames.sort()
            for name in sorted(filenames):
                if name.endswith(".oct"):
                    with open(os.path.join(dirpath, name), encoding="utf-8") as f:
                        sources.append(f.read())
    rng = random.Random(2)
    for i in range(count):
        toks = PARSE_TOKEN.findall(rng.choice(sources))
        # A window of the file keeps each case small
        start = rng.randrange(max(1, len(toks) - 400))
        toks = mutate(rng, toks[start:start + rng.randint(20, 400)])
        with open(os.path.join(out, "mut-%04d.oct" % i), "w", encoding="utf-8", newline="\n") as f:
            f.write("".join(toks))
    return len(nest_cases()) + count


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("oc_tests", help="path to the oc_tests executable")
    ap.add_argument("repo", help="repository root (holds std/)")
    ap.add_argument("out_dir", help="directory to create (replaced if it exists)")
    ap.add_argument("--fuzz", type=int, default=100, help="number of fuzzer programs (seeds 1..N)")
    ap.add_argument("--lex", type=int, default=500, help="number of random lexer inputs")
    ap.add_argument("--parse", type=int, default=1000, help="number of mutated parser inputs")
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

    write_lex(os.path.join(out, "lex"), args.lex)
    parse_count = write_parse(os.path.join(out, "parse"), args.repo, args.parse)

    progs = sum(1 for d in os.listdir(tests_dir) if d.startswith("prog-"))
    frags = sum(1 for d in os.listdir(tests_dir) if d.startswith("frag-"))
    print("corpus: %d test programs, %d fragments, %d repo files, %d fuzz programs, "
          "%d lexer inputs, %d parser inputs -> %s"
          % (progs, frags, copied, args.fuzz, len(LEX_CASES) + args.lex, parse_count, out))
    return 0 if proc.returncode == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
