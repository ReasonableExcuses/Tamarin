# Tamarin Language Reference Specification

**Version:** 1.3.0  
**Target:** LLVM 19+ / C99 ABI (`Windows x86_64`, `Linux x86_64`, `macOS arm64`)  
**Classification:** Systems Programming Language Specification  

---

## 1. Syntax and Lexical Structure

Tamarin uses explicit C-family syntax for readability, zero-backtracking recursive descent parsing, and clean interoperability with C libraries.

### 1.1 Source Encoding, Comments, and Identifiers
- Source files are UTF-8 encoded with `.tmn` extension.
- Comments: `// single-line` and `/* multi-line */`.
- Identifiers match `[a-zA-Z_][a-zA-Z0-9_]*`.
- **Contextual keywords:** `tag`, `span`, `min`, and `max` may be used freely as ordinary variable, parameter, field, and function names (while keeping `parallel(reduction(min: x))` / `reduction(max: x)` working).
- Semicolons `;` terminate statements.

### 1.2 Visibility and Linkage Modifiers
- `public`: Exports a symbol to importing modules and package dependents.
- `static`: Marks top-level functions and globals with internal translation-unit linkage (`define internal` in LLVM IR). Cannot be combined with `@export` or `extern`.
- `extern "C"`: Declares an external C symbol.
- `@export`: Disables name mangling and exports the symbol for C ABI / shared-library consumers (`--emit-header` emits the matching C99 header).

```tamarin
static int helper(int x) {
    return x * 2;
}

public int add_doubled(int a, int b) {
    return helper(a) + helper(b);
}
```

---

## 2. Type System

### 2.1 Primitive Types
| Type | Representation | Bit Width | Description |
| :--- | :--- | :--- | :--- |
| `i8`, `u8`, `char`, `byte` | Signed / Unsigned Integer | 8 | Byte / 8-bit integer |
| `i16`, `u16`, `short` | Signed / Unsigned Integer | 16 | 16-bit integer |
| `int`, `i32`, `u32` | Signed / Unsigned Integer | 32 | Standard 32-bit integer |
| `i64`, `u64`, `long` | Signed / Unsigned Integer | 64 | 64-bit integer |
| `i128`, `u128` | Signed / Unsigned Integer | 128 | 128-bit integer |
| `isize`, `usize`, `size_t`, `ptrdiff_t` | Pointer-sized Integer | 64 | Platform word size |
| `float`, `f32` | IEEE-754 Single | 32 | Suffix `f` (e.g. `1.0f`) |
| `double`, `f64` | IEEE-754 Double | 64 | Default float literal (e.g. `1.0`) |
| `bool` | Boolean | 8 (`i1` IR) | `true` or `false` |
| `void` | Unit / Empty | 0 | No return value |

### 2.2 Type Aliases (`typedef`)
Both top-level and block-local scoped type aliases are supported:
```tamarin
typedef u32 Color32;

int main() {
    typedef u64 ByteCount;
    ByteCount n = sizeof(Color32); // 4
    return (int)n;
}
```

### 2.3 Arrays, Slices, References, and Raw Pointers
- **Fixed-size arrays:** `T[N]` or C-style `T name[N]`. Bounds-checked by default (with automatic Bounds Check Elimination on proven ranges).
- **Slices / views:** `T[]` and `const T[]` fat pointers exposing `.len` / `.length` and `.ptr`.
- **Safe references:** `T&` (mutable exclusive borrow) and `const T&` (shared immutable borrow).
- **Raw pointers (FFI):** `*T` and `*const T`. Passing safe stack buffers to strictly verified non-escaping libc/runtime shims (`snprintf`, `memcpy`, `memcmp`, `tamarin_fs_*`, `tamarin_tcp_*`, etc.) is permitted without `unsafe`.
- **Float-to-integer casts:** Converting `f32`/`f64` to signed or unsigned integers (`i8`/`i16`/`i32`/`i64`/`u8`/`u16`/`u32`/`u64`) uses saturating LLVM intrinsics (`@llvm.fptosi.sat` / `@llvm.fptoui.sat`): `NaN` evaluates to `0`, and out-of-range values clamp to the target type's minimum or maximum value (no UB).

### 2.4 Compile-Time `sizeof`
`sizeof(Type)` and `sizeof(expr)` evaluate at compile time to `u64` matching target ABI layout and `@c_layout` padding. They are valid inside constant expressions such as array dimensions:
```tamarin
@c_layout
struct Header {
    u32 magic;
    u16 version;
    u16 flags;
    u64 length;
};

int main() {
    u8 buf[sizeof(Header)]; // 16 bytes
    return (int)buf.len;
}
```

### 2.5 First-Class Safe SIMD Vectors
Tamarin provides built-in SIMD vector types lowered directly to LLVM vector instructions with **zero `unsafe` blocks**:
- `float4` (`<4 x float>`), `float8` (`<8 x float>`)
- `int4` (`<4 x i32>`), `int8` (`<8 x i32>`), `int16` (`<16 x i32>`)

Construct via splat or lane constructor:
```tamarin
float8 a = float8(1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f);
float8 b = float8(2.0f);
float8 c = a * b + float8(0.5f);
float lane0 = c[0];
```

---

## 3. Control Flow and Scope Cleanup

### 3.1 Loops (`for`, `while`, `do-while`, `parallel for`)
- Standard C `for`, `while`, and post-test `do { ... } while (cond);` (where `continue` evaluates `cond`).
- `parallel for` runs across the work-stealing `ThreadTaskPool` and enforces compile-time affine index injectivity ($f(i) = c_1 \cdot i + c_2$, $c_1 \ne 0$) to prevent data races. Supports `reduction(+: var)`, `reduction(*: var)`, `reduction(min: var)`, `reduction(max: var)`, `&`, `|`, `^`.

### 3.2 Safe Non-Fallthrough `switch`
`switch` statements never implicitly fall through between cases (matching Go/Rust). Duplicate constant integer cases and incompatible case types are compile errors. `break;` exits the `switch`; `continue;` targets any enclosing loop:
<!-- snippet: fragment -->
```tamarin
switch (x) {
    case 1: out = 10; break;
    case 2: out = 20;
    default: out = 30;
}
```

### 3.3 `defer` (LIFO Scope Cleanup)
`defer <stmt>;` and `defer { ... }` register cleanup statements executed in strict **LIFO order** on normal scope exit, early `return`, `break`, and `continue`:
```tamarin
void cleanup_step_1() {}
void cleanup_step_2() {}

int process() {
    defer cleanup_step_1();
    defer { cleanup_step_2(); } // runs BEFORE cleanup_step_1()
    return 0;
}
```

---

## 4. Data-Oriented Structs (`@layout(scan)`) and C ABI (`@c_layout`)

- **`@layout(scan)`** transparently transforms arrays of structs into contiguous Structure-of-Arrays (SoA) column buffers for cache streaming and SIMD auto-vectorization.
- **`@c_layout`** enforces exact host C99 struct field ordering, alignment, and padding (including AArch64 HFA and x86-64 ABI lowering).

```tamarin
@layout(scan)
struct Particle {
    float x;
    float y;
    float vx;
    float vy;
};
```

---

## 5. Algebraic Data Types and Pattern Matching

```tamarin
enum Result<T, E> {
    Ok(T),
    Err(E)
}

int unwrap_or_neg(Result<int, int> res) {
    match (res) {
        Result::Ok(val) => { return val; }
        Result::Err(err) => { return -err; }
    }
}
```

---

## 6. Stack-Allocated Closures

Closures are 16-byte stack fat pointers (`{ fn_ptr, ctx_ptr }`), borrow-checked to prevent escaping captured stack variables:
```tamarin
int scale = 5;
auto mul = (int x) -> int => {
    return x * scale;
};
```

---

## 7. Async / Await & Structured Concurrency

- `async T work(...)` returns a `Task<T>` scheduled on the lock-free `ThreadTaskPool`.
- `await task` suspends inside an `async` function.
- `@export` functions and `@c_layout` structs reject `Task<T>` boundaries.
- `region ArenaName { ... }` provides page-backed monotonic bump allocation with bulk reclamation on scope exit.

---

## 8. Conditional Compilation (`@cfg(...)`)

Evaluated before semantic analysis; supports `target_os` (`"windows"`, `"linux"`, `"macos"`, `"darwin"`), `target_arch` (`"x86_64"`, `"aarch64"`), and `all(...)`, `any(...)`, `not(...)`.

---

## 9. Standard Library Overview (`lib/std/`)

| Module | Contents |
| :--- | :--- |
| **`std.collections.vec`** | Growable contiguous `Vec<T>` (affine move semantics, RAII) |
| **`std.collections.hash_map`** | Abseil-style Swiss Table `HashMap<K, V>` |
| **`std.collections.hash_set`** | Swiss Table `HashSet<T>` |
| **`std.collections.deque`** | Power-of-two ring-buffer `Deque<T>` |
| **`std.collections.binary_heap`** | `BinaryHeap<T>` (min-heap) and `MaxHeap<T>` (max-heap) |
| **`std.collections.bit_set`** | Dense growable 64-bit word `BitSet` |
| **`std.collections.btree_map`** | Columnar order-8 `BTreeMap<K, V>` (`lower_bound`, `min_key`, `max_key`, `keys_sorted`) |
| **`std.json`** | Zero-allocation streaming tape-AST JSON parser |
| **`std.fs` / `std.file` / `std.bufio`** | Cross-platform file I/O, `read_dir_typed`, metadata, `sync_file`, `mmap_ro`, `BufReader`/`BufWriter` |
| **`std.net`** | Cross-platform TCP/UDP sockets, non-blocking mode, `poll_read`/`poll_write` |
| **`std.path` / `std.env` / `std.process` / `std.time`** | Path manipulation, `argc`/`arg`/`cwd`/`set_cwd`, subprocess capture, monotonic clocks |
| **`std.fmt` / `std.string` / `std.io`** | Formatting helpers, growable UTF-8 `String`, console I/O |
| **`std.sync`** | `Atomic<T>`, `SpinLock`, lock-free bounded MPMC `Channel<T>` |
| **`std.bits` / `std.math` / `std.mem` / `std.algorithms`** | Hardware bit intrinsics, math, memory helpers, algorithms |

---

## 10. Compiler CLI & Developer Tools

- `tamarin check <file>` — fast syntax, type, borrow, move, and data-race verification.
- `tamarin build [-O0..-O3] [-g] [--target <triple>] [--target-cpu <cpu>] [--emit-header[=<path>]] <file>` — compile native binary/library/object (`-g` emits DWARF on POSIX, CodeView/PDB on Windows).
- `tamarin run <file>` — compile and execute.
- `tamarin fmt [--check | -w|--write] [--indent <n>] <paths...>` — deterministic, comment-preserving source formatter.
- `tamarin bindgen <header.h>` — `libclang` C binding generator.
- `tamarin lsp` — LSP 3.17 language server.
- `tamarin troop <args>` — package manager (`new`, `init`, `add`, `remove`, `check`, `build`, `run`, `test`, `tree`, `clean`).

---

## 11. Builtin Intrinsics & `unsafe` Boundary

Tamarin enforces an explicit `unsafe` boundary around raw manual memory management and unchecked indexing:
- **Require `unsafe { ... }` or an `unsafe` function/method qualifier:**
  - `__builtin_alloc<T>(count)` (`std.mem::alloc`) — uninitialized heap allocation
  - `__builtin_realloc<T>(slice, count)` (`std.mem::realloc`)
  - `__builtin_free(slice)` (`std.mem::free`)
  - `__builtin_get_unchecked<T>(slice, idx)` (`std.mem::get_unchecked`, `Vec::get_unchecked`, `String::get_unchecked`)
  - `__builtin_set_unchecked<T>(slice, idx, val)` (`std.mem::set_unchecked`, `Vec::push_unchecked`, `Vec::set_unchecked`, `String::set_unchecked`)
- **Safe (no `unsafe` required):**
  - `__builtin_memcpy<T>(dst, dstOff, src, srcOff, count)`, `__builtin_memmove<T>(dst, dstOff, src, srcOff, count)`, `__builtin_memset<T>(dst, dstOff, val, count)` (overflow-safe runtime bounds-checked; reject resource-owning types)
  - `__builtin_popcnt(x)`, `__builtin_clz(x)`, `__builtin_ctz(x)`, `__builtin_bitrev(x)`, `__builtin_bswap(x)`
  - `__builtin_hash(x)`
  - `len(slice)` (and `.len` / `.length` / `.ptr` member properties)
  - Safe container APIs in `std.collections` (`Vec::init_filled`, `Vec::resize`, `HashMap`, `BTreeMap`, `String`, etc.) encapsulate narrow internal `unsafe` blocks and expose safe public APIs.

Borrow checking, lifetime validation, definite initialization, and `parallel for` data-race restrictions remain enforced even inside `unsafe { ... }`. Closures cannot inherit an enclosing `unsafe` scope; calling an `unsafe` function/method or taking its address as a function pointer requires an explicit `unsafe` context.
