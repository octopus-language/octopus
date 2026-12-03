## Standard Library (`std`)

Minimal core modules written in Octopus under `std/`.

### Importing `std`
---
```octopus
import std.io
import std.mem
import std.vec
import std.fmt
import std.str as strings // alias avoids shadowing the built-in `str` type
```

> [!NOTE]
> `oc` automatically finds `std/` relative to the repository root, current working directory, or parent of `examples/`. From elsewhere, pass `-I <path-to-octopus-root>`.

### `std.io`
---
Console output helpers ([std/io.oct](../std/io.oct)).

| Function | Signature |
| --- | --- |
| `putc` | `fn putc(b: u8)` |
| `print` / `println` | `fn print(s: str)` / `fn println(s: str)` |
| `print_u64` / `println_u64` | `fn print_u64(n: u64)` / `fn println_u64(n: u64)` |
| `print_i64` / `println_i64` | `fn print_i64(n: i64)` / `fn println_i64(n: i64)` |
| `print_bool` / `println_bool` | `fn print_bool(b: bool)` / `fn println_bool(b: bool)` |

### `std.mem`
---
Byte slice helpers and bump-allocated scoped `Arena` ([std/mem.oct](../std/mem.oct)).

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
| `clear` / `deinit` | `fn clear(mut self)` / `fn deinit(take self)` |

#### `ByteBuf` (thin wrapper over `Vec[u8]`)
| Method | Signature |
| --- | --- |
| `new` / `with_capacity` | `fn new() -> ByteBuf` / `fn with_capacity(cap: usize) -> ByteBuf` |
| `reserve` | `fn reserve(mut self, needed: usize) -> bool` |
| `push` / `push_str` | `fn push(mut self, b: u8) -> bool` / `fn push_str(mut self, s: str) -> bool` |
| `len` | `fn len(self) -> usize` |
| `as_slice` / `as_str` | `fn as_slice(self) -> []u8` / `fn as_str(self) -> str` |
| `clear` / `deinit` | `fn clear(mut self)` / `fn deinit(take self)` |

### `std.fmt`
---
Formatting writers targeting `*mut vec.ByteBuf` ([std/fmt.oct](../std/fmt.oct)).

| Function | Signature |
| --- | --- |
| `write_str` / `write_byte` | `fn write_str(buf: *mut vec.ByteBuf, s: str) -> bool` / `fn write_byte(buf: *mut vec.ByteBuf, b: u8) -> bool` |
| `write_u64` / `write_i64` | `fn write_u64(buf: *mut vec.ByteBuf, n: u64) -> bool` / `fn write_i64(buf: *mut vec.ByteBuf, n: i64) -> bool` |
| `write_hex` / `write_bool` | `fn write_hex(buf: *mut vec.ByteBuf, n: u64) -> bool` / `fn write_bool(buf: *mut vec.ByteBuf, b: bool) -> bool` |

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
