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
| Control Flow | `if`, `else`, `match`, `for`, `in`, `while`, `loop`, `break`, `continue`, `return`, `defer`, `errdefer`, `with`, `assert`, `unreachable` |
| Values & Ops | `true`, `false`, `null`, `self`, `mut`, `as`, `try`, `catch`, `orelse`, `unsafe`, `comptime`, `sizeof`, `alignof` |
| Logical Words | `and`, `or`, `not` |
| Contextual | `interface`, `impl`, `dyn` |

`interface`, `impl` and `dyn` are keywords only where they start an interface or impl item (`interface Name`, `impl Iface for Type`) or name an interface in a pointer type (`*dyn Writer`). Elsewhere they are ordinary identifiers.

Primitive type names (`i8`..`i64`, `u8`..`u64`, `isize`, `usize`, `f32`, `f64`, `bool`, `str`, `void`, `noreturn`) are predeclared in root scope, as are the built-in interfaces `Eq`, `Ord`, `Hash` and `Iterator` and the `Ordering` enum (see Interfaces).

#### Literals
**Integers** | Decimal (`1_000`), hex (`0xFF`), binary (`0b1010`), octal (`0o755`). Default type: `i32`.\
**Floats** | `3.14`, `1.0e-5`. Default type: `f64`.\
**Chars** | `'a'`, `'\n'`, `'\x7F'`, `'\u{1F419}'` (`u32`, or `u8` in byte contexts).\
**Strings** | UTF-8 slices `"hello\n"` of type `str` (`\n`, `\r`, `\t`, `\\`, `\"`, `\'`, `\0`, `\xHH`, `\u{...}`).\
**Booleans & Null** | `true`, `false`, `null`.\
**Arrays** | `[1, 2, 3]`, or `[value; N]` for `N` copies of `value` (`N` is a constant integer). `[]` is an empty slice where a slice is expected.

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
| `anyerror` | Program-wide error code (carried by `!T` error unions) |
| `void`, `noreturn` | Unit and diverging types |

#### Compound & Systems Types
| Syntax | Meaning |
| --- | --- |
| `[N]T` | Fixed-size array of `N` elements |
| `[]T` / `[]mut T` | Immutable / mutable bounds-checked slice (`ptr` + `len`) |
| `*T` / `*mut T` | Non-null immutable / mutable single-item pointer |
| `[*]T` / `[*]mut T` | Multi-item pointer (arithmetic/indexing requires `unsafe`) |
| `?T` | Optional value (`T` or `null`) |
| `T ! E` / `!T` | Error union (`T` or error set `E` / `anyerror`) |
| `(A, B)` / `(A,)` / `()` | Tuple type (indexed via `.0`, `.1`, ...; destructured via `let (a, b) = t`) |
| `fn(A, B) -> R` | Octopus function pointer |
| `extern "C" fn(A, B) -> R` | C ABI function pointer (calling requires `unsafe`) |
| `*dyn I` / `*mut dyn I` | Pointer to a value of any type that implements interface `I` (data pointer + vtable pointer, 16 bytes) |

> [!NOTE]
> `?*T`, `?*mut T`, `?[*]T`, and `?[*]mut T` use null-pointer optimization (8 bytes, directly matching C nullable pointers).

**Implicit conversions** | A pointer to an array converts to a slice of the whole array: `*[N]T` to `[]T`, and `*mut [N]T` to `[]T` or `[]mut T`. So `&arr` and `&mut arr` can be passed where a slice is expected. A pointer to a value whose type implements interface `I` converts to a `dyn` pointer: `*T` to `*dyn I`, and `*mut T` to `*dyn I` or `*mut dyn I` (also where `?*dyn I` is expected). `*mut dyn I` converts to `*dyn I`.

#### Structs, Enums & Error Sets
```octopus
@align(16)
struct Vec2 {
    x: f64 = 0.0,
    y: f64 = 0.0,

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

extern union FloatBits {
    f: f64,
    u: u64,
    bytes: [8]u8,
}

enum Color: u8 {
    Red = 1,
    Green,      // 2
    Blue = 10,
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
**`extern union`** | C-layout untagged union where all fields start at offset 0. A literal sets exactly one field; reading any field requires `unsafe`.\
**Enum backing types** | A payload-free enum may specify an integer backing type up to 32 bits (`enum E: u8 { ... }`) and/or explicit constant variant values (`Red = 1`). Omitted values increment by 1 from the previous variant. Enums with explicit backing types cast to integers with `as`.\
**Methods** | Declared inside `struct`. `self` borrows immutably (`*Self`); `mut self` borrows mutably (`*mut Self`); `take self` consumes the receiver by value (`Self`).\
**Field defaults** | A field may declare a default (`retries: u32 = 3`); a struct literal can then leave that field out (`Vec2 { y: 1.0 }`). A default must be a compile-time constant and cannot have an owning type.\
**Member privacy** | Fields and methods are private to the struct's module unless marked `pub` (`pub x: i64`, `pub fn new(...)`). Outside the module, a struct with private fields can't be built with a literal; it must come from a `pub` constructor. Fields of `extern struct` are always public.

### Declarations, Modules & FFI
---
**`let`** | Immutable binding (default).\
**`var`** | Mutable binding (must be definitely initialized before read).\
**`const`** | Compile-time constant (see Constants).\
**`pub`** | Exports a declaration from its module (declarations are private by default).

#### Constants & Globals
```octopus
const HALF: usize = LIMIT / 2        // constants may refer to each other in any order
const LIMIT: usize = 1 << 12
const ORIGIN: Vec2 = Vec2 { x: 0.0, y: 0.0 }
const PRIMES: [5]u32 = [2, 3, 5, 7, 11]
const NODE_SIZE: usize = sizeof(Vec2)

var counter: i64 = 0                 // mutable global in static data (.data / .bss)
pub var table: [64]u8 = [0; 64]
```

A constant or top-level `var` initializer must be a compile-time constant: literals, other constants, `sizeof` / `alignof`, `comptime` expressions, casts, operators applied to constants, and struct, array, tuple, and enum literals built from them. Globals cannot have owning types. Use local `let` / `var` for values computed at run time.

- Top-level constants can be declared in any order and can use types declared later in the module. A constant that depends on its own value is an error.
- Aggregate `const`s live in static read-only data (`.rodata` / `.data.rel.ro`), so reading them does not rebuild them on the stack and slices of them (`fn primes() -> []u32 { return PRIMES }`) may escape.
- Top-level `var`s live in `.data` (or `.bss` when all-zero) and can be read and mutated directly.
- Checked integer arithmetic (`+ - * / % << >>`) in a constant must have operands the compiler can evaluate, which are literals and scalar constants, so that overflow is a compile-time error. A field or element read from an aggregate constant (`ORIGIN.x`, `PRIMES[1]`) can be combined with wrapping, bitwise and comparison operators.
- A constant used in a type, such as an array length, is evaluated while types are being declared. A `sizeof` in it can name only types declared before the type that uses it.

#### Program Entry Point
The root module of a program defines `main` with one of these signatures:
- `fn main()` or `fn main(args: []str)` — exits with status 0.
- `fn main() -> i32` or `fn main(args: []str) -> i32` — returns the process exit status.
- `fn main() -> !void` / `!i32` (with or without `args: []str`) — on error, prints `error: <Name>` to standard error and exits with status 1.

`main` cannot be generic or `extern`. Command-line arguments are UTF-8 (converted from UTF-16 on Windows) and are also available via `std.os.args()`. `oc -c` compiles an object file without `main`.

#### Modules & Imports
```octopus
import std.io
import std.str as strings
import math.vec as vec
```

Without `as`, an import binds its last path segment (`io`). Imports resolve relative to the importing file, `-I` search directories, the working directory, and the root/parent directory. Circular imports are rejected at compile time.

#### C FFI
```octopus
@link("m")
extern "C" fn cbrt(x: f64) -> f64
extern "C" fn printf(fmt: [*]u8, ...) -> i32
extern "C" fn qsort(base: [*]mut i32, n: usize, size: usize, cmp: extern "C" fn(*i32, *i32) -> i32)

export fn oc_add(a: i32, b: i32) -> i32 {
    return a + b
}
```

- Calling `extern "C"` functions or `extern "C" fn(...)` pointers requires an `unsafe` block.
- `extern "C"` declarations may end with `...` for C variadic arguments (arguments follow C default promotions: integers narrower than `i32` promote to `i32`/`u32`, `f32` promotes to `f64`).
- `export fn` compiles an Octopus function with the C ABI and its unmangled symbol name so C code can call it directly (`export fn` cannot be generic).
- `@link("name")` on an `extern` declaration (or `-l <name>` on the `oc` command line) links the C library `-lname`.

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
> Bitwise ops bind tighter than comparisons (`(flags & MASK) == 0` needs no extra parentheses). Numeric conversions require explicit `as`. `&&`, `||` and `!` are accepted spellings of `and`, `or` and `not`; `oc fmt` writes the words.

**Comparisons** | `==` and `!=` are defined for numbers, `bool`, `str`, pointers, optionals (including against `null`), function pointers, error sets, and enums without payloads. `<`, `<=`, `>`, `>=` are defined for numbers and `str`. `str` values compare by content, byte by byte (a string orders before any longer string it is a prefix of). A struct or enum gets `==` / `!=` from an `Eq` impl and `<`, `<=`, `>`, `>=` from an `Ord` impl (see Interfaces), often written as `@derive(Eq, Ord)`. Without one, comparing structs, enums with payloads, arrays or slices is an error: compare the fields or elements, or use `match`.

#### Integer Arithmetic
Integer arithmetic is exact or it stops the program; it never silently produces a different number.

| Operation | Result |
| --- | --- |
| `+`, `-`, `*`, unary `-`, and `+=` / `-=` / `*=` | Checked: panics with `integer overflow` when the exact result doesn't fit the type |
| `+%`, `-%`, `*%` | Wrap modulo 2^bits (two's complement) |
| `/`, `%` | Panic with `division by zero` for a zero divisor. Signed `MIN / -1` panics with `integer overflow in division`; `x % -1` is `0`. Division truncates toward zero. |
| `<<`, `>>` | The shift amount must satisfy `0 <= amount < bits` or the program panics with `shift amount out of range`. `<<` discards high bits; `>>` is arithmetic for signed types and logical for unsigned types. |
| `as` between integer types | Explicit conversion: truncates or sign/zero-extends |

The same rules apply in constant expressions and `comptime` evaluation, where a violation is a compile-time error instead of a panic. These semantics are identical at every optimization level.

**Slicing** | `arr[start..end]`, `slice[start..end]`, and `s[start..end]` produce bounds-checked slices/substrings. Either end may be left out: `a[i..]` runs to the end, `a[..j]` starts at `0`, and `a[..]` is the whole of `a`. Slicing `[*]T` requires `unsafe` and both ends, since a raw pointer has no length.\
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
for i, item in items { print_row(i, item) } // i: usize, counting from 0
for tok in lexer { handle(tok) }             // lexer implements Iterator[Token]
while n > 0 { n -= 1 }
while let tok = lexer.next() { handle(tok) } // stops at the first null
loop { if done { break } }

outer: for row in grid {
    for cell in row {
        if cell == 0 { continue outer }
        if cell < 0 { break outer }
    }
}
```

**Iterators** | `for x in it` also accepts a value whose type implements `Iterator[T]`. The loop calls `it.next()` before each iteration and stops at the first `null`; `x` has type `T`. `it` must be a mutable place (`var`), a `*mut` pointer to an iterator, or a temporary that doesn't own resources (`for p in v.iter()`).\
**Labels** | A label (`name:`) goes before `for`, `while` or `loop`. `break name` and `continue name` then leave or restart that loop from inside nested loops. A label may not reuse the name of an enclosing loop's label.

#### Blocks & Control Flow as Values
`if`, `match`, `loop`, `unsafe` blocks and plain `{ ... }` blocks are expressions. A block's value is its last expression:
```octopus
let sign = if n < 0 { -1 } else if n == 0 { 0 } else { 1 }

let width: u32 = match kind {
    Kind.Narrow => 8
    Kind.Wide => {
        let base: u32 = 16
        base * 2
    }
}

let checksum: u64 = {
    var t: u64 = 0
    for b in bytes { t = t +% (b as u64) }
    t
}

let first_neg = loop {
    if i == xs.len { break -1 }
    if xs[i] < 0 { break i as i64 }
    i += 1
}

let n = parse(text) catch |e| {
    log_error(e)
    0
}
```

- **One type** | Every branch must produce the same type. An untyped literal takes the type of the other branches, and `null` makes the result optional. When the result has a declared type (`let w: u32 = ...`), each branch converts to it.
- **Diverging branches** | A branch that ends in `return`, `break`, `continue`, `unreachable`, `@panic` or another `noreturn` call produces no value, and doesn't count toward the type: `let v = if o == null { return 0 } else { o + 1 }`.
- **`else` is required** | An `if` used as a value needs an `else`. A `match` used as a value must be exhaustive, as every `match` is.
- **`loop` with `break value`** | A `loop` used as a value ends only through `break value`; a bare `break` is an error there. `for` and `while` don't produce values.
- **Function bodies** | A function body doesn't produce a value from its last expression; functions use `return`.
- **Flow** | Narrowing, definite initialization and borrows flow through the branches as they do for statements. A value that leaves a block can't borrow a local declared inside that block.
- **`catch` blocks** | The block after `catch` produces the value used when the call fails, so it must have the success type or diverge.

#### Pattern Matching
`match` is exhaustive over enums, tagged unions, booleans, and error sets:
```octopus
match tok {
    Token.Eof => return 0
    Token.Int(n) => total += n
    Token.Ident(name) => handle_ident(name)
}

let file = open(path) catch |e| {
    match e {
        IoError.NotFound => return 1
        IoError.PermissionDenied => return 2
    }
}
```

A named error set is closed: a `match` that lists all of its errors is exhaustive. Adding an error to the set makes such a `match` fail to compile until it handles the new error. Every error variant in a program receives a unique program-wide error code, so errors from different sets remain distinct in `!T` / `anyerror`, compare accurately with `==` / `!=`, and can be matched by `Set.Variant` (requiring a `_` fallback arm).

#### Function Literals & Tuples
- **Tuples**: `(a, b)` constructs a tuple (1-tuples write `(a,)`, the empty unit tuple is `()`). Access elements with `t.0`, `t.1` or destructure with `let (a, b) = expr` (use `_` to discard an element).
- **Function literals**: Non-capturing anonymous functions `fn(a: i32, b: i32) -> i32 { return a + b }` produce a function pointer usable wherever `fn(...)` or `extern "C" fn(...)` is expected.

#### Runtime Intrinsics
| Intrinsic | Type / Result | Meaning |
| --- | --- | --- |
| `@memcpy(dst, src)` | `void` | Copies `src` (`[]T`) into `dst` (`[]mut T`); panics if lengths differ (non-owning `T`) |
| `@memset(dst, val)` | `void` | Fills `dst` (`[]mut T`) with `val` (non-owning `T`) |
| `@popcount(x)` | `u32` | Number of 1-bits in integer `x` |
| `@clz(x)` / `@ctz(x)` | `u32` | Leading / trailing zero bits in integer `x` (returns bit width for `0`) |
| `@bswap(x)` | `typeof(x)` | Byte-swaps integer `x` |
| `@add_overflow(a, b)` / `@sub_overflow(a, b)` / `@mul_overflow(a, b)` | `(T, bool)` | Wrapping result paired with whether overflow occurred |
| `@bit_cast(T, x)` | `T` | Reinterprets bits between equal-sized integer/float types |
| `@error_name(e)` | `str` | Variant name of an error set or `anyerror` value |
| `@trap()` | `noreturn` | Immediately panics with `trap` |
| `@likely(b)` / `@unlikely(b)` | `bool` | Branch prediction hint returning `b` |

#### Errors, `defer` & Scoped `with`
**`try` / `catch`** | Propagates or handles `T ! E` error unions.\
**`defer` / `errdefer`** | Runs cleanup in LIFO order on scope exit (`errdefer` only on error return).\
**`with`** | Binds a mutable scoped resource, automatically runs `deinit(take self)` on every exit path (`return`, `break`, `continue`, error, or fallthrough), and statically rejects moving the binding or escaping any reference allocated from it.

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

#### Compile-Time Evaluation & Introspection (`comptime`)
**`comptime expr`** | Evaluates pure Octopus functions and expressions at compile time.\
**`comptime if`** | Evaluates a condition at compile time and compiles only the taken branch.\
**`comptime assert`** | Fails compilation with an optional message if the condition is false.

Compile-time introspection builtins:
| Builtin | Return Type | Meaning |
| --- | --- | --- |
| `@type_name(T)` | `str` | Canonical name of type `T` |
| `@field_count(T)` | `usize` | Field count (struct) or variant count (enum / error set) |
| `@has_field(T, "name")` | `bool` | Whether struct `T` has field `"name"` (or enum has variant) |
| `@field_offset(T, "name")` | `usize` | Byte offset of field `"name"` in struct `T` |
| `@field_size(T, "name")` | `usize` | Byte size of field `"name"` in struct `T` |
| `@has_method(T, "name")` | `bool` | Whether struct `T` defines method `"name"` |
| `@is_int(T)` / `@is_float(T)` / `@is_struct(T)` / `@is_enum(T)` / `@is_ptr(T)` / `@is_slice(T)` | `bool` | Type kind predicates |
| `@needs_deinit(T)` | `bool` | Whether `T` is a move-only owning type (declares or contains `deinit`) |
| `@target_os()` | `str` | Target operating system (`"windows"`, `"linux"`, `"macos"`) |
| `@compile_error("msg")` | `noreturn` | Emits a compile-time error when reached |

```octopus
fn fact(n: i64) -> i64 {
    if n <= 1 { return 1 }
    return n * fact(n - 1)
}

const FACT6: i64 = comptime fact(6)
// const BIG: i64 = comptime fact(25)   // error: integer overflow in comptime evaluation

fn check_layout() {
    comptime assert(@has_method(Vec2, "add"), "Vec2 must define add")
}
```

`comptime assert` and `comptime if` are statements, so they appear inside function bodies. `comptime` evaluation uses the same checked integer semantics as run time. It is limited to 100,000 evaluation steps and a call depth of 64.

### Safety Guarantees
---
**Immutability by default** | Bindings, pointers, and slices are immutable unless marked `var` or `mut`.\
**Definite initialization** | Reading uninitialized or partially initialized variables is a compile-time error.\
**Non-null & narrowing** | `*T` is non-null; `?T` must be unwrapped or narrowed before use.\
**Bounds-checked slices** | Indexing checks `index < len`; out-of-range access panics.\
**Checked integers** | Overflow, division by zero and out-of-range shifts panic (see Integer Arithmetic); wrapping is explicit (`+%`, `-%`, `*%`).\
**Borrows** | A value that may hold a reference into a local borrows that local. This covers slices and pointers, struct values containing them, and the results of calls given borrowed arguments or a borrowed receiver. While the borrow is alive (until the holder's block ends or it is reassigned), the local can't be modified, moved, passed to a `mut self` or `take self` method, or borrowed mutably. Mutable borrows also exclude shared ones, including within a single call (`buf.push_str(buf.as_str())`).\
**Ownership & must-consume** | Any `struct` that declares `fn deinit(take self)` — and transitively any `struct`, `enum`, `[N]T`, `?T`, or `T ! E` containing one — is move-only. Bindings (`let b = a`), by-value calls, `take self` methods, returns, container stores, `match`, `if let`, `orelse`, `try`, and `catch` move owning values. Reading, borrowing, mutating, or moving a moved binding is a compile-time error; reassigning a moved `var` revives it. Partial moves out of fields or arrays are rejected (use `std.mem.replace`, `std.mem.take`, or `std.mem.swap`), while a struct's own `take self` methods (such as `deinit`) track field-by-field consumption of `self`. Every live owning binding must be consumed (moved, `deinit`ed, guarded by `defer`/`errdefer`, or bound with `with`) on every exit path (`return`, `break`, `continue`, `try`, or scope fallthrough); the compiler never inserts hidden destructor calls. Raw-pointer bitwise moves of owning values require `unsafe`.\
**Escape** | Values borrowing a local can't be returned from its function or stored somewhere that outlives it. This includes references allocated from a `with`-scoped resource (including allocator-backed containers such as `Vec.new_in(&arena)`), and slices of temporary arrays (array literals or arrays returned by a call). Slices of top-level `const` aggregates live in static read-only data and may escape freely.\
**Auditable `unsafe`** | Raw pointer deref/index/arithmetic, unchecked casts, `extern union` field reads, and `extern` calls require `unsafe { ... }` and are listed by `oc --audit-unsafe`.

#### Panics
A failed runtime check prints `<file>:<line>: panic: <reason>` to standard error, flushes C stdio buffers, and exits with status **101**. The reason is one of `index out of bounds`, `unwrapped a null optional`, `division by zero`, `integer overflow`, `integer overflow in division`, `shift amount out of range`, `reached unreachable code`, `assertion failed` (followed by `: <message>` when the `assert` has one), or the message given to `@panic`. Panics can't be caught.

A program can panic on purpose:

| Form | Meaning |
| --- | --- |
| `assert(cond)` / `assert(cond, "message")` | Panics when `cond` is false. After it, the compiler knows `cond` holds: `assert(p != null)` narrows `p`. |
| `@panic("message")` | Panics with the message. Its type is `noreturn`. |
| `unreachable` | Panics with `reached unreachable code`. Its type is `noreturn`. |

Messages must be constant strings. In `comptime` evaluation, each of these is a compile-time error instead. Under `oc test`, each test runs in its own process, so a panicking test is reported as `FAIL (panicked)` without stopping subsequent tests.

### Generics
---
Functions, structs, enums, and struct methods accept compile-time generic parameter lists in square brackets (`[T]`, `[T, U]`, `[T, N: usize]`, or `[const N: usize]`):

```octopus
pub struct FixedBuf[T, N: usize] {
    data: [N]T,
    pub fn capacity(self) -> usize { return N }
}

fn max[T](a: T, b: T) -> T {
    if a > b { return a }
    return b
}
```

- **Monomorphization**: each distinct `(template, arguments)` pair is instantiated and checked once on concrete types in the defining module's scope, with zero runtime overhead.
- **Inference**: generic arguments on function and method calls are inferred left-to-right from call arguments when omitted (e.g. `max(3, 4)`), or passed explicitly (`max[u8](3, 4)`, `v.map[i64](x)`). An argument the call's arguments leave open, or tie only to an untyped literal, is taken from the type the result is expected to have: a binding's or field's declared type, the enclosing function's return type, the parameter it is passed to, or the target of an assignment (`let p: Point = make()`, `let b: u8 = id(200)`). A generic call passed straight to a parameter of type `T` gets that hint too (`let p: Point = id(make())`).
- **Identity & Reflection**: instantiations with identical canonical arguments are the same type across modules, and `@type_name(Vec[i64])` evaluates to `"Vec[i64]"`.
- **Safety**: borrow checking, escape analysis, privacy, checked integer arithmetic, and bounds checks run unchanged on every concrete instantiation. Errors inside generic bodies attach `in instantiation of '...' requested here` notes.
- **Bounds**: a type parameter can require interfaces: `fn sort[T: Ord](xs: []mut T)`, `struct Map[K: Hash + Eq, V]`, `fn sum[I: Iterator[i64]](it: I)`. Each use is checked where the generic is instantiated: `type 'P' does not implement interface 'Ord'`, with a note pointing at the bound. The body is still checked on each concrete type, so it can use whatever that type provides.

### Interfaces
---
An interface names a set of methods. A type implements it with an `impl` block, and the interface can then be used as a generic bound (static dispatch) or behind a `*dyn` pointer (dynamic dispatch).

```octopus
pub interface Writer {
    fn write(mut self, bytes: []u8) -> usize ! IoError
}

pub interface Iterator[T] {
    fn next(mut self) -> ?T
}

impl Writer for ByteBuf {
    fn write(mut self, bytes: []u8) -> usize ! IoError {
        if not self.push_bytes(bytes) { return IoError.OutOfMemory }
        return bytes.len
    }
}

impl[T] Iterator[*T] for SliceIter[T] {
    fn next(mut self) -> ?*T { ... }
}

fn log(w: *mut dyn Writer, msg: str) { ... }   // dynamic dispatch
fn largest[T: Ord](xs: []T) -> T { ... }        // static dispatch through a bound
```

**Declarations** | An interface lists method signatures without bodies. A method has a receiver (`self`, `mut self` or `take self`) or none (a static function such as `fn default() -> Self`). `Self` names the implementing type. Interfaces can be generic (`Iterator[T]`) and are private to their module unless `pub`. Interface methods can't be generic or named `deinit`.\
**Impls** | `impl Iface for Type { ... }` gives a body for every interface method, with the same signature after replacing `Self` and the interface's type arguments; missing and extra methods are errors (helper methods belong in the type itself). Generic types use generic impls: `impl[T] Iface[*T] for SliceIter[T]`. An impl is never `pub`: it is usable wherever both the interface and the type are visible.\
**Coherence** | An impl must live in the module that declares the interface or the module that declares the type, and a type implements an interface at most once (generic impls that could overlap conflict). An impl for every type at once (`impl[T] Iface for T`) is not supported.\
**Calls** | `x.m(...)` looks for an inherent method of the type first, then for a method of an interface the type implements; if two implemented interfaces both provide `m`, the call is ambiguous. Static functions are called on the type (`Rect.default()`, or `T.default()` inside generic code). Calls through impls are direct calls, with no runtime cost.\
**`dyn` pointers** | `*dyn I` and `*mut dyn I` point to a value of any type implementing `I`, together with a table of that type's methods. They are made by implicit conversion (`let w: *mut dyn Writer = &mut buf`), and method calls on them go through the table. A `dyn` pointer is borrow-checked like any other pointer. `dyn I` itself is not a type; neither is a bare interface name (`fn f(w: Writer)` is an error).\
**Object safety** | An interface can be used with `dyn` only if every method has a `self` or `mut self` receiver (no `take self`, no static functions) and `Self` appears nowhere else in the method's signature.

**Built-in interfaces** | Predeclared in every module:

```octopus
pub enum Ordering { Less, Equal, Greater }
pub interface Eq { fn eq(self, other: *Self) -> bool }
pub interface Ord { fn cmp(self, other: *Self) -> Ordering }
pub interface Hash { fn hash(self) -> u64 }
pub interface Iterator[T] { fn next(mut self) -> ?T }
```

Integers, `bool` and `str` implement `Eq`, `Ord` and `Hash`; `f32` and `f64` implement `Eq`. For a struct or enum, `a == b` and `a != b` call `Eq.eq`, and `a < b`, `a <= b`, `a > b`, `a >= b` call `Ord.cmp`; both operands are borrowed, so a temporary owning value can't be compared directly. `Iterator[T]` drives `for x in it` (see Loops).

**`@derive`** | `@derive(Eq, Ord, Hash)` (any subset) on a struct or enum writes the impls: `Eq` compares every field (or the variant and its payloads), `Ord` compares fields in declaration order (enums: by variant order, then payloads), and `Hash` combines the hashes of the fields. Every field or payload must implement the interface being derived.

```octopus
@derive(Eq, Ord, Hash)
struct Version { major: u32, minor: u32 }

let floor = Version { major: 1, minor: 2 }
if latest >= floor { enable_feature() }
```

### Grammar (EBNF)
---
```ebnf
Program        = { Item } ;
Item           = [ Attrs ] [ "pub" ] ( ImportDecl | FnDecl | ExternFnDecl
                 | StructDecl | EnumDecl | ErrorDecl | ConstDecl | TypeAlias
                 | InterfaceDecl ) | ImplDecl ;

ImportDecl     = "import" Ident { "." Ident } [ "as" Ident ] Term ;
FnDecl         = "fn" Ident [ GenericParams ] "(" [ ParamList ] ")" [ "->" Type ] Block ;
ExternFnDecl   = "extern" [ StringLit ] "fn" Ident "(" [ ParamList ] ")" [ "->" Type ] Term ;
GenericParams  = "[" GenericParam { "," GenericParam } [ "," ] "]" ;
GenericParam   = [ "const" ] Ident ":" Type | Ident [ ":" Bound { "+" Bound } ] ;
Bound          = PathType [ "[" GenericArgs "]" ] ;
ParamList      = Param { "," Param } [ "," ] ;
Param          = [ "mut" | "take" ] "self" | Ident ":" Type ;

StructDecl     = [ "extern" ] "struct" Ident [ GenericParams ] "{" { FieldDecl | FnDecl } "}" ;
FieldDecl      = [ "pub" ] Ident ":" Type [ "=" Expr ] [ "," | Term ] ;
EnumDecl       = "enum" Ident [ GenericParams ] "{" { Ident [ "(" TypeList ")" ] [ "," | Term ] } "}" ;
ErrorDecl      = "error" Ident "{" { Ident [ "," | Term ] } "}" ;
ConstDecl      = "const" Ident [ ":" Type ] "=" Expr Term ;
TypeAlias      = "type" Ident "=" Type Term ;
InterfaceDecl  = "interface" Ident [ GenericParams ] "{" { FnSig } "}" ;
FnSig          = "fn" Ident "(" [ ParamList ] ")" [ "->" Type ] Term ;
ImplDecl       = "impl" [ GenericParams ] Bound "for" Type "{" { FnDecl } "}" ;

Type           = "?" Type | "!" Type | "*" [ "mut" ] [ "dyn" ] Type | "[*]" [ "mut" ] Type
               | "[]" [ "mut" ] Type | "[" Expr "]" Type
               | "fn" "(" [ TypeList ] ")" [ "->" Type ]
               | PathType [ "[" GenericArgs "]" ] [ "!" Type ] ;

Block          = "{" { Stmt } "}" ;
Stmt           = LetStmt | VarStmt | ConstDecl | WithStmt | ComptimeIfStmt
               | ComptimeAssertStmt | ReturnStmt | DeferStmt | AssertStmt
               | IfStmt | [ Label ] ( WhileStmt | ForStmt | LoopStmt ) | MatchStmt
               | BreakStmt | ContinueStmt | UnsafeBlock | Block | ExprStmt ;

LetStmt        = "let" Ident [ ":" Type ] "=" Expr Term ;
VarStmt        = "var" Ident [ ":" Type ] [ "=" Expr ] Term ;
WithStmt       = "with" Ident "=" Expr Block ;
ReturnStmt     = "return" [ Expr ] Term ;
DeferStmt      = ( "defer" | "errdefer" ) ( Block | Stmt ) ;
AssertStmt     = "assert" "(" Expr [ "," StringLit ] ")" Term ;
IfStmt         = "if" ( "let" Ident "=" Expr | Expr ) Block [ "else" ( IfStmt | Block ) ] ;
Label          = Ident ":" ;
WhileStmt      = "while" ( "let" Ident "=" Expr | Expr ) Block ;
ForStmt        = "for" [ Ident "," ] Ident "in" Expr Block ;
LoopStmt       = "loop" Block ;
BreakStmt      = "break" [ Ident ] [ Expr ] Term ;
ContinueStmt   = "continue" [ Ident ] Term ;
MatchStmt      = "match" Expr "{" { Pattern "=>" ( Block | Expr Term ) } "}" ;
UnsafeBlock    = "unsafe" Block ;
(* As expressions, these take the value of their last expression (or of `break value`): *)
ValueExpr      = IfStmt | MatchStmt | [ Label ] LoopStmt | UnsafeBlock | Block ;
ArrayLit       = "[" [ Expr { "," Expr } [ "," ] ] "]" | "[" Expr ";" Expr "]" ;
SliceExpr      = Expr "[" [ Expr ] ".." [ Expr ] "]" ;
ExprStmt       = Expr [ AssignOp Expr ] Term ;
Term           = ";" | Newline | (? before "}" or EOF ?) ;
```
