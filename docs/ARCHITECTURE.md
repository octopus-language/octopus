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
[ Octopus IR ]      src/ir/                   (typed CFG SSA IR, verifier, -O1 / -O2 passes)
   │
   ▼
[ Native Backend ]  src/backend/              (linear-scan regalloc, x86-64 Win64 / SysV)
```

### Source Layout
---
**`src/common/`** | Shared arena allocator (`OcArena`), string views/buffers (`OcStr`/`OcStrBuf`), source loader (`OcSourceFile`), diagnostics (`OcDiagEngine`), and threading.\
**`src/frontend/`** | Lexer, token definitions, arena AST, parser, and multi-file module loader.\
**`src/sema/`** | Type system, scoped symbol tables, flow-sensitive narrowing, aliasing/escape analysis, and `--audit-unsafe`.\
**`src/ir/`** | Typed SSA IR with block parameters, verifier, AST lowerer, and optimization passes (`mem2reg`, constant folding, DCE, CFG simplify, SCCP, value-range check elision).\
**`src/backend/`** | Win64 and System V AMD64 ABI definitions, linear-scan register allocator, x86-64 assembly emitter, and native assembler/linker driver.\
**`std/`** | Core standard library written in Octopus (`io`, `mem`, `str`, `vec`, `fmt`).\
**`tests/`** | Unit and native end-to-end test suites run via CTest.

### CLI Flags
---
**`-o <path>`** | Output binary path (or `.s` path with `-S`).\
**`-I <dir>`** | Add a module import search directory (repeatable).\
**`-O0` / `-O1` / `-O2`** | Optimization level (default: `-O0`).\
**`-S`** | Emit x86-64 assembly without linking.\
**`--target <abi>`** | Target ABI: `win64` or `sysv` (default: host).\
**`--check`** | Type-check and verify IR without emitting code.\
**`--audit-unsafe`** | Report every `unsafe` block and `extern` FFI boundary across all loaded modules.\
**`--dump-tokens` / `--dump-ast` / `--dump-ir` / `--dump-asm`** | Inspect compiler stages.

### C Conventions
---
**Standard** | Strict ISO C11 (`-std=c11`, `CMAKE_C_EXTENSIONS OFF`).\
**Warnings** | `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes -Wmissing-prototypes -Wundef`.\
**Naming** | `oc_` for functions, `Oc` for types, `OC_` for macros.\
**Ownership** | Allocations live in an `OcArena` or explicit `*_init` / `*_free` pairs.
