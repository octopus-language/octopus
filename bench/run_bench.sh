#!/usr/bin/env sh
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
OC="${OC:-$ROOT/build/release/oc}"
if [ ! -x "$OC" ]; then
    OC="$ROOT/build/debug/oc"
fi

OUT_DIR="$ROOT/build/bench"
mkdir -p "$OUT_DIR"

printf "%-12s %-12s %8s\n" "Benchmark" "Compiler" "Exit"
printf "%s\n" "------------------------------------"

for name in fib sum_slice collatz; do
    oct_src="$ROOT/bench/$name.oct"
    c_src="$ROOT/bench/$name.c"

    for opt in -O0 -O1 -O2; do
        bin="$OUT_DIR/${name}_oc_${opt}"
        "$OC" "$opt" "$oct_src" -o "$bin"
        set +e
        "$bin"
        code=$?
        set -e
        printf "%-12s %-12s %8d\n" "$name" "oc $opt" "$code"
    done

    if command -v gcc >/dev/null 2>&1; then
        bin="$OUT_DIR/${name}_gcc_O2"
        gcc -O2 "$c_src" -o "$bin"
        set +e
        "$bin"
        code=$?
        set -e
        printf "%-12s %-12s %8d\n" "$name" "gcc -O2" "$code"
    fi

    if command -v clang >/dev/null 2>&1; then
        bin="$OUT_DIR/${name}_clang_O2"
        clang -O2 "$c_src" -o "$bin"
        set +e
        "$bin"
        code=$?
        set -e
        printf "%-12s %-12s %8d\n" "$name" "clang -O2" "$code"
    fi
done
