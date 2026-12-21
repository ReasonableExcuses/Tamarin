# Migrating from C / C++ to Tamarin

Tamarin keeps C's declaration syntax and mental model while adding compile-time memory safety, data-race checks, and first-class SoA/SIMD without a garbage collector.

---

## 1. Quick Syntax Mapping

| C / C++ | Tamarin | Notes |
| :--- | :--- | :--- |
| `int add(int a, int b)` | `int add(int a, int b)` | Identical |
| `std::vector<int>` | `Vec<int>` (`std.collections.vec`) | Affine ownership; explicit `move(v)` |
| `std::unordered_map<K, V>` | `HashMap<K, V>` (`std.collections.hash_map`) | Swiss Table open addressing |
| `std::span<const uint8_t>` | `const u8[]` | `.len` and `.ptr` built in |
| `enum class Err { Ok, Fail };` | `enum Err { Ok(int), Fail }` | Tagged union + exhaustive `match` |
| `#pragma omp parallel for` | `parallel for (int i = 0; i < n; i++)` | Race-checked at compile time |
| `__m256` / AVX2 intrinsics | `float8` / `int8` | Safe first-class vector math |
| `struct __attribute__((packed))` / C ABI | `@c_layout struct Foo { ... };` | Exact C99 layout |
| `sizeof(T)` / `sizeof(expr)` | `sizeof(T)` / `sizeof(expr)` | Compile-time `u64`, usable in array bounds |
| `typedef uint32_t U32;` | `typedef u32 U32;` | Top-level & block-local aliases |
| `do { ... } while (cond);` | `do { ... } while (cond);` | `continue` evaluates `cond` |
| `static int helper(...)` | `static int helper(...)` | Internal linkage (`define internal`) |
| RAII / scope guard | `defer { cleanup(); }` | LIFO on exit, `return`, `break`, `continue` |
| `extern "C" void api(...)` | `@export void api(...)` | Emit `.h` with `--emit-header` |

---

## 2. Ownership & Borrows (What Changes)

In C/C++, returning `&local` or holding two aliasing mutable pointers compiles silently and causes UB. Tamarin rejects them at compile time:

- **No dangling stack pointers:** Returning a pointer/reference to a local variable is a compile error.
- **Exclusive mutable borrows:** You cannot mutate `x` while another active mutable borrow of `x` is live.
- **Explicit moves for owning containers:** Pass `Vec<T>`, `String`, or `HashMap<K, V>` with `move(x)` when transferring ownership (or pass by `&` / `const &` to borrow).
- **Bounds checking with BCE:** Array/slice indexing traps safely on out-of-bounds access. Write an outer range guard (`if (idx + len <= buf.len)`) so Tamarin eliminates inner checks automatically.

---

## 3. Data-Oriented Layouts (`@layout(scan)`)

Instead of manually splitting structs into parallel `std::vector` arrays:

```tamarin
@layout(scan)
struct Body {
    float x;
    float y;
    float vx;
    float vy;
};
```

Tamarin stores each field contiguously in memory so `parallel for` loops stream cleanly through cache lines and vectorize automatically.

---

## 4. Calling Existing C Libraries

Use `tamarin-bindgen` (powered by `libclang`) to generate `@c_layout` structs and `extern "C"` declarations automatically:

```sh
tamarin bindgen path/to/library.h -o bindings.tmn
```

Link native libraries with `-l` and `-L` (or configure `links` / `lib-dirs` in `troop.toml`).

---

## 5. Contextual Keywords

Common C/C++ names like `tag`, `span`, `min`, and `max` are **contextual keywords** in Tamarin and can be used freely as variable, parameter, and field names.
