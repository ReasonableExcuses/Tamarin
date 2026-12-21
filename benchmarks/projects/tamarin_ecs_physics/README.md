# tamarin_ecs_physics

A **32,768-body × 2,000-step (65.5M body-steps)** 2D physics/ECS kernel showcasing Tamarin's signature differentiators: first-class **safe `float8` SIMD** (zero intrinsics, zero `unsafe`) and **statically data-race-free `parallel for`** over its persistent work-stealing `ThreadTaskPool`, benchmarked against **Clang C++20 (`-O3 -march=native`)** and **safe Rust (`-C opt-level=3 -C target-cpu=native`)**.

## Reproducible Benchmark Results (Windows AMD64, 5 Runs After Warmup)

Run with `python benchmarks/projects/tamarin_ecs_physics/benchmark.py` (all 3 implementations use identical LCG initialization, identical IEEE-754 float math, identical register-hoisted 8-wide lanes, and **pre-warmed persistent thread pools** — zero OS thread creation inside the timed region):

| Implementation | Binary Size | Compile Time | Median Elapsed | Throughput | Speedup vs | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`float8` + `parallel for`)** | **49,152 B (48.0 KB)** | **344 ms** | **6.01 ms** (5.87–6.59) | **10,912.10 Mbody-steps/s** | **1.00×** | **79** | **0 (safe)** |
| **Rust (pre-warmed `Barrier` pool)** | 200,704 B (196.0 KB) | 646 ms | 14.34 ms (13.92–15.78) | 4,571.33 Mbody-steps/s | **2.39× slower** | 106 | 0 |
| **Clang C++20 (pre-warmed `std::barrier` pool)** | 180,736 B (176.5 KB) | 993 ms | 16.19 ms (15.86–17.79) | 4,047.43 Mbody-steps/s | **2.70× slower** | 85 | manual |

Parity check:
- Tamarin: `sum_x=16417.400`, `sum_y=16387.100`
- Rust: `sum_x=16417.412`, `sum_y=16387.132`
- Clang C++20: `sum_x=16417.415`, `sum_y=16387.131`

*Why Tamarin wins cleanly (with zero thread-spawn advantage):*
First-class `<8 x float>` IR vector operations lower directly to AVX2 packed instructions (`vaddps`/`vmulps`/`vdivps`) without relying on auto-vectorization heuristics — and `parallel for` reuses the built-in work-stealing `ThreadTaskPool` in 1 line of safe code with fewer lines than either C++20 or Rust.

## Build & Run

```powershell
python benchmarks\projects\tamarin_ecs_physics\benchmark.py
```
