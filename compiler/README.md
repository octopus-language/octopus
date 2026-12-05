## The Octopus Compiler, in Octopus

`compiler/` holds the Octopus compiler written in Octopus, ported module by module from the C compiler in [`src/`](../src). See [ARCHITECTURE.md](../docs/ARCHITECTURE.md) for the pipeline both compilers share.

The C `oc` builds and checks the port until the two compilers reach a fixed point. After that, C is dropped: `src/` is frozen at a tag as the root of the bootstrap chain, and each release of `compiler/` is built by the release before it.

### Goals
---
**Identical output** | Tokens, syntax trees, module graphs, types, IR, assembly, diagnostics and object bytes match the C `oc` on the whole corpus. That comparison is the test for every phase.\
**Freer internals** | Data layout, algorithms and module boundaries may differ from `src/` where it makes the compiler faster, safer or more capable.\
**Fast** | Hot paths are tuned and measured against the C `oc`: `--dump-tokens` on a 100k-line file takes 141 ms with the self-built compiler against 264 ms with a C release build.

> [!NOTE]
> Output changes that are intended are listed in [`tests/selfhost/allow.txt`](../tests/selfhost/allow.txt) with a reason, and are only switched on after the fixed point.

### Bootstrapping
---
**Until Fixed Point** | The C `oc` must always build `compiler/`, so `compiler/` and the std modules it imports only use language features the C compiler supports (`selfhost.check.*` enforces this). Only bug fixes land in `src/`, plus std additions and the dump flags the comparison needs.\
**After Fixed Point** | `src/` is no longer maintained. Each release of `compiler/` is built by the previous release, so a new language feature can be used in `compiler/` one release after it lands. Building from only a C compiler stays possible: build the tagged C `oc`, then each release in turn.\
**Names** | The *bootstrap compiler* is the C `oc`. The *self-built compiler* (`oc-self`) is built by it, and the *rebuilt compiler* is built by the self-built one.

### Layout
---
**`common/`** | Mirrors `src/common/`: source files and spans, diagnostics, typed id stores, text helpers.\
**`frontend/`** | Mirrors `src/frontend/`: tokens, lexer, syntax tree and its dump, parser, module loader.\
**`sema/`** | Mirrors `src/sema/`: types, symbols, type checking, generics, interfaces, `comptime`, safety analysis.\
**`ir/`** | Mirrors `src/ir/`: optimization levels for now; SSA IR, lowering, verifier and optimizer.\
**`backend/`** | Mirrors `src/backend/`: targets and link checks for now; code generation, register allocation, objects and linking.\
**`tools/`** | Mirrors `src/tools/`: `oc test`, `oc fmt`.\
**`main.oct`, `cli.oct`** | Mirror `src/main.c`: the driver, and option parsing with the usage text.\
**`version.oct`** | The version `--version` prints; configuring fails if it differs from the project version in `CMakeLists.txt`.\
**`tests/`** | Unit tests, mirroring the tree above: `tests/common/source_test.oct` tests `common/source.oct`.

### Conventions
---
**Index handles** | Trees and tables live in `Vec[T]` stores and refer to each other by typed `u32` ids (`struct ExprId { v: u32 }`), not by pointers.\
**Text** | Source text is borrowed as `str` slices of the loaded file. Owned text goes into one shared `ByteBuf` per table, with entries holding `(start, len)`.\
**Ownership** | Every struct that owns a `Vec`, `ByteBuf` or `HashMap` has `fn deinit(take self)`; callers use `defer x.deinit()` or `with`.\
**Borrows** | A borrow taken with `let` lasts to the end of its block, so scope short-lived borrows in an inner `{ }` before moving or deinitializing the owner.\
**Errors** | `T ! E` for I/O and internal failures. Problems in the program being compiled are reported through the diagnostic engine.

### Building & Checking
---
```sh
cmake --build build/debug --target oc_self     # builds build/debug/oc-self with the C oc
ctest --test-dir build/debug -R selfhost        # type-checks every module, runs the unit tests and compares the repo's sources
oc test -I . compiler/tests/common/source_test.oct
oc fmt --check compiler
```

The full comparison runs over a corpus built from the test suite, the standard library, the examples, the benchmarks, the fuzzer and generated lexer and parser edge cases:

```sh
python tests/selfhost/make_corpus.py build/debug/oc_tests . build/corpus
python tests/selfhost/compare.py --ref build/debug/oc --new build/debug/oc-self \
    --mode ast --allow tests/selfhost/allow.txt -j 8 build/corpus
```

`--mode` takes `tokens`, `ast`, `modules`, `types`, `ir`, `asm`, `obj`, `run` or `cli`; the command exits with status 1 if any case differs.
