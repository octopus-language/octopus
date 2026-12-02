## Octopus Language Specification

Reference for the Octopus (`.oct`) language syntax, types, safety rules, and grammar. See [STD.md](STD.md) for the standard library and [ARCHITECTURE.md](ARCHITECTURE.md) for compiler internals.

### Lexical Structure
---
Source files are UTF-8 encoded with the `.oct` extension.

#### Comments
```octopus
// Single-line comment
/// Doc comment
/* Nested /* block */ comment */
```

#### Keywords
| Category | Keywords |
| --- | --- |
| Declarations | `fn`, `let`, `var`, `const`, `struct`, `enum`, `error`, `type`, `import`, `pub`, `extern` |
| Control Flow | `if`, `else`, `match`, `for`, `in`, `while`, `loop`, `break`, `continue`, `return`, `defer`, `errdefer`, `with` |
| Values & Ops | `true`, `false`, `null`, `self`, `mut`, `as`, `try`, `catch`, `orelse`, `unsafe`, `comptime`, `sizeof`, `alignof` |
| Logical Words | `and`, `or`, `not` |

Primitive type names (`i8`..`i64`, `u8`..`u64`, `isize`, `usize`, `f32`, `f64`, `bool`, `str`, `void`, `noreturn`) are predeclared in root scope.

#### Literals
**Integers** | Decimal (`1_000`), hex (`0xFF`), binary (`0b1010`), octal (`0o755`). Default type: `i32`.\
**Floats** | `3.14`, `1.0e-5`. Default type: `f64`.\
**Chars** | `'a'`, `'\n'`, `'\x7F'`, `'\u{1F419}'` (`u32`, or `u8` in byte contexts).\
**Strings** | UTF-8 slices `"hello\n"` of type `str` (`\n`, `\r`, `\t`, `\\`, `\"`, `\'`, `\0`, `\xHH`, `\u{...}`).\
**Booleans & Null** | `true`, `false`, `null`.

#### Semicolons & Newlines
Blocks use `{ ... }`. Semicolons are optional: newlines terminate statements except inside `( ... )` / `[ ... ]`, after a trailing continuation operator (`,`, `=`, `:`, `->`, `.`, binary op), or before a leading `.` member access.

### Type System
---
Statically and strongly typed. Local bindings infer types from initializers; function signatures and struct fields require explicit types.

#### Primitives
| Type | Meaning |
| --- | --- |
| `i8`, `i16`, `i32`, `i64` | Signed integers |
| `u8`, `u16`, `u32`, `u64` | Unsigned integers |
| `isize`, `usize` | Pointer-sized signed / unsigned integers |
| `f32`, `f64` | IEEE 754 floats |
| `bool` | Boolean (1 byte) |
| `str` | Immutable UTF-8 string slice (`ptr` + `len`) |
| `void`, `noreturn` | Unit and diverging types |

#### Compound & Systems Types
| Syntax | Meaning |
| --- | --- |
| `[N]T` | Fixed-size array of `N` elements |
| `[]T` / `[]mut T` | Immutable / mutable bounds-checked slice (`ptr` + `len`) |
| `*T` / `*mut T` | Non-null immutable / mutable single-item pointer |
| `[*]T` / `[*]mut T` | Multi-item pointer (arithmetic/indexing requires `unsafe`) |
| `?T` | Optional value (`T` or `null`) |
| `T ! E` / `!T` | Error union (`T` or error set `E` / any error) |
| `fn(A, B) -> R` | Function pointer |

> [!NOTE]
> `?*T`, `?*mut T`, `?[*]T`, and `?[*]mut T` use null-pointer optimization (8 bytes, directly matching C nullable pointers).

#### Structs, Enums & Error Sets
```octopus
@align(16)
struct Vec2 {
    x: f64,
    y: f64,

    pub fn add(self, other: Vec2) -> Vec2 {
        return Vec2 { x: self.x + other.x, y: self.y + other.y }
    }

    pub fn scale(mut self, factor: f64) {
        self.x *= factor
        self.y *= factor
    }
}

@packed
extern struct PacketHeader {
    tag: u8,
    len: u32,
}

enum Token {
    Eof,
    Int(i64),
    Ident(str),
}

error IoError {
    NotFound,
    PermissionDenied,
}
```

**Layout attributes** | `@packed` removes inter-field padding; `@align(N)` enforces power-of-two alignment.\
**Methods** | Declared inside `struct`. `self` receives by value; `mut self` receives `*mut Self`.

### Declarations, Modules & FFI
---
**`let`** | Immutable binding (default).\
**`var`** | Mutable binding (must be definitely initialized before read).\
**`const`** | Compile-time constant.\
**`pub`** | Exports a declaration from its module (declarations are private by default).

#### Modules & Imports
```octopus
import std.io
import std.str as strings
import math.vec as vec
```

Without `as`, an import binds its last path segment (`io`). Imports resolve relative to the importing file, `-I` search directories, the working directory, and the root/parent directory. Circular imports are rejected at compile time.

#### C FFI
```octopus
extern "C" fn malloc(size: usize) -> ?[*]mut u8
extern "C" fn free(ptr: ?[*]mut u8)
```

Calling `extern` functions requires an `unsafe` block.

### Expressions & Operators
---
| Level | Category | Operators | Assoc |
| --- | --- | --- | --- |
| 1 | Postfix | `f(...)`, `a[i]`, `a[s..e]`, `a.b`, `a.*` (deref) | Left |
| 2 | Unary | `-`, `+`, `~`, `!`, `not`, `&`, `&mut`, `try` | Right |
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
| 14 | Fallback | `orelse`, `catch` | Left |
| 15 | Assignment | `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=` | Right |

> [!NOTE]
> Bitwise ops bind tighter than comparisons (`(flags & MASK) == 0` needs no extra parentheses). Explicit wrapping math uses `+%`, `-%`, `*%`. Numeric conversions require explicit `as`.

**Slicing** | `arr[start..end]`, `slice[start..end]`, and `s[start..end]` produce bounds-checked slices/substrings. Slicing `[*]T` requires `unsafe`.\
**String/byte casts** | `str as []u8` is safe; `[]u8 as str` requires `unsafe`.

### Control Flow & Resources
---
#### Conditionals, Narrowing & Loops
```octopus
if let idx = find_first(items, 42) {
    // idx: usize
}
let port = parse_port(arg) orelse 8080

if ptr == null {
    return
}
let v = ptr.value // narrowed from ?*Node to *Node

for i in 0..items.len { total += items[i] }
for item in items { process(item) }
while n > 0 { n -= 1 }
loop { if done { break } }
```

#### Pattern Matching
`match` is exhaustive over enums, tagged unions, and booleans:
```octopus
match tok {
    Token.Eof => return 0
    Token.Int(n) => total += n
    Token.Ident(name) => handle_ident(name)
}
```

#### Errors, `defer` & Scoped `with`
**`try` / `catch`** | Propagates or handles `T ! E` error unions.\
**`defer` / `errdefer`** | Runs cleanup in LIFO order on scope exit (`errdefer` only on error return).\
**`with`** | Binds a mutable scoped resource, automatically runs `deinit(mut self)` on every exit path (`return`, `break`, `continue`, error, or fallthrough), and statically rejects any reference allocated from it that escapes the block.

```octopus
import std.mem

fn scratch_sum() -> i64 {
    with arena = mem.Arena.new(4096) {
        if let nums = arena.alloc_i64(2) {
            nums[0] = 20
            nums[1] = 22
            return nums[0] + nums[1] // arena.deinit() runs before returning
        }
    }
    return 0
}
```

#### Compile-Time Evaluation (`comptime`)
**`comptime expr`** | Evaluates pure Octopus functions and expressions at compile time.\
**`comptime if`** | Evaluates a condition at compile time and compiles only the taken branch.\
**`comptime assert`** | Fails compilation with an optional message if the condition is false.

```octopus
fn fact(n: i64) -> i64 {
    if n <= 1 { return 1 }
    return n * fact(n - 1)
}

const FACT6: i64 = comptime fact(6)
```

### Safety Guarantees
---
**Immutability by default** | Bindings, pointers, and slices are immutable unless marked `var` or `mut`.\
**Definite initialization** | Reading uninitialized or partially initialized variables is a compile-time error.\
**Non-null & narrowing** | `*T` is non-null; `?T` must be unwrapped or narrowed before use.\
**Bounds-checked slices** | Indexing checks `index < len`; value-range analysis elides provably safe checks.\
**Scoped aliasing & escape** | Rejects overlapping mutable aliases and escaping stack or scoped-arena references.\
**Auditable `unsafe`** | Raw pointer deref/index/arithmetic, unchecked casts, and `extern` calls require `unsafe { ... }` and are listed by `oc --audit-unsafe`.

### Grammar (EBNF)
---
```ebnf
Program        = { Item } ;
Item           = [ Attrs ] [ "pub" ] ( ImportDecl | FnDecl | ExternFnDecl
                 | StructDecl | EnumDecl | ErrorDecl | ConstDecl | TypeAlias ) ;

ImportDecl     = "import" Ident { "." Ident } [ "as" Ident ] Term ;
FnDecl         = "fn" Ident "(" [ ParamList ] ")" [ "->" Type ] Block ;
ExternFnDecl   = "extern" [ StringLit ] "fn" Ident "(" [ ParamList ] ")" [ "->" Type ] Term ;
ParamList      = Param { "," Param } [ "," ] ;
Param          = [ "mut" ] "self" | Ident ":" Type ;

StructDecl     = [ "extern" ] "struct" Ident "{" { FieldDecl | FnDecl } "}" ;
FieldDecl      = Ident ":" Type [ "," | Term ] ;
EnumDecl       = "enum" Ident "{" { Ident [ "(" TypeList ")" ] [ "," | Term ] } "}" ;
ErrorDecl      = "error" Ident "{" { Ident [ "," | Term ] } "}" ;
ConstDecl      = "const" Ident [ ":" Type ] "=" Expr Term ;
TypeAlias      = "type" Ident "=" Type Term ;

Type           = "?" Type | "!" Type | "*" [ "mut" ] Type | "[*]" [ "mut" ] Type
               | "[]" [ "mut" ] Type | "[" Expr "]" Type
               | "fn" "(" [ TypeList ] ")" [ "->" Type ] | PathType [ "!" Type ] ;

Block          = "{" { Stmt } "}" ;
Stmt           = LetStmt | VarStmt | ConstDecl | WithStmt | ComptimeIfStmt
               | ComptimeAssertStmt | ReturnStmt | DeferStmt
               | IfStmt | WhileStmt | ForStmt | LoopStmt | MatchStmt
               | BreakStmt | ContinueStmt | UnsafeBlock | ExprStmt ;

LetStmt        = "let" Ident [ ":" Type ] "=" Expr Term ;
VarStmt        = "var" Ident [ ":" Type ] [ "=" Expr ] Term ;
WithStmt       = "with" Ident "=" Expr Block ;
ReturnStmt     = "return" [ Expr ] Term ;
DeferStmt      = ( "defer" | "errdefer" ) ( Block | Stmt ) ;
IfStmt         = "if" ( "let" Ident "=" Expr | Expr ) Block [ "else" ( IfStmt | Block ) ] ;
WhileStmt      = "while" Expr Block ;
ForStmt        = "for" Ident "in" Expr Block ;
LoopStmt       = "loop" Block ;
MatchStmt      = "match" Expr "{" { Pattern "=>" ( Block | Expr Term ) } "}" ;
UnsafeBlock    = "unsafe" Block ;
ExprStmt       = Expr [ AssignOp Expr ] Term ;
Term           = ";" | Newline | (? before "}" or EOF ?) ;
```
