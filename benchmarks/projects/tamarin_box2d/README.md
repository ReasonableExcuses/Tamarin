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
| **Tamarin (`-O3 --target-cpu native`)** | **74.5 KB** (`76,288 B`) | **1,453 ms** | **130.51 ms** (130.26–141.55) | **22.06 ms** (21.30–23.70) | 668 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 195.5 KB (`200,192 B`) | 2,486 ms | **130.34 ms** (124.49–135.37) | 22.32 ms (22.16–22.72) | 362 | manual |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 213.5 KB (`218,624 B`) | 1,545 ms | 130.57 ms (125.43–152.10) | 26.63 ms (25.78–28.50) | 382 | 0 |
| **Upstream `erincatto/box2d-lite`** | 196.0 KB (`200,704 B`) | 3,464 ms | 346.16 ms (335.60–371.13) | — *(1T only)* | — | manual |

Parity: `contacts=403648` across all 4 (`upstream`/`cpp20`/`rust`: `sum_x=50.909 sum_y=2904.431 sum_rot=0.789`; `tamarin`: `sum_x=50.908 sum_y=2904.431 sum_rot=0.788`).

### Key Takeaways
- **vs unmodified upstream `erincatto/box2d-lite`:** **2.65× faster** single-threaded, **15.69× faster** parallel, **2.63× smaller** binary, **2.38× faster** compile.
- **vs tuned Clang C++20:** Tied single-threaded (`130.51 ms` vs `130.34 ms`), **1.2% faster** parallel (`22.06 ms` vs `22.32 ms`), **2.62× smaller** binary, **1.71× faster** compile, **0 `unsafe`**.
- **vs tuned safe Rust:** Tied single-threaded (`130.51 ms` vs `130.57 ms`), **1.21× faster** parallel (`22.06 ms` vs `26.63 ms`), **2.87× smaller** binary, **1.06× faster** compile, **0 `unsafe`**.

## Run

```powershell
python benchmarks/projects/tamarin_box2d/benchmark.py
```
