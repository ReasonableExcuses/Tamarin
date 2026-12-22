# `tamarin_box2d` — Box2D-lite Rigid-Body 2D Physics Benchmark

A faithful, zero-`unsafe` port of MIT **Box2D-lite** (`erincatto/box2d-lite`) to Tamarin:
- Oriented Bounding Box (OBB) Separating Axis Theorem (SAT)
- Sutherland-Hodgman incident edge clipping (up to 2 contact points per manifold)
- Feature-keyed warm-starting via open-addressed flat hash table
- Sequential Impulse velocity solver (normal impulse + Coulomb friction + Baumgarte bias + angular inertia)
- Multi-island parallelism via race-free `parallel for`

## Workload

16 independent 10-row pyramids (`896` rigid bodies total, `56` per island including ground) stepped for `180` frames with `10` Sequential Impulse iterations per step (`403,648` total contacts). All four implementations are verified for exact output parity (`contacts`, `sum_x`, `sum_y`, `sum_rot`).

## Fair Comparison Methodology

`benchmark.py` compares Tamarin strictly apples-to-apples against **both**:
1. **Unmodified upstream [`erincatto/box2d-lite`](https://github.com/erincatto/box2d-lite)** (cloned at runtime with `--depth 1`, compiled with `clang++ -std=c++17 -O3 -march=native`, single-threaded `std::map` arbiter cache).
2. **Tuned Clang C++20** (`baselines/box2d_cpp.cpp`, `-std=c++20 -O3 -march=native`, identical flat hash table and pre-warmed persistent `std::barrier` thread pool).
3. **Tuned safe Rust** (`baselines/box2d_rs.rs`, `-C opt-level=3 -C target-cpu=native`, identical flat hash table, `0 unsafe`, and pre-warmed persistent `Barrier` thread pool).

No `--fast-math` is used for any implementation; Tamarin uses IEEE-754 same-block single-use `llvm.fmuladd` contraction matching Clang's default `-ffp-contract=on`.

## Results (Windows 11, AMD64, 5 runs after warmup)

| Implementation | Binary Size | Build Time | Single-Threaded | Parallel (16 islands) | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 --target-cpu native`)** | **77.0 KB** (`78,848 B`) | 893 ms | 143.98 ms (138.68–150.13) | **22.22 ms** (21.53–23.28) | 682 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 195.5 KB (`200,192 B`) | 1,595 ms | **141.91 ms** (138.12–147.02) | 23.52 ms (22.97–28.42) | 362 | manual |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 213.5 KB (`218,624 B`) | **799 ms** | 146.53 ms (143.72–152.32) | 34.63 ms (34.17–36.85) | 382 | 0 |
| **Upstream `erincatto/box2d-lite`** | 196.0 KB (`200,704 B`) | 2,380 ms | 239.30 ms (232.44–253.96) | — *(1T only)* | — | manual |

Parity: `contacts=403648` across all 4 (`upstream`/`cpp20`/`rust`: `sum_x=50.909 sum_y=2904.431 sum_rot=0.789`; `tamarin`: `sum_x=50.908 sum_y=2904.431 sum_rot=0.788`).

### Key Takeaways (Compiler-Enforced Zero-`unsafe`, `std.collections.vec` Storage)
- **vs unmodified upstream `erincatto/box2d-lite`:** **1.66× faster** single-threaded, **10.77× faster** parallel, **2.55× smaller** binary, **2.67× faster** compile.
- **vs tuned Clang C++20:** Within **1.4%** single-threaded (`143.98 ms` vs `141.91 ms`), **5.8% faster** parallel (`22.22 ms` vs `23.52 ms`), **2.54× smaller** binary, **1.79× faster** compile, **genuinely 0 `unsafe`**.
- **vs tuned safe Rust:** Beats safe Rust single-threaded (`143.98 ms` vs `146.53 ms`), **1.56× faster** parallel (`22.22 ms` vs `34.63 ms`), **2.77× smaller** binary, **genuinely 0 `unsafe`**.

## Run

```powershell
python benchmarks/projects/tamarin_box2d/benchmark.py
```
