# Octopus Compiler Architecture

See [SPEC.md](SPEC.md) for the v0.1 language specification and grammar.

## Pipeline Overview

```
Source (.oct)
   │
   ▼
[ Source Loader ]   src/common/fs.*       (UTF-8 bytes + line/column index)
   │
   ▼
[ Lexer ]           src/frontend/         (zero-copy OcStr tokens)
   │
   ▼
[ Parser & AST ]    src/frontend/         (arena-allocated AST)
   │
   ▼
[ Semantic / Safe ] src/sema/             (type checking & safety analysis)
   │
   ▼
[ Octopus IR ]      src/ir/               (typed CFG IR + verifier)
   │
   ▼
[ Native Backend ]  src/backend/          (native PE .exe / ELF codegen)
```

All stages share `src/common/`:
- **`common.h`** — Portable C11 helpers, overflow-safe alignment math, internal assertion macros.
- **`arena.{h,c}`** — Linked-block bump allocator (`OcArena`). Compiler data structures (AST nodes, types, IR blocks, diagnostic messages) live in arenas for fast allocation and leak-free bulk teardown.
- **`str.{h,c}`** — Non-owning `OcStr` views (for zero-copy token slices and FNV-1a hashing) and owned `OcStrBuf` builders.
- **`fs.{h,c}`** — Safe `OcSourceFile` loading from disk or memory, with binary-searched byte-offset-to-`line:col` mapping.
- **`diag.{h,c}`** — Structured `OcDiagEngine` supporting `note`, `warning`, and `error` messages with `OcSpan` source snippets and `^~~~` underlines.

## C Implementation Conventions

- **Standard**: Strict ISO C11 (`-std=c11`, `CMAKE_C_EXTENSIONS OFF`).
- **Warnings**: `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes -Wmissing-prototypes -Wundef`.
- **Prefixing**: Public symbols use `oc_` (functions) and `Oc` (types); macros use `OC_`.
- **Ownership**: Every allocation has an obvious owner (usually an `OcArena` or an explicit `*_init` / `*_free` pair).
- **Testing**: Every compiler subsystem ships with unit tests in `tests/` run via CTest.
