#!/usr/bin/env python3
"""Differential fuzzing driver: compares Octopus (-O0, -O1) against a C reference."""

import argparse
import collections
from concurrent.futures import ThreadPoolExecutor
import os
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_full  # noqa: E402


def compile_and_run(oc_bin, root_dir, lv, src, exe):
    """Builds `src` with Octopus at `lv` and runs it: the result string to compare."""
    comp = subprocess.run([oc_bin, lv, "-I", root_dir, src, "-o", exe],
                          capture_output=True, text=True, timeout=120)
    if comp.returncode != 0:
        return "COMPILE_FAIL: " + (comp.stderr or comp.stdout)[:300]
    try:
        proc = subprocess.run([exe], capture_output=True, text=True, timeout=20)
        result = f"rc={proc.returncode}\n{proc.stdout}"
    except subprocess.TimeoutExpired:
        result = "TIMEOUT"
    try:
        os.remove(exe)
    except OSError:
        pass
    return result


def format_and_run(oc_bin, root_dir, lv, src, fsrc, exe):
    """`oc fmt` round trip: the formatted program must not change under a second `oc fmt`,
    and must behave like the original (built at `lv`)."""
    r1 = subprocess.run([oc_bin, "fmt", "--stdout", src], capture_output=True, timeout=60)
    if r1.returncode != 0:
        return "FMT_FAIL: " + r1.stderr.decode("utf-8", "replace")[:300]
    with open(fsrc, "wb") as f:
        f.write(r1.stdout)
    r2 = subprocess.run([oc_bin, "fmt", "--stdout", fsrc], capture_output=True, timeout=60)
    if r2.returncode != 0 or r2.stdout != r1.stdout:
        return "FMT_NOT_IDEMPOTENT"
    return compile_and_run(oc_bin, root_dir, lv, fsrc, exe)


def run_seed(seed, oc_bin, oc2_bin, root_dir, workdir, levels, cc_bin, exe_ext, keep_bad,
             check_fmt):
    src = os.path.join(workdir, f"s{seed}.oct")
    csrc = os.path.join(workdir, f"s{seed}.c")
    o_code, c_code = gen_full.G(seed).program()
    with open(src, "w", encoding="utf-8") as f:
        f.write(o_code)
    with open(csrc, "w", encoding="utf-8") as f:
        f.write(c_code)

    res = {}
    cexe = os.path.join(workdir, f"s{seed}_c{exe_ext}")
    # -frounding-math stops the C compiler from folding float expressions in ways that drop
    # the sign of a zero (gcc rewrites `-1 / (-x - -0.0)` and gets +Inf for x == 0)
    cc = subprocess.run([cc_bin, "-O0", "-fwrapv", "-frounding-math", csrc, "-o", cexe],
                        capture_output=True, text=True)
    if cc.returncode == 0:
        cr = subprocess.run([cexe], capture_output=True, text=True, timeout=20)
        res["C"] = f"rc={cr.returncode}\n{cr.stdout}"
        try:
            os.remove(cexe)
        except OSError:
            pass
    else:
        res["C"] = "COMPILE_FAIL: " + cc.stderr[:300]

    for lv in levels:
        exe = os.path.join(workdir, f"s{seed}{lv}{exe_ext}")
        res[lv] = compile_and_run(oc_bin, root_dir, lv, src, exe)

    if oc2_bin is not None:
        for lv in levels:
            exe = os.path.join(workdir, f"s{seed}_oc2{lv}{exe_ext}")
            res["oc2" + lv] = compile_and_run(oc2_bin, root_dir, lv, src, exe)

    fsrc = os.path.join(workdir, f"s{seed}_fmt.oct")
    if check_fmt:
        lv = levels[0] if levels else "-O0"
        exe = os.path.join(workdir, f"s{seed}_fmt{exe_ext}")
        res["fmt" + lv] = format_and_run(oc_bin, root_dir, lv, src, fsrc, exe)

    vals = set(res.values())
    ok = len(vals) == 1 and not next(iter(vals)).startswith(("COMPILE_FAIL", "TIMEOUT", "FMT_"))
    if ok or not keep_bad:
        for p in (src, csrc, fsrc):
            try:
                os.remove(p)
            except OSError:
                pass
    return None if ok else (seed, res)


def main():
    ap = argparse.ArgumentParser(description="Run differential fuzzing against C reference")
    ap.add_argument("oc", help="Path to oc compiler executable")
    ap.add_argument("root", help="Repository root containing std/")
    ap.add_argument("start", type=int, help="First seed")
    ap.add_argument("count", type=int, help="Number of seeds to run")
    ap.add_argument("--oc2", default=None,
                    help="Optional second oc compiler for three-way comparison (C, oc, oc2)")
    ap.add_argument("--levels", default="-O0,-O1",
                    help="Comma-separated optimization flags (default: -O0,-O1)")
    ap.add_argument("--cc", default=os.environ.get("CC", "gcc"),
                    help="C compiler for the reference oracle (default: gcc)")
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4),
                    help="Parallel worker count")
    ap.add_argument("--workdir", default=None,
                    help="Directory for temporary files (default: temp dir, removed on exit)")
    ap.add_argument("--fmt", action="store_true",
                    help="Also run each program through `oc fmt`: the result must not change "
                         "under a second `oc fmt` and must behave the same")
    ap.add_argument("-v", "--verbose", action="store_true",
                    help="Print full mismatch details")
    args = ap.parse_args()

    levels = [lv.strip() for lv in args.levels.split(",") if lv.strip()]
    exe_ext = ".exe" if sys.platform == "win32" else ""
    oc_bin = os.path.abspath(args.oc)
    oc2_bin = os.path.abspath(args.oc2) if args.oc2 else None
    root_dir = os.path.abspath(args.root)

    tmp_ctx = None
    if args.workdir is None:
        tmp_ctx = tempfile.TemporaryDirectory(prefix="oc_fuzz_")
        workdir = tmp_ctx.name
        keep_bad = False
    else:
        workdir = os.path.abspath(args.workdir)
        os.makedirs(workdir, exist_ok=True)
        keep_bad = True

    try:
        seeds = range(args.start, args.start + args.count)
        with ThreadPoolExecutor(max_workers=args.jobs) as ex:
            bad = [r for r in ex.map(
                lambda s: run_seed(s, oc_bin, oc2_bin, root_dir, workdir, levels, args.cc, exe_ext,
                                   keep_bad, args.fmt),
                seeds,
            ) if r is not None]

        cat = collections.Counter()
        for seed, res in bad:
            ks = list(res)
            for a, b in zip(ks, ks[1:]):
                if res[a] != res[b]:
                    cat[f"{a}!={b}"] += 1
            for lv, v in res.items():
                if v.startswith(("COMPILE_FAIL", "TIMEOUT", "FMT_")):
                    cat[f"{lv}:{v[:60]}"] += 1

        if args.verbose or bad:
            for seed, res in bad[:20]:
                print(f"=== seed {seed}")
                for lv, v in res.items():
                    print(f"  {lv}: {v[:240]!r}")
        if cat:
            print("summary:", dict(cat))
        print(f"{len(bad)} / {args.count} mismatching (seeds {args.start}..{args.start + args.count - 1})")
        if bad:
            sys.exit(1)
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


if __name__ == "__main__":
    main()
