# Migrating from Rust to Tamarin

If you enjoy Rust's compile-time memory safety and data-race freedom but prefer C-style syntax, faster release builds, smaller binaries, and zero-`unsafe` SIMD/C interop, Tamarin feels immediately familiar.

---

## 1. Quick Concept Mapping

| Rust | Tamarin | Notes |
| :--- | :--- | :--- |
| `fn add(a: i32, b: i32) -> i32` | `int add(int a, int b)` | C-style signatures |
| `let mut x = 1;` | `int x = 1;` | Mutable by default; `const` for immutable |
| `Option<T>` / `Result<T, E>` | `enum Result { Ok(T), Err(E) }` | Exhaustive `match` |
| `Vec<T>` / `HashMap<K, V>` | `Vec<T>` / `HashMap<K, V>` | Move-checked, RAII drop |
| `move` (implicit on non-Copy) | `move(x)` (explicit) | Explicit ownership transfer |
| `&[u8]` | `const u8[]` | `.len` and `.ptr` built in |
| `rayon::par_iter()` | `parallel for (int i = 0; i < n; i++)` | Built-in work-stealing `ThreadTaskPool` |
| `std::arch::x86_64::__m256` (`unsafe`) | `float8` (safe, 0 `unsafe`) | First-class SIMD vectors |
| `#[repr(C)]` + `extern "C"` | `@c_layout` + `@export` | Built-in `--emit-header` |
| `cargo` / `Cargo.toml` / `Cargo.lock` | `troop` / `troop.toml` / `troop.lock` | SemVer + native `.dll` deployment |
| `rustfmt` | `tamarin fmt` | `-w`, `--check`, `--indent <n>` |

---

## 2. Key Safety Differences

- **No lifetime parameters (`'a`):** Tamarin infers pointer provenance (`ProvenanceSet`) and scoped borrow lifetimes (`ActiveBorrow`) automatically. You write C-like signatures without lifetime annotations.
- **Data-race freedom via affine injectivity:** Inside `parallel for (int i = 0; i < n; i++)`, Tamarin proves array write indices are injective ($c_1 \cdot i + c_2$, $c_1 \ne 0$) and blocks unsynchronized outer mutations.
- **Safe first-class SIMD:** `float4`, `float8`, `int4`, `int8`, `int16` need **no `unsafe` blocks** and lower directly to hardware vector instructions.
- **No implicit unwinding bloat:** Tamarin binaries do not carry Rust's formatting/unwinding runtime, typically producing **2–4× smaller** executables (`tamarin_qoi`: `49.5 KB` vs `160.5 KB`; `tamarin_ecs_physics`: `46.5 KB` vs `196.0 KB`).

---

## 3. Porting Pattern: `tamarin_qoi` / `tamarin_ecs_physics`

In Rust, porting a 2D SIMD physics loop across threads typically requires `std::thread::scope`, a persistent `Barrier` pool, and careful slice splitting (`split_at_mut`). In Tamarin:

```tamarin
@layout(scan)
struct Body {
    float x;
    float y;
    float vx;
    float vy;
};

void step_all(Body[32768] bodies, float dt) {
    parallel for (int i = 0; i < 32768; i++) {
        bodies[i].x += bodies[i].vx * dt;
        bodies[i].y += bodies[i].vy * dt;
    }
}
```

And for explicit resource ownership, just wrap ownership transfers with `move(...)`:

```tamarin
import std.collections.vec;

Vec<int> make_data() {
    Vec<int> v;
    v.init();
    v.push(42);
    return move(v);
}
```
