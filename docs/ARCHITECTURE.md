## Architecture

Compiler pipeline and layout for `oc`. See [SPEC.md](SPEC.md) for the language specification and [STD.md](STD.md) for the standard library.

### Pipeline
---
```
Source (.oct)
   │
   ▼
[ Module Loader ]   src/frontend/loader.*     (recursive imports, cycle check, topo sort)
   │
   ▼
[ Lexer ]           src/frontend/lexer.*      (zero-copy OcStr tokens, parallel lexing)
   │
   ▼
[ Parser & AST ]    src/frontend/parser.*     (recursive descent + Pratt, arena AST)
   │
   ▼
[ Semantic / Safe ] src/sema/                 (type check, narrowing, escape & arena safety)
   │
   ▼
[ Octopus IR ]      src/ir/                   (typed CFG SSA IR, verifier, -O1 passes)
   │
   ▼
[ Native Backend ]  src/backend/              (graph-coloring regalloc, structured x86-64 machine IR, peephole, COFF/ELF objects, link via gcc/clang)
```

### Source Layout
---
**`src/common/`** | Shared arena allocator (`OcArena`), hash helpers and resizable hash maps/indices (`OcPtrMap`, `OcStrMap`, `OcHashIndex`), string views/buffers (`OcStr`/`OcStrBuf`), source loader (`OcSourceFile`), diagnostics (`OcDiagEngine`), and threading.\
**`src/frontend/`** | Lexer, token definitions, arena AST, parser, and multi-file module loader.\
**`src/sema/`** | Scoped analysis contexts (`OcSemaEnv` / `OcModCtx` / `OcFnCtx`), consolidated AST resolution side-tables (`OcExprRes` / `OcStmtRes` / `OcItemRes` in `OcSemaResult`), multi-pass driver (`sema.c`), diagnostics & `--audit-unsafe` (`sema_diag.c`), `--dump-types` (`sema_dump.c`), type system & nominal layout (`type.c`, `sema_types.c`), scoped symbol tables (`symtab.c`), Pass A type checking & flow-sensitive narrowing (`sema_narrow.c`, `sema_const.c`, `sema_call.c`, `sema_expr.c`, `sema_stmt.c`), Pass B post-typecheck safety analysis (`sema_safety.c`, `sema_borrow.c`: definite initialization, ownership/moves, borrows/loans, aliasing, and stack/yield escape analysis), `comptime` evaluator & type introspection (`comptime.c`), generics (`generics.c`), and interfaces (`interfaces.c`: impl lookup and coherence, bounds, object safety, `@derive`, and the built-in prelude of `Eq` / `Ord` / `Hash` / `Iterator`).\
**`src/ir/`** | Typed SSA IR with block parameters, verifier, AST lowerer (scalar constants are folded; an aggregate constant is built once in each function that reads it; interface calls become direct calls, or indirect calls through a `*dyn` pointer's vtable), and `-O1` passes: `mem2reg`, constant folding with the language's exact integer semantics (operations that would panic are left to the runtime check), algebraic simplification, wrapping-only strength reduction, DCE that keeps checks able to panic, and CFG simplification.\
**`src/backend/`** | Win64 and System V AMD64 ABIs, Chaitin-Briggs graph-coloring + coalescing regalloc, magic-multiply division reduction, x86-64 codegen with checked arithmetic and per-site panic stubs lowering into structured x86-64 Machine IR (`x64_mach.*`), structured peephole optimizer (`peephole.c`), vtables emitted as tables of 8-byte `jmp` thunks, Intel-syntax assembly formatter (`-S` / `--dump-asm`), and direct PE/COFF (`.obj`) & ELF64 (`.o`) object emission (`x64_obj.c`) straight from `OcMachModule` without text round-tripping. Executables are linked by invoking `gcc` or `clang` (whichever is found first), which also provides the C runtime.\
**`src/tools/`** | Native test runner (`oc test`) and source formatter (`oc fmt`: prints the AST back with every comment kept, then reparses its own output and refuses to write unless the syntax tree and the comments are unchanged).\
**`std/`** | Core standard library written in Octopus (`io`, `mem`, `str`, `vec`, `fmt`, `sort`).\
**`compiler/`** | The compiler written in Octopus, mirroring `src/` module by module and producing the same output; the C compiler builds it until the two reach a fixed point, after which C is frozen as the bootstrap root (see [compiler/README.md](../compiler/README.md)).\
**`tests/`** | Unit and native end-to-end suites run via CTest; `tests/selfhost/` builds the corpus used to compare the two compilers.

### CLI Flags & Subcommands
---
**`oc test [-I <dir>] [-O0|-O1] <file.oct>`** | Discover and run `@test` / `test_*` functions natively.\
**`oc fmt [--check|--stdout] <path>...`** | Rewrite `.oct` files in canonical style (directories are searched recursively; `-` formats standard input to standard output). `--check` lists unformatted files and exits with status 1 without writing.\
**`-o <path>`** | Output binary, object (`-c`), or assembly (`-S`) path.\
**`-I <dir>`** | Add a module import search directory (repeatable).\
**`-O0` / `-O1`** | Optimization level (default: `-O0`). Program behaviour, including every panic, is the same at both levels.\
**`-c`** | Emit a native object file (`.obj` / `.o`) without linking (no external tools needed).\
**`-S`** | Emit x86-64 assembly without linking.\
**`-g`** | Emit debug line information (`.file` / `.loc`).\
**`--target <abi>`** | Target ABI: `win64` or `sysv` (default: host).\
**`--check`** | Type-check and verify IR without emitting code.\
**`--audit-unsafe`** | Report every `unsafe` block and `extern` FFI boundary across all loaded modules.\
**`--dump-tokens` / `--dump-ast` / `--dump-modules` / `--dump-types` / `--dump-ir` / `--dump-asm`** | Inspect compiler stages. Each dump is complete and deterministic, so two builds of the compiler can be compared stage by stage: `--dump-ast` prints every syntax field with byte spans, `--dump-modules` prints the loaded module graph in topological order, and `--dump-types` prints every type and resolution type checking recorded (including generic instances, impls, vtables and error codes).

### C Conventions
---
**Standard** | Strict ISO C11 (`-std=c11`, `CMAKE_C_EXTENSIONS OFF`).\
**Warnings** | `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes -Wmissing-prototypes -Wundef`.\
**Naming** | `oc_` for functions, `Oc` for types, `OC_` for macros.\
**Ownership** | Allocations live in an `OcArena` or explicit `*_init` / `*_free` pairs.\
**Sanitizers** | `cmake -DOC_SANITIZE=ON` builds the compiler and tests with AddressSanitizer + UndefinedBehaviorSanitizer (GCC/Clang), `/fsanitize=address` (MSVC), or trapping UBSan on MinGW, where ASan is unavailable.
