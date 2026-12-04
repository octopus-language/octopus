## Standard Library (`std`)

Minimal core modules written in Octopus under `std/`.

### Importing `std`
---
```octopus
import std.io
import std.mem
import std.vec
import std.fmt
import std.sort
import std.str as strings // alias avoids shadowing the built-in `str` type
```

The built-in interfaces `Eq`, `Ord`, `Hash` and `Iterator[T]` and the `Ordering` enum need no import (see [SPEC.md](SPEC.md#interfaces)).

> [!NOTE]
> `oc` automatically finds `std/` relative to the repository root, current working directory, or parent of `examples/`. From elsewhere, pass `-I <path-to-octopus-root>`.

### `std.io`
---
Console output helpers and the `Writer` interface ([std/io.oct](../std/io.oct)).

| Function | Signature |
| --- | --- |
| `putc` | `fn putc(b: u8)` |
| `print` / `println` | `fn print(s: str)` / `fn println(s: str)` |
| `print_u64` / `println_u64` | `fn print_u64(n: u64)` / `fn println_u64(n: u64)` |
| `print_i64` / `println_i64` | `fn print_i64(n: i64)` / `fn println_i64(n: i64)` |
| `print_bool` / `println_bool` | `fn print_bool(b: bool)` / `fn println_bool(b: bool)` |

#### `Writer`
A byte sink. `write` takes a prefix of `bytes` and returns how many bytes it took (`std.fmt.write_bytes` retries until everything is written).

```octopus
pub error IoError { WriteFailed, OutOfMemory }

pub interface Writer {
    fn write(mut self, bytes: []u8) -> usize ! IoError
}
```

| Implemented by | Writes to |
| --- | --- |
| `io.Stdout` (`io.Stdout.new()`) | Standard output |
| `vec.ByteBuf` | The end of the buffer (fails with `IoError.OutOfMemory`) |

### `std.mem`
---
Byte slice helpers, the `Allocator` interface and the bump-allocated scoped `Arena` ([std/mem.oct](../std/mem.oct)).

#### Functions
| Function | Signature |
| --- | --- |
| `copy_bytes` | `fn copy_bytes(dst: []mut u8, src: []u8) -> usize` |
| `zero_bytes` | `fn zero_bytes(dst: []mut u8)` |
| `eq_bytes` | `fn eq_bytes(a: []u8, b: []u8) -> bool` |
| `replace` | `fn replace[T](dst: *mut T, value: T) -> T` |
| `take` | `fn take[T](dst: *mut ?T) -> ?T` |
| `swap` | `fn swap[T](a: *mut T, b: *mut T)` |

#### `Arena`
Use with `with arena = mem.Arena.new(bytes) { ... }` for automatic `deinit()` and compile-time escape checking. Allocation borrows the arena immutably, so several allocations can be live at once; `reset` takes `mut self` and `deinit` takes `take self`, so both are rejected at compile time while any allocation is still in use.

| Method | Signature |
| --- | --- |
| `new` | `fn new(capacity: usize) -> Arena` |
| `alloc_bytes` | `fn alloc_bytes(self, size: usize) -> ?[]mut u8` |
| `alloc_zeroed` | `fn alloc_zeroed(self, size: usize) -> ?[]mut u8` |
| `alloc_i64` | `fn alloc_i64(self, count: usize) -> ?[]mut i64` |
| `alloc_str_copy` | `fn alloc_str_copy(self, s: str) -> ?str` |
| `reset` | `fn reset(mut self)` |
| `used` / `remaining` | `fn used(self) -> usize` / `fn remaining(self) -> usize` |
| `deinit` | `fn deinit(take self)` |

#### `Allocator`
A source of memory blocks. A block stays valid until the allocator that returned it is reset or destroyed; there is no per-block free. `Arena` implements it (`alloc` is `alloc_bytes`), so code can take any allocator: `fn build(al: *dyn mem.Allocator)` or `fn build[A: mem.Allocator](al: *A)`.

```octopus
pub interface Allocator {
    fn alloc(self, size: usize) -> ?[]mut u8 // `size` bytes aligned to 8, or null when out of memory
}
```

### `std.str`
---
UTF-8 string slice inspection and integer parsing ([std/str.oct](../std/str.oct)).

| Function | Signature |
| --- | --- |
| `eq` | `fn eq(a: str, b: str) -> bool` |
| `starts_with` / `ends_with` | `fn starts_with(s: str, prefix: str) -> bool` / `fn ends_with(s: str, suffix: str) -> bool` |
| `find_byte` / `contains_byte` | `fn find_byte(s: str, needle: u8) -> ?usize` / `fn contains_byte(s: str, needle: u8) -> bool` |
| `parse_u64` / `parse_i64` | `fn parse_u64(s: str) -> ?u64` / `fn parse_i64(s: str) -> ?i64` |

### `std.vec`
---
Move-only growable heap containers implementing `deinit(take self)` for `with` ([std/vec.oct](../std/vec.oct)). When `@needs_deinit(T)` is true, `Vec[T]` deinits its elements on `deinit`, `clear`, and overwriting `set` (and on allocation failure in `push`).

#### `Vec[T]` (and alias `VecI64 = Vec[i64]`)
| Method | Signature |
| --- | --- |
| `new` / `with_capacity` | `fn new() -> Vec[T]` / `fn with_capacity(cap: usize) -> Vec[T]` |
| `reserve` | `fn reserve(mut self, needed: usize) -> bool` |
| `push` / `pop` | `fn push(mut self, value: T) -> bool` / `fn pop(mut self) -> ?T` |
| `get` / `get_mut` | `fn get(self, idx: usize) -> ?*T` / `fn get_mut(mut self, idx: usize) -> ?*mut T` |
| `set` | `fn set(mut self, idx: usize, value: T) -> bool` |
| `len` | `fn len(self) -> usize` |
| `as_slice` / `as_mut_slice` | `fn as_slice(self) -> []T` / `fn as_mut_slice(mut self) -> []mut T` |
| `iter` | `fn iter(self) -> SliceIter[T]` |
| `clear` / `deinit` | `fn clear(mut self)` / `fn deinit(take self)` |

#### `SliceIter[T]`
Walks a slice front to back and implements `Iterator[*T]`, yielding a pointer to each element: `for p in v.iter() { total += p.* }`. Create one with `SliceIter[T].new(items: []T)` or `Vec.iter()`.

#### `ByteBuf` (thin wrapper over `Vec[u8]`, implements `io.Writer`)
| Method | Signature |
| --- | --- |
| `new` / `with_capacity` | `fn new() -> ByteBuf` / `fn with_capacity(cap: usize) -> ByteBuf` |
| `reserve` | `fn reserve(mut self, needed: usize) -> bool` |
| `push` / `push_str` | `fn push(mut self, b: u8) -> bool` / `fn push_str(mut self, s: str) -> bool` |
| `push_bytes` | `fn push_bytes(mut self, bytes: []u8) -> bool` |
| `len` | `fn len(self) -> usize` |
| `as_slice` / `as_str` | `fn as_slice(self) -> []u8` / `fn as_str(self) -> str` |
| `clear` / `deinit` | `fn clear(mut self)` / `fn deinit(take self)` |

### `std.fmt`
---
Text formatting into any `io.Writer` ([std/fmt.oct](../std/fmt.oct)). Each function returns false if the writer fails. Pass `&mut buf` for a `vec.ByteBuf`, `&mut out` for an `io.Stdout`, or any other writer.

| Function | Signature |
| --- | --- |
| `write_bytes` | `fn write_bytes(w: *mut dyn io.Writer, bytes: []u8) -> bool` |
| `write_str` / `write_byte` | `fn write_str(w: *mut dyn io.Writer, s: str) -> bool` / `fn write_byte(w: *mut dyn io.Writer, b: u8) -> bool` |
| `write_u64` / `write_i64` | `fn write_u64(w: *mut dyn io.Writer, n: u64) -> bool` / `fn write_i64(w: *mut dyn io.Writer, n: i64) -> bool` |
| `write_hex` / `write_bool` | `fn write_hex(w: *mut dyn io.Writer, n: u64) -> bool` / `fn write_bool(w: *mut dyn io.Writer, b: bool) -> bool` |

#### Example
```octopus
import std.io
import std.vec
import std.fmt

fn main() -> i32 {
    with buf = vec.ByteBuf.new() {
        let _ = fmt.write_str(&mut buf, "value=")
        let _ = fmt.write_i64(&mut buf, -42)
        let _ = fmt.write_str(&mut buf, " hex=")
        let _ = fmt.write_hex(&mut buf, 48879)
        io.println(buf.as_str())
    }
    return 0
}
```

### `std.sort`
---
Sorting for any element type that implements `Ord` ([std/sort.oct](../std/sort.oct)).

| Function | Signature |
| --- | --- |
| `sort` | `fn sort[T: Ord](xs: []mut T)` |
| `is_sorted` | `fn is_sorted[T: Ord](xs: []T) -> bool` |

`sort` orders `xs` ascending in place with heapsort: O(n log n) comparisons, no allocation, not stable. Elements are exchanged without copying, so owning element types work too.

```octopus
import std.sort

@derive(Eq, Ord)
struct Score { points: u32, name: str }

fn main() -> i32 {
    var xs: [3]Score = [Score { points: 9, name: "b" }, Score { points: 3, name: "a" }, Score { points: 9, name: "a" }]
    sort.sort(xs[..]) // (3, "a"), (9, "a"), (9, "b")
    return 0
}
```
