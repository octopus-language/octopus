## Standard Library (`std`)

Core standard library modules written in Octopus under `std/`.

### Importing `std`
---
```octopus
import std.io
import std.os
import std.fs
import std.process
import std.mem
import std.vec
import std.map
import std.fmt
import std.sort
import std.soa
import std.str as strings // alias avoids shadowing the built-in `str` type
import std.testing
```

The built-in interfaces `Eq`, `Ord`, `Hash`, and `Iterator[T]` and the `Ordering` enum need no import (see [SPEC.md](SPEC.md#interfaces)).

> [!NOTE]
> `oc` automatically finds `std/` relative to the repository root, current working directory, or parent of `examples/`. From elsewhere, pass `-I <path-to-octopus-root>`.

### `std.os`
---
Process arguments, environment variables, and exit control ([std/os.oct](../std/os.oct)).

| Function | Signature |
| --- | --- |
| `args` | `fn args() -> []str` (UTF-8 command-line arguments; converted from UTF-16 on Windows) |
| `env` | `fn env(name: str) -> ?str` |
| `exit` | `fn exit(code: i32) -> noreturn` (flushes C stdio buffers before exiting) |
| `write_stderr` | `fn write_stderr(text: str)` |

### `std.fs`
---
File I/O returning `FsError` error unions and safe length-bounded C-string conversion helpers ([std/fs.oct](../std/fs.oct)).

```octopus
pub error FsError {
    NotFound, PermissionDenied, AlreadyExists, InvalidPath,
    ReadFailed, WriteFailed, OutOfMemory, Failed,
}
```

#### `File` (move-only resource implementing `deinit`, `io.Writer`, and `io.Reader`)
| Method | Signature |
| --- | --- |
| `open` / `create` / `append` | `fn open(path: str) -> File ! FsError` (same for `create`, `append`) |
| `read_some` | `fn read_some(mut self, buf: []mut u8) -> usize ! FsError` |
| `read_to_end` | `fn read_to_end(mut self, out: *mut vec.ByteBuf) -> usize ! FsError` |
| `write_all` | `fn write_all(mut self, bytes: []u8) -> void ! FsError` |
| `flush` | `fn flush(mut self) -> void ! FsError` |
| `close` / `deinit` | `fn close(take self) -> void ! FsError` / `fn deinit(take self)` |

#### Whole-File & Path Helpers
| Function | Signature |
| --- | --- |
| `read_file` | `fn read_file(path: str) -> vec.ByteBuf ! FsError` |
| `write_file` | `fn write_file(path: str, bytes: []u8) -> void ! FsError` |
| `remove_file` | `fn remove_file(path: str) -> void ! FsError` |
| `exists` | `fn exists(path: str) -> bool` |
| `is_dir` | `fn is_dir(path: str) -> bool` |
| `real_path` | `fn real_path(path: str) -> vec.ByteBuf ! FsError` (absolute and canonical: `.`/`..` and symbolic links resolved; on Windows also letter case and junctions; the file must exist) |
| `list_dir` | `fn list_dir(path: str) -> DirList ! FsError` (entries sorted by name byte by byte, without `.` and `..`) |
| `to_cstr` | `fn to_cstr(s: str, buf: []mut u8) -> ?[]u8` (rejects embedded NULs and overflow) |
| `cstr_bytes` | `fn cstr_bytes(bytes: []u8) -> []u8` (prefix before the first NUL byte) |

#### `DirList` (move-only, from `list_dir`)
| Method | Signature |
| --- | --- |
| `len` | `fn len(self) -> usize` |
| `name` | `fn name(self, i: usize) -> str` (the entry's name, not a full path) |
| `is_dir` | `fn is_dir(self, i: usize) -> bool` |
| `deinit` | `fn deinit(take self)` |

### `std.process`
---
Running other programs and waiting for their exit status ([std/process.oct](../std/process.oct)). Both functions flush C stdio buffers first, so earlier output appears before the child's.

```octopus
pub error ProcessError { NotFound, InvalidArgument, OutOfMemory, Failed }
```

| Function | Signature |
| --- | --- |
| `run` | `fn run(argv: []str) -> i32 ! ProcessError` (runs `argv[0]`, searched for in `PATH`, with no shell, so arguments need no quoting; on POSIX a program that cannot start exits with 127) |
| `shell` | `fn shell(cmd: str) -> i32 ! ProcessError` (runs `cmd` through `cmd.exe` or `/bin/sh`) |

### `std.io`
---
Buffered standard output, unbuffered standard error, standard input, and the `Writer` / `Reader` interfaces ([std/io.oct](../std/io.oct)).

| Function | Signature |
| --- | --- |
| `putc` / `flush` | `fn putc(b: u8)` / `fn flush()` |
| `write_stdout` / `write_stderr` | `fn write_stdout(bytes: []u8)` / `fn write_stderr(bytes: []u8) -> bool` |
| `read_stdin` | `fn read_stdin(buf: []mut u8) -> ?usize` |
| `print` / `println` | `fn print(s: str)` / `fn println(s: str)` |
| `eprint` / `eprintln` | `fn eprint(s: str)` / `fn eprintln(s: str)` |
| `print_u64` / `println_u64` | `fn print_u64(n: u64)` / `fn println_u64(n: u64)` |
| `print_i64` / `println_i64` | `fn print_i64(n: i64)` / `fn println_i64(n: i64)` |
| `print_bool` / `println_bool` | `fn print_bool(b: bool)` / `fn println_bool(b: bool)` |

#### `Writer` and `Reader`
```octopus
pub error IoError { WriteFailed, ReadFailed, OutOfMemory }

pub interface Writer {
    fn write(mut self, bytes: []u8) -> usize ! IoError
}

pub interface Reader {
    fn read(mut self, buf: []mut u8) -> usize ! IoError
}
```

| Type | Implements | Target |
| --- | --- | --- |
| `io.Stdout` (`io.Stdout.new()`) | `Writer` | Buffered standard output |
| `io.Stderr` (`io.Stderr.new()`) | `Writer` | Unbuffered standard error |
| `io.Stdin` (`io.Stdin.new()`) | `Reader` | Standard input |
| `vec.ByteBuf` | `Writer` | Appends bytes to the buffer (`IoError.OutOfMemory` on failure) |
| `fs.File` | `Writer`, `Reader` | Open file handle |

### `std.mem`
---
Byte slice helpers, ownership utilities, the `Allocator` interface, `Heap`, `Arena`, and `FixedBuffer` ([std/mem.oct](../std/mem.oct)).

#### Functions
| Function | Signature |
| --- | --- |
| `copy_bytes` | `fn copy_bytes(dst: []mut u8, src: []u8) -> usize` |
| `zero_bytes` | `fn zero_bytes(dst: []mut u8)` |
| `eq_bytes` | `fn eq_bytes(a: []u8, b: []u8) -> bool` |
| `replace` | `fn replace[T](dst: *mut T, value: T) -> T` |
| `take` | `fn take[T](dst: *mut ?T) -> ?T` |
| `swap` | `fn swap[T](a: *mut T, b: *mut T)` |

#### `Allocator`
All methods take shared `self` so multiple containers can borrow one allocator concurrently; escape analysis keeps allocator-backed containers inside the allocator's `with` scope.

```octopus
pub interface Allocator {
    fn alloc(self, size: usize) -> ?[]mut u8
    fn resize(self, block: []mut u8, new_size: usize) -> ?[]mut u8
    fn free(self, block: []mut u8)
}
```

| Allocator | Description |
| --- | --- |
| `Heap` (`Heap.new()`) | C heap (`malloc` / `realloc` / `free`) |
| `Arena` (`Arena.new(capacity)`) | Move-only bump allocator (`alloc_bytes`, `alloc_zeroed`, `alloc_i64`, `alloc_str_copy`, `reset`, `used`, `remaining`, `deinit`) |
| `FixedBuffer` (`FixedBuffer.new(buf)`) | Bump allocator over a caller-provided `[]mut u8` slice (`alloc_bytes`, `used`, `reset`; no heap use) |

### `std.vec`
---
Move-only growable containers implementing `deinit(take self)` ([std/vec.oct](../std/vec.oct)). Default constructors use the C heap; `new_in(al)` / `with_capacity_in(cap, al)` allocate from any `*dyn mem.Allocator` and borrow it. When `@needs_deinit(T)` is true, `Vec[T]` deinits elements on `deinit`, `clear`, overwriting `set`, and failed `push`.

#### `Vec[T]` (and alias `VecI64 = Vec[i64]`)
| Method | Signature |
| --- | --- |
| `new` / `new_in` | `fn new() -> Vec[T]` / `fn new_in(al: *dyn mem.Allocator) -> Vec[T]` |
| `with_capacity` / `with_capacity_in` | `fn with_capacity(cap: usize) -> Vec[T]` / `fn with_capacity_in(cap: usize, al: *dyn mem.Allocator) -> Vec[T]` |
| `reserve` | `fn reserve(mut self, needed: usize) -> bool` |
| `push` / `pop` | `fn push(mut self, value: T) -> bool` / `fn pop(mut self) -> ?T` |
| `get` / `get_mut` | `fn get(self, idx: usize) -> ?*T` / `fn get_mut(mut self, idx: usize) -> ?*mut T` |
| `set` | `fn set(mut self, idx: usize, value: T) -> bool` |
| `len` | `fn len(self) -> usize` |
| `as_slice` / `as_mut_slice` | `fn as_slice(self) -> []T` / `fn as_mut_slice(mut self) -> []mut T` |
| `iter` | `fn iter(self) -> SliceIter[T]` |
| `clear` / `deinit` | `fn clear(mut self)` / `fn deinit(take self)` |

#### `SliceIter[T]`
Walks a slice front to back and implements `Iterator[*T]`: `for p in v.iter() { total += p.* }`.

#### `ByteBuf` (wrapper over `Vec[u8]`, implements `io.Writer`)
Methods: `new`, `new_in`, `with_capacity`, `reserve`, `push`, `push_str`, `push_bytes`, `len`, `as_slice`, `as_str`, `clear`, `deinit`.

### `std.map`
---
Generic open-addressing hash map `HashMap[K: Hash + Eq, V]` ([std/map.oct](../std/map.oct)). Supports custom allocators (`new_in`, `with_capacity_in`), zero-sized values (`HashMap[K, ()]` as a set), and move-only owning keys/values (`@needs_deinit`).

| Method | Signature |
| --- | --- |
| `new` / `new_in` | `fn new() -> HashMap[K, V]` / `fn new_in(al: *dyn mem.Allocator) -> HashMap[K, V]` |
| `with_capacity` / `with_capacity_in` | `fn with_capacity(cap: usize) -> HashMap[K, V]` / `fn with_capacity_in(cap: usize, al: *dyn mem.Allocator) -> HashMap[K, V]` |
| `reserve` | `fn reserve(mut self, additional: usize) -> bool` |
| `insert` | `fn insert(mut self, key: K, value: V) -> bool` |
| `get` / `get_mut` | `fn get(self, key: *K) -> ?*V` / `fn get_mut(mut self, key: *K) -> ?*mut V` |
| `contains` | `fn contains(self, key: *K) -> bool` |
| `remove` | `fn remove(mut self, key: *K) -> ?V` |
| `len` / `is_empty` / `capacity` | `fn len(self) -> usize` / `fn is_empty(self) -> bool` / `fn capacity(self) -> usize` |
| `iter` | `fn iter(self) -> MapIter[K, V]` (implements `Iterator[(*K, *V)]`) |
| `clear` / `deinit` | `fn clear(mut self)` / `fn deinit(take self)` |

### `std.fmt`
---
Compile-time-checked formatting to any `io.Writer` plus shortest round-trip float formatting ([std/fmt.oct](../std/fmt.oct)).

```octopus
pub interface Format {
    fn format(self, w: *mut dyn io.Writer) -> bool
}
```

Implemented for all integer types, `f32`, `f64`, `bool`, `str`, `anyerror`, and `fmt.Hex` (`fmt.hex(n)`).

#### Formatted Output
Pass multiple values as a tuple `(a, b)`, a single value directly, or `()` for no values. Escape literal braces as `{{` and `}}`. Constant format strings are validated at compile time against the argument count and `Format` implementations.

| Function | Signature |
| --- | --- |
| `write` | `fn write[T](w: *mut dyn io.Writer, f: str, args: T) -> bool` |
| `print` / `println` | `fn print[T](f: str, args: T)` / `fn println[T](f: str, args: T)` |
| `eprint` | `fn eprint[T](f: str, args: T)` |
| `to_string` | `fn to_string[T](f: str, args: T) -> vec.ByteBuf` |
| `hex` | `fn hex(value: u64) -> Hex` |

#### Low-Level Writers
| Function | Signature |
| --- | --- |
| `write_bytes` | `fn write_bytes(w: *mut dyn io.Writer, bytes: []u8) -> bool` |
| `write_str` / `write_byte` | `fn write_str(w: *mut dyn io.Writer, s: str) -> bool` / `fn write_byte(w: *mut dyn io.Writer, b: u8) -> bool` |
| `write_u64` / `write_i64` | `fn write_u64(w: *mut dyn io.Writer, n: u64) -> bool` / `fn write_i64(w: *mut dyn io.Writer, n: i64) -> bool` |
| `write_f64` / `write_f32` | `fn write_f64(w: *mut dyn io.Writer, x: f64) -> bool` / `fn write_f32(w: *mut dyn io.Writer, x: f32) -> bool` |
| `write_hex` / `write_bool` | `fn write_hex(w: *mut dyn io.Writer, n: u64) -> bool` / `fn write_bool(w: *mut dyn io.Writer, b: bool) -> bool` |

### `std.sort`
---
Sorting and binary search for any `T: Ord` ([std/sort.oct](../std/sort.oct)).

| Function | Signature |
| --- | --- |
| `sort` | `fn sort[T: Ord](xs: []mut T)` (in-place heapsort; supports owning elements) |
| `is_sorted` | `fn is_sorted[T: Ord](xs: []T) -> bool` |
| `binary_search` | `fn binary_search[T: Ord](xs: []T, target: *T) -> ?usize` |
| `lower_bound` | `fn lower_bound[T: Ord](xs: []T, target: *T) -> usize` |

### `std.soa`
---
Generic Structure-of-Arrays containers (`Soa2[A, B]`, `Soa3[A, B, C]`) keeping parallel fields in separate contiguous arrays ([std/soa.oct](../std/soa.oct)). Supports allocators (`new_in`) and move-only owning element types.

Methods on `Soa2[A, B]` (and corresponding 3-column methods on `Soa3[A, B, C]`):
`new`, `new_in`, `with_capacity`, `reserve`, `push`, `pop` (`?(A, B)`), `get` (`?(*A, *B)`), `len`, `is_empty`, `as_a`/`as_b`, `as_a_mut`/`as_b_mut`, `clear`, `deinit`.

### `std.str`
---
UTF-8 string utilities, iterators, integer parsing, and `StringBuilder` (alias for `vec.ByteBuf`) ([std/str.oct](../std/str.oct)).

| Function / Type | Signature |
| --- | --- |
| `StringBuilder` | `type StringBuilder = vec.ByteBuf` |
| `eq` | `fn eq(a: str, b: str) -> bool` |
| `starts_with` / `ends_with` | `fn starts_with(s: str, prefix: str) -> bool` / `fn ends_with(s: str, suffix: str) -> bool` |
| `find` / `rfind` / `contains` | `fn find(s: str, needle: str) -> ?usize` / `fn rfind(s: str, needle: str) -> ?usize` / `fn contains(s: str, needle: str) -> bool` |
| `find_byte` / `contains_byte` | `fn find_byte(s: str, needle: u8) -> ?usize` / `fn contains_byte(s: str, needle: u8) -> bool` |
| `trim` / `trim_start` / `trim_end` | `fn trim(s: str) -> str` (ASCII whitespace) |
| `split` / `split_byte` / `lines` | Return iterators implementing `Iterator[str]` (`Split`, `SplitByte`, `Lines`) |
| `chars` / `char_count` | `fn chars(s: str) -> Chars` (`Iterator[u32]`) / `fn char_count(s: str) -> usize` |
| `utf8_decode` / `is_valid_utf8` | `fn utf8_decode(s: str, pos: usize) -> (u32, usize)` / `fn is_valid_utf8(bytes: []u8) -> bool` |
| `parse_u64` / `parse_i64` | `fn parse_u64(s: str) -> ?u64` / `fn parse_i64(s: str) -> ?i64` |

### `std.testing`
---
Assertion helpers for `oc test` ([std/testing.oct](../std/testing.oct)). Use `oc test -k <filter> <file.oct>` to run only tests whose name contains `<filter>`.

| Function | Signature |
| --- | --- |
| `expect` / `expect_msg` | `fn expect(cond: bool)` / `fn expect_msg(cond: bool, msg: str)` |
| `expect_true` / `expect_false` | `fn expect_true(cond: bool)` / `fn expect_false(cond: bool)` |
| `expect_eq` / `expect_ne` | `fn expect_eq[T: Eq](actual: T, expected: T)` / `fn expect_ne[T: Eq](actual: T, unexpected: T)` |
| `expect_eq_fmt` | `fn expect_eq_fmt[T: Eq + fmt.Format](actual: T, expected: T)` |
| `expect_str_eq` | `fn expect_str_eq(actual: str, expected: str)` |
| `expect_null` / `expect_some` | `fn expect_null[T](val: ?T)` / `fn expect_some[T](val: ?T) -> T` |
| `expect_ok` / `expect_err` | `fn expect_ok[T](val: !T) -> T` / `fn expect_err[T](val: !T) -> anyerror` |
| `fail` | `fn fail(msg: str) -> noreturn` |
