# Octopus Language Specification (v0.1)

Octopus (`.oct`) is a low-level, multipurpose systems programming language designed to be **fast**, **smart**, **defensive**, and **readable**. It combines approachable syntax with transparent memory layout, explicit control over allocation, strong compile-time safety checks, and native compilation to standalone executables (Windows PE `.exe` and Linux ELF).

---

## 1. Design Principles

1. **Readable by default, explicit at the edges** — Clear, low-noise syntax without hiding cost, memory layout, or control flow.
2. **Defensive without fighting the machine** — Immutability by default, definite initialization, non-null pointers, bounds-checked slices, explicit optionals and errors, and explicit `unsafe` blocks when raw hardware or FFI access is required.
3. **Zero hidden allocations or runtime** — No garbage collector, no hidden exceptions, and no implicit heap allocations. Memory management uses stack values, arenas/allocators, and `defer`.
4. **Direct C ABI interoperability** — Calling into OS APIs and C libraries requires no heavy glue layer.

---

## 2. Lexical Structure

Source files are UTF-8 encoded and use the `.oct` file extension.

### 2.1 Comments

```octopus
// Single-line comment

/// Documentation comment (attaches to the following declaration)

/* Multi-line block comment
   /* Block comments may be nested */
*/
```

### 2.2 Identifiers

Identifiers match `[A-Za-z_][A-Za-z0-9_]*` and are case-sensitive. A single underscore `_` is reserved as the discard placeholder.

### 2.3 Keywords

| Category | Keywords |
| --- | --- |
| Declarations | `fn`, `let`, `var`, `const`, `struct`, `enum`, `error`, `type`, `import`, `pub`, `extern` |
| Control Flow | `if`, `else`, `match`, `for`, `in`, `while`, `loop`, `break`, `continue`, `return`, `defer`, `errdefer` |
| Types & Values | `true`, `false`, `null`, `self`, `mut`, `as`, `try`, `catch`, `orelse`, `unsafe`, `sizeof`, `alignof` |
| Logical Words | `and`, `or`, `not` |

Built-in primitive type names (`i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `isize`, `usize`, `f32`, `f64`, `bool`, `str`, `void`, `noreturn`) are predeclared in the root scope.

### 2.4 Literals

- **Integers**: Decimal (`42`, `1_000_000`), hexadecimal (`0xFF`, `0xDEAD_BEEF`), binary (`0b1010_0101`), octal (`0o755`). Underscores `_` may separate digits for readability.
- **Floats**: `3.14`, `1.0e-5`, `6.022_140_76e23`.
- **Characters**: Single UTF-8 scalar value (`'a'`, `'\n'`, `'\x7F'`, `'\u{1F419}'`) of type `u32` (or `u8` for ASCII byte contexts).
- **Strings**: Double-quoted UTF-8 slices (`"hello\n"`) of type `str`. Supported escapes: `\n`, `\r`, `\t`, `\\`, `\"`, `\'`, `\0`, `\xHH`, `\u{...}`.
- **Booleans & Null**: `true`, `false`, `null`.

### 2.5 Semicolons & Newline Rules

Blocks use curly braces `{ ... }`. **Semicolons are optional**; newlines terminate statements cleanly:

1. Explicit `;` always terminates a statement (allowing multiple statements on one line).
2. Inside `( ... )` and `[ ... ]`, newlines are ignored as whitespace.
3. At statement level, a newline ends the current statement **unless** the line ends with an incomplete continuation token (such as a binary operator, `,`, `=`, `:`, `->`, `.`, `{`).
4. A new line starting with `.` continues member/method access on the previous expression:
   ```octopus
   let result = builder
       .push("hello")
       .finish()
   ```
5. A new line starting with `(`, `[`, `-`, `*`, or `&` starts a **new statement** (never silently merges with the previous line).

---

## 3. Type System

Octopus is **statically and strongly typed**. Local variable types may be inferred from their initializer, while function signatures and struct fields require explicit types.

### 3.1 Primitive Types

| Type | Description |
| --- | --- |
| `i8`, `i16`, `i32`, `i64` | Signed two's-complement integers |
| `u8`, `u16`, `u32`, `u64` | Unsigned integers |
| `isize`, `usize` | Pointer-sized signed / unsigned integers |
| `f32`, `f64` | IEEE 754 single / double precision floats |
| `bool` | Boolean (`true` or `false`, 1 byte) |
| `str` | Immutable UTF-8 string slice (`{ ptr: [*]u8, len: usize }`) |
| `void` | Unit type (zero size) |
| `noreturn` | Diverging type (e.g. `return`, `break`, panic/exit functions) |

Untyped numeric literals adapt to the expected numeric type if the value fits in range; otherwise they default to `i32` (integers) and `f64` (floats).

### 3.2 Compound & Systems Types

| Syntax | Meaning |
| --- | --- |
| `[N]T` | Fixed-size array of `N` elements of type `T` (value type, compile-time `N`) |
| `[]T` | Immutable bounds-checked slice (`ptr` + `len`) |
| `[]mut T` | Mutable bounds-checked slice (`ptr` + `len`) |
| `*T` | Non-null immutable pointer to a single `T` |
| `*mut T` | Non-null mutable pointer to a single `T` |
| `[*]T` | Multi-item immutable pointer (pointer arithmetic allowed in `unsafe`) |
| `[*]mut T` | Multi-item mutable pointer (pointer arithmetic allowed in `unsafe`) |
| `?T` | Optional type: either a value of type `T` or `null` |
| `T ! E` | Error union: either a value `T` or an error from error set `E` |
| `!T` | Error union with inferred/any error set |
| `fn(A, B) -> R` | Function pointer type |

> **Nullability rule**: `*T` and `*mut T` are guaranteed non-null in safe code. A nullable pointer is written explicitly as `?*T` or `?*mut T` (zero size overhead: uses the null pointer bit pattern).

### 3.3 Structs

```octopus
struct Vec2 {
    x: f32
    y: f32

    fn add(self, other: Vec2) -> Vec2 {
        return Vec2 { x: self.x + other.x, y: self.y + other.y }
    }

    fn scale(mut self, factor: f32) {
        self.x *= factor
        self.y *= factor
    }
}
```

- Fields are laid out predictably; `extern struct` guarantees exact C ABI layout.
- Layout attributes `@align(N)` and `@packed` give explicit cache-line and wire-format control.
- Methods live inside the `struct` body. `self` passes an immutable receiver; `mut self` takes a mutable pointer receiver (`*mut Self`).

### 3.4 Enums & Tagged Unions

```octopus
enum Color {
    Red
    Green
    Blue
}

enum Token {
    Eof
    Int(i64)
    Ident(str)
}
```

### 3.5 Error Sets

```octopus
error IoError {
    NotFound
    PermissionDenied
    UnexpectedEof
}
```

---

## 4. Declarations & Mutability

### 4.1 Bindings

- **`let`** — Immutable binding (cannot be reassigned; default choice):
  ```octopus
  let count = 10
  let limit: usize = 64
  ```
- **`var`** — Mutable binding:
  ```octopus
  var total: i32 = 0
  total += 5
  ```
- **`const`** — Compile-time constant:
  ```octopus
  const MAX_BUFFER: usize = 4096
  ```

All variables must be **definitely initialized** before being read. The compiler rejects reads of potentially uninitialized bindings.

### 4.2 Functions

```octopus
fn add(a: i32, b: i32) -> i32 {
    return a + b
}

// Functions returning void may omit '-> void'
fn log_value(x: i32) {
    // ...
}
```

### 4.3 Visibility & Modules

- Declarations are module-private by default.
- Prefix with `pub` to export (`pub fn`, `pub struct`, `pub const`).
- Import modules with `import`:
  ```octopus
  import std.io
  import math.vec as vec
  ```

### 4.4 C Interoperability

```octopus
extern "C" fn puts(s: [*]u8) -> i32
```

Calling `extern` functions requires an `unsafe` block unless wrapped by a safe Octopus interface.

---

## 5. Expressions & Operators

### 5.1 Logical Operators

Both readable word operators (`and`, `or`, `not`) and symbol operators (`&&`, `||`, `!`) are supported with identical short-circuit semantics:

- `a and b` / `a && b` — Short-circuit logical AND
- `a or b` / `a || b` — Short-circuit logical OR
- `not a` / `!a` — Logical NOT (expression position; `!` in type position denotes error unions)

### 5.2 Arithmetic, Wrapping & Bitwise Operators

- Standard arithmetic: `+`, `-`, `*`, `/`, `%` (checked for overflow in debug builds)
- Explicit wrapping arithmetic: `+%`, `-%`, `*%` (two's-complement wrap in all build modes)
- Bitwise: `&`, `|`, `^`, `~`, `<<`, `>>`
- Comparisons: `==`, `!=`, `<`, `<=`, `>`, `>=`
- Ranges: `start..end` (half-open `[start, end)`), `start..=end` (inclusive `[start, end]`)
- Explicit cast: `expr as TargetType` (no silent narrowing or int/float coercions)
- Compound assignment: `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`

### 5.3 Precedence Table (Highest to Lowest)

| Level | Category | Operators | Associativity |
| --- | --- | --- | --- |
| 1 | Postfix | `f(...)`, `a[i]`, `a.b`, `a.*` (deref) | Left |
| 2 | Unary Prefix | `-`, `+`, `~`, `!`, `not`, `&`, `&mut`, `try` | Right |
| 3 | Cast | `as` | Left |
| 4 | Multiplicative | `*`, `/`, `%`, `*%` | Left |
| 5 | Additive | `+`, `-`, `+%`, `-%` | Left |
| 6 | Shift | `<<`, `>>` | Left |
| 7 | Bitwise AND | `&` | Left |
| 8 | Bitwise XOR | `^` | Left |
| 9 | Bitwise OR | `|` | Left |
| 10 | Range | `..`, `..=` | Non-assoc |
| 11 | Comparison | `==`, `!=`, `<`, `<=`, `>`, `>=` | Non-assoc |
| 12 | Logical AND | `and`, `&&` | Left |
| 13 | Logical OR | `or`, `||` | Left |
| 14 | Unwrap / Fallback | `orelse`, `catch` | Left |
| 15 | Assignment | `=`, `+=`, `-=`, etc. | Right |

> Notice that bitwise operators (`&`, `^`, `|`, `<<`, `>>`) bind **tighter** than comparisons (`==`, `!=`, `<`, `>`), eliminating C's `(flags & MASK) == 0` precedence footgun.

---

## 6. Control Flow & Error Handling

### 6.1 Conditionals & Optional Unwrapping

```octopus
if score >= 90 {
    grade = 'A'
} else if score >= 80 {
    grade = 'B'
} else {
    grade = 'C'
}

// Safe optional unwrap
if let idx = find_first(items, 42) {
    // idx has type usize here
}

// Inline fallback with orelse
let port = parse_port(arg) orelse 8080

// Flow-sensitive narrowing: after a diverging null guard, ptr narrows from ?*Node to *Node
if ptr == null {
    return
}
let value = ptr.value
```

### 6.2 Loops

```octopus
// Range loop
for i in 0..10 {
    total += i
}

// Slice iteration
for item in items {
    process(item)
}

// Conditional loop
while remaining > 0 {
    remaining -= 1
}

// Infinite loop
loop {
    if done {
        break
    }
}
```

### 6.3 Pattern Matching

`match` must be exhaustive over enums and tagged unions:

```octopus
match tok {
    Token.Eof => return 0
    Token.Int(n) => total += n
    Token.Ident(name) => handle_ident(name)
}
```

### 6.4 Error Handling (`try` / `catch`)

Functions that can fail return an error union (`T ! Err` or `!T`):

```octopus
fn read_config(path: str) -> Config ! IoError {
    let bytes = try read_file(path) // propagates IoError on failure
    return parse_config(bytes)
}

fn load_or_default(path: str) -> Config {
    return read_config(path) catch |err| {
        log_error(err)
        return Config.default()
    }
}
```

### 6.5 Scoped Cleanup (`defer` / `errdefer`)

- `defer stmt` executes `stmt` in LIFO order whenever the enclosing block exits (normal return, `break`, or error).
- `errdefer stmt` executes `stmt` only if the enclosing function exits via an error return.

```octopus
fn process_file(path: str) -> !void {
    let f = try open_file(path)
    defer f.close()

    let buf = try alloc.bytes(4096)
    errdefer alloc.free(buf)

    try f.read_all(buf)
}
```

### 6.6 Scoped Arenas & Resources (`with`)

`with name = expr { ... }` binds a mutable scoped resource (such as `std.mem.Arena` or `std.vec.VecI64`) for the lifetime of the block, automatically invokes `name.deinit()` on every exit path (normal exit, `return`, `break`, `continue`, or error propagation), and statically rejects any reference or slice allocated from `name` that attempts to escape the `with` block:

```octopus
import std.mem as mem

fn scratch_sum() -> i64 {
    with arena = mem.Arena.new(4096) {
        if let buf = arena.alloc_i64(4) {
            buf[0] = 10
            buf[1] = 32
            return buf[0] + buf[1] // ok: integer value copy; arena.deinit() runs before return
        }
    }
    return 0
}
```

---

## 7. Memory & Safety Model

Octopus enforces defensive guarantees at compile time wherever possible and uses static analysis to remove redundant runtime checks:

1. **Immutability by default**: Bindings (`let`), pointers (`*T`), and slices (`[]T`) are immutable unless marked `var` or `mut`.
2. **Definite initialization**: Reading a variable before every control-flow path initializes it is a compile-time error.
3. **Flow-sensitive narrowing**: Null guards (`if p == null { return }`), `if let`, `match`, and bounds checks refine types and value ranges automatically in subsequent branches.
4. **Bounds-checked indexing with static elision**: Indexing into `[N]T`, `[]T`, or `[]mut T` checks `index < len`, and the compiler eliminates checks proven safe by range analysis (such as `for i in 0..slice.len`).
5. **Non-null pointers**: `*T` and `*mut T` cannot be `null`; optionality is encoded explicitly as `?*T`.
6. **Scoped aliasing & escape safety**: Overlapping mutable aliases (`*mut T`, `[]mut T`) within a scope and returning pointers/slices that escape a local stack frame or shorter-lived arena are rejected at compile time. These non-aliasing guarantees also allow aggressive compiler optimization and vectorization.
7. **No implicit narrowing or signed/unsigned mixing**: Conversions between different widths, signedness, or float/int types require explicit `as`.
8. **Explicit allocators & `defer`**: Dynamic memory is passed explicitly via allocator/arena values rather than hidden global state, paired with `defer` / `errdefer` for deterministic cleanup.
9. **Scoped `unsafe`**: Raw pointer arithmetic (`[*]T`), dereferencing raw pointers, calling `extern` C functions, and unchecked casts live inside explicit `unsafe { ... }` blocks so safety-critical code is immediately auditable.

---

## 8. Formal Grammar Summary (v0.1 EBNF)

```ebnf
Program        = { Item } ;

Item           = [ "pub" ] ( ImportDecl | FnDecl | ExternFnDecl | StructDecl
                           | EnumDecl | ErrorDecl | ConstDecl | TypeAlias ) ;

ImportDecl     = "import" Ident { "." Ident } [ "as" Ident ] Term ;

FnDecl         = "fn" Ident "(" [ ParamList ] ")" [ "->" Type ] Block ;
ExternFnDecl   = "extern" [ StringLit ] "fn" Ident "(" [ ParamList ] ")" [ "->" Type ] Term ;
ParamList      = Param { "," Param } [ "," ] ;
Param          = [ "mut" ] "self" | Ident ":" Type ;

StructDecl     = [ "extern" ] "struct" Ident "{" { StructMember } "}" ;
StructMember   = FieldDecl | FnDecl ;
FieldDecl      = Ident ":" Type Term ;

EnumDecl       = "enum" Ident "{" { EnumVariant } "}" ;
EnumVariant    = Ident [ "(" TypeList ")" ] [ "," | Term ] ;

ErrorDecl      = "error" Ident "{" { Ident [ "," | Term ] } "}" ;
ConstDecl      = "const" Ident [ ":" Type ] "=" Expr Term ;
TypeAlias      = "type" Ident "=" Type Term ;

Type           = "?" Type
               | "!" Type
               | "*" [ "mut" ] Type
               | "[" "*" "]" [ "mut" ] Type
               | "[" "]" [ "mut" ] Type
               | "[" Expr "]" Type
               | "fn" "(" [ TypeList ] ")" [ "->" Type ]
               | PathType [ "!" Type ] ;

Block          = "{" { Stmt } "}" ;

Stmt           = LetStmt
               | VarStmt
               | ConstDecl
               | WithStmt
               | ReturnStmt
               | DeferStmt
               | IfStmt
               | WhileStmt
               | ForStmt
               | LoopStmt
               | MatchStmt
               | BreakStmt
               | ContinueStmt
               | UnsafeBlock
               | ExprStmt ;

LetStmt        = "let" Ident [ ":" Type ] "=" Expr Term ;
VarStmt        = "var" Ident [ ":" Type ] [ "=" Expr ] Term ;
WithStmt       = "with" Ident "=" Expr Block ;
ReturnStmt     = "return" [ Expr ] Term ;
DeferStmt      = ( "defer" | "errdefer" ) ( Block | Stmt ) ;
BreakStmt      = "break" Term ;
ContinueStmt   = "continue" Term ;
UnsafeBlock    = "unsafe" Block ;

IfStmt         = "if" ( "let" Ident "=" Expr | Expr ) Block [ "else" ( IfStmt | Block ) ] ;
WhileStmt      = "while" Expr Block ;
ForStmt        = "for" Ident "in" Expr Block ;
LoopStmt       = "loop" Block ;

MatchStmt      = "match" Expr "{" { MatchArm } "}" ;
MatchArm       = Pattern "=>" ( Block | Expr Term ) ;

ExprStmt       = Expr [ AssignOp Expr ] Term ;
Term           = ";" | Newline | (? before "}" or EOF ?) ;
```

---

## 9. Complete Example

```octopus
struct Counter {
    value: i32
    step: i32

    fn tick(mut self) {
        self.value += self.step
    }
}

fn sum_positive(nums: []i32) -> i32 {
    var total: i32 = 0
    for n in nums {
        if n > 0 and n < 1000 {
            total += n
        }
    }
    return total
}

fn find_first(nums: []i32, target: i32) -> ?usize {
    for i in 0..nums.len {
        if nums[i] == target {
            return i
        }
    }
    return null
}

fn main() -> i32 {
    var c = Counter { value: 10, step: 5 }
    c.tick()
    c.tick()

    let values = [10, -3, 25, 42]
    let total = sum_positive(values)

    if let idx = find_first(values, 25) {
        if total > 0 and idx == 2 {
            return c.value - 20
        }
    }

    return 1
}
```
