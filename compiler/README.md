# The Octopus compiler, in Octopus

This directory holds the Octopus compiler written in Octopus. It mirrors the C compiler in
[`src/`](../src) module by module and must produce the same output: the same tokens, syntax
tree, types, IR, assembly, diagnostics and object files. The C compiler stays the bootstrap:
`compiler/` must always build with the C `oc`, so it only uses language features the C
compiler supports.

## Layout

| Directory | Mirrors | Contents |
| --- | --- | --- |
| `common/` | `src/common/` | Source files and spans, diagnostics, small text helpers |
| `frontend/` | `src/frontend/` | Tokens, lexer, syntax tree, parser, module loader |
| `sema/` | `src/sema/` | Types, symbols, type checking, generics, interfaces, `comptime`, safety analysis |
| `ir/` | `src/ir/` | SSA IR, lowering, verifier, optimizer |
| `backend/` | `src/backend/` | x86-64 code generation, register allocation, object files, linking |
| `tools/` | `src/tools/` | `oc test`, `oc fmt` |
| `main.oct`, `cli.oct` | `src/main.c` | The command line: the driver, and option parsing with the usage text |
| `version.oct` | `CMakeLists.txt` | The version `--version` prints (configuring checks it matches the project's) |
| `tests/` | | Unit tests, mirroring the tree above: `tests/common/source_test.oct` tests `common/source.oct`. Run one with `oc test -I . compiler/tests/common/source_test.oct`. |

## Conventions

- **Trees and tables use index handles**: values live in `Vec[T]` stores and refer to each
  other by typed `u32` ids (`struct ExprId { v: u32 }`), not by pointers.
- **Text**: source text is borrowed as `str` slices of the loaded file. Owned text goes into
  one shared `ByteBuf` per table, with entries holding `(start, len)`.
- **Ownership**: every struct that owns a `Vec`, `ByteBuf` or `HashMap` has
  `fn deinit(take self)`; callers use `defer x.deinit()` or `with`. A borrow taken with
  `let` lasts to the end of its block, so scope short-lived borrows in an inner `{ }`.
- **Errors**: `T ! E` for I/O and internal failures. Problems in the program being compiled
  are reported through the diagnostic engine.

## Building and checking

```sh
cmake --build build/debug --target oc_self     # builds oc-self with the C oc
ctest --test-dir build/debug -R selfhost        # every module type-checks; the unit tests pass
oc fmt --check compiler                         # canonical formatting
```

[`tests/selfhost/`](../tests/selfhost) compares the two compilers' output over a corpus of
programs (`make_corpus.py` builds the corpus from the test suite, the standard library, the
examples, the benchmarks and the fuzzer). Output differences that are intended are listed in
`tests/selfhost/allow.txt`.
