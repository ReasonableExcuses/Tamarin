# TAMARIN Benchmark Suite (v1.1.0)

The TAMARIN benchmark infrastructure provides rigorous, reproducible, and defensible performance comparisons between TAMARIN-generated native code, optimized C and C++ (Clang and MSVC), and safe Rust in release mode.

## Architectural Methodology & Benchmark Milestones

TAMARIN benchmarks enforce strict schema conformity, bit-exact floating-point validation (`__f64_to_bits`), aligned timer boundaries with pre-fetched frequency queries, and bootstrap 95% confidence intervals across compute kernels and startup latency:

1. **Microbenchmark Suite (`benchmarks/runner.py`)**: 17 workloads covering integer arithmetic, floating-point Mandelbrot/MatMul, array indexing, AoS vs SoA particle kinematics, function calls, branches, virtual dispatch, memory operations, startup latency, and memory region allocation.
2. **Generational Slab & Handle Dereference (`benchmarks/results/benchmark_summary.md`)**: Workloads `11a_slab_churn` and `11b_handle_deref` comparing generational handle validation (~5.97 ns) against raw pointers and Rust slotmaps.
3. **Native SIMD & N-Body Simulation (`benchmarks/simd_bench/` & `benchmarks/results/nbody_simulation_summary.md`)**: 100M AVX2 accumulations and 335M force-pair gravitational physics simulations comparing native `float8` / `float4` against C++ Clang and Rust AVX2.
4. **Structured Concurrency (`benchmarks/parallel_bench/`)**: 100M parallel vector operations comparing Tamarin work-stealing thread pools against C++ Clang OpenMP and Rust scoped threads.
5. **Parallel Reductions (`benchmarks/reduction_bench/`)**: 100M parallel reduction operations comparing Tamarin in-register accumulators against C++ OpenMP and Rust JoinHandles.
6. **GUI & Native Application Ecosystem (`benchmarks/projects/gui_test/`)**: Full-scale Raylib 5.5 native GUI Calculator comparing Tamarin against C++20 and Rust on frame rendering time, total execution time, stripped binary size, build throughput, and memory safety invariants.

---

## Workload Catalogue

| ID | Name | Parameters & Computational Kernel | Reference Checksum |
| :--- | :--- | :--- | :--- |
| **01** | `01_integer` | Prime sieve (20,000 elems), Collatz summation (1..20,000), 64-bit unsigned hash (2M iters). | `1372194758` |
| **02** | `02_float` | Mandelbrot escape counts (200x200 grid) and dense matrix multiply (64x64, 5 passes). | Exact IEEE-754 bitcast |
| **03** | `03_arrays` | Sequential scan (500 passes x 10,000 elems), LCG random indexing (1M updates). | `1021908536` |
| **04a** | `04_structures_aos` | Particle kinematics simulation (5,000 particles x 200 steps) with Array-of-Structures layout (`@layout(point)`). | `719080` |
| **04b** | `04_structures_soa` | Particle kinematics simulation (5,000 particles x 200 steps) with Structure-of-Arrays layout (`@layout(scan)`). | `719080` |
| **05** | `05_function_calls` | Deep recursion (`fib(34)`) and tight function dispatch loop (5M iterations). | `562423853` |
| **06** | `06_branching` | Predictable pattern branch loop + unpredictable branch loop driven by 64-bit LCG. | `21875004979387` |
| **07** | `07_virtual_dispatch` | Direct method calls vs polymorphic dynamic vtable dispatch (4M calls) with `@noinline`. | `1700000000` |
| **08** | `08_memory_ops` | 16,384-byte buffer case transformations (200 passes) and linear pattern matching. | `4871660` |
| **09** | `09_startup` | Minimal process launch, CRT initialization, argument parsing, and termination. | `Exit Code 0` |
| **10** | `10_region_alloc` | Monotonic arena bump allocation across 5,000 iterations with nested regions and bulk reclamation. | `135571875000` |
| **11a** | `11a_slab_churn` | Generational slab recycling: 200 rounds of 1,024 entity insertions and removals. | Complete recycling |
| **11b** | `11b_handle_deref` | Generational handle lookup: 2.05M handle dereferences measuring validation overhead. | $\le 1.10\times$ raw pointer |
| **SIMD** | `simd_bench` | 100M 8-wide AVX2 vector additions and 4-wide dot product reductions. | `SUM=721420288; DOT=134217728` |
| **PAR** | `parallel_bench`| 100M parallel vector ops over work-stealing thread pool chunks. | Bit-exact parity with Rust |
| **RED** | `reduction_bench` | 100M parallel reductions with in-register accumulators and atomic merges. | `SUM=-694967296; DOT=500000000` |

---

## Toolchains Evaluated

- **TAMARIN**: `tamarin.exe` `1.x` (`-O0`, `-O1`, `-O2`, `-O3`, `--dynamic`, `--static`) with LLVM backend (`x86_64-pc-windows-msvc`). Older microbenchmark tables below retain historical baseline numbers until re-swept on `v1.1.x`.
- **Clang C/C++**: Clang (`-O2`, `-O3`, `-march=native`).
- **MSVC C/C++**: Microsoft Visual C++ 19.44.35211 (VS 2022 Community) (`/O2 /W3 /openmp`).
- **Rust**: `rustc 1.85` / `cargo` (release profile: `opt-level=3`, non-LTO, `codegen-units=16`; and `release-lto`).

---

## Real-World Application Benchmarks (`benchmarks/projects/gui_test/`)

In addition to compute microbenchmarks, the Tamarin benchmark suite evaluates real-world interactive application workloads. The GUI Calculator benchmark evaluates a complete native desktop application implemented in Tamarin, C++, and Rust using Raylib 5.5 (360x560 window, 300 active frames):

| Metric | Tamarin (hist.) | C++ (Clang C++20) | Rust (Edition 2021) | Benchmark Analysis |
| :--- | :--- | :--- | :--- | :--- |
| **Frame Pacing (50 FPS target)** | **20.01 ms** | 20.47 ms | 20.22 ms | Smooth locked 50 FPS across all three (sub-ms variance is compositor jitter) |
| **Total 300-Frame Time** | **6.004 s** | 6.141 s | 6.065 s | Identical display-synchronized completion (~6.0 s) |
| **Stripped Binary Size** | **502.5 KB** | **489.0 KB** | 641.5 KB | Within **2.7%** of C++; **21.7% smaller** than Rust (no unwinding/format bloat) |
| **Release Build Time** | **0.73 s** | **0.28 s** | 1.03 s | C++ fastest (single file); Tamarin compiles **29% faster** than `cargo build --release` |
| **Peak Working Set RAM** | **92.59 MB** | 92.17 MB | 92.23 MB | Virtually identical (within 0.4 MB, dominated by GPU swapchain) |
| **Source Lines of Code (SLOC)**| 394 lines | 369 lines | 366 lines | Comparable code density across all three implementations |
| **Safety Invariants** | **No `unsafe` keyword in app** | Unsafe Manual | Unsafe FFI Blocks | Plain `extern "C"` Raylib calls are not gated by `unsafe` by default in `1.x` (unlike Rust); use `--strict-ffi` for strict FFI gating |

To run the GUI application benchmark:
```powershell
python benchmarks/projects/gui_test/benchmark.py
```

---

## Python-Baseline Integration Workloads (Not Native-Peer Comparisons)

> *Note:* `tamarinjq` and `tamarin_kv` below are currently compared against **CPython 3.13.5 only** (no Clang C++20 or safe Rust baseline yet). They serve as end-to-end `std.json` / `std.net` integration checks, not native-peer performance claims.

### Zero-Allocation JSON Query (`benchmarks/projects/tamarinjq/`)

Evaluates a zero-`unsafe` `jq`-lite query engine parsing and traversing a 500-record JSON payload (`28,272` bytes) 200 times (`5.65 MB` total input) with `std.json` tape AST, `std.string`, `std.time`, and `std.io` (Windows AMD64, 3 runs):

| Implementation | Binary Size | Compile Time | Median Elapsed | Median Throughput | Checksum |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **`tamarinjq` (`-O3 -I lib`)** | `69,120` bytes (67.5 KB) | `971 ms` | `11.26 ms` (11.03–12.38 ms) | **478.84 MB/s** (435.41–488.80 MB/s) | `24503800` |
| **`bench_py.py` (Python `3.13.5` `json.loads`)** | — | — | `46.36 ms` (43.63–46.45 ms) | `116.31 MB/s` (116.10–123.59 MB/s) | `24503800` |

Median speedup: **4.12×** vs CPython `json.loads` with exact deterministic parity (`active=50000`, `ap_south=25000`, `checksum=24503800`).

```powershell
.\build\Release\tamarin.exe build -O3 -I lib benchmarks\projects\tamarinjq\src\main.tmn -o tamarinjq.exe
.\tamarinjq.exe
python benchmarks\projects\tamarinjq\bench_py.py
```

---

### Redis-Lite TCP KV Loopback (`benchmarks/projects/tamarin_kv/`)

Evaluates a zero-`unsafe` TCP line-protocol KV store (`SET`/`GET`/`PING`, 5,000 rounds = 15,000 round-trip commands) over `127.0.0.1` ephemeral sockets using `std.net`, Swiss Table `HashMap<int, int>`, and `std.time` (Windows AMD64, 3 runs):

| Implementation | Binary Size | Compile Time | Median Elapsed | Median Throughput | Median Latency | Checksum |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`tamarin_kv` (`-O3 -I lib`)** | `245,760` bytes (240.0 KB) | `2,161 ms` | **225.27 ms** (221.38–255.86 ms) | **66,588 ops/s** | **15.02 µs/op** | `24657500` |
| **`bench_py.py` (Python `3.13.5`)** | — | — | `252.20 ms` (246.76–252.69 ms) | `59,476 ops/s` | `16.81 µs/op` | `24657500` |

Median speedup: **1.12×** with exact parity (`ops=15000`, `checksum=24657500`); dominated by OS TCP loopback syscall round-trip latency.

---

## Flagship CLI Rewrite: `tamarin-grep` (`benchmarks/projects/tamarin_grep/`)

Zero-`unsafe` recursive file searcher (`rg`-lite) using Boyer-Moore-Horspool literal search, cached-metadata `std.fs::read_dir_typed`, `std.env::argc`/`arg`, branchless `-i` lookup table, and a reusable RAII `ByteBuf`, benchmarked strictly apples-to-apples against **Clang C++20** (also using cached `entry.file_size`) and **safe Rust** (Windows AMD64, 5 runs, warm cache, exact order-independent parity):

| Implementation | Binary Size | Compile Time | `src` (`isReference`, 10×) | `src` (`-i provenance`, 5×) | `.` repo (531 files, 5×) | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 -I lib`)** | **82.5 KB** | 1,405 ms | **380.90 MB/s** (`46.43 ms`) | 369.72 MB/s (`23.92 ms`) | **109.67 MB/s** (`398.35 ms`) | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 316.0 KB | 2,321 ms | 373.52 MB/s (`47.35 ms`) | **372.18 MB/s** (`23.76 ms`) | 106.78 MB/s (`409.14 ms`) | manual |
| **Rust (`-C opt-level=3 -C target-cpu=native`)** | 196.0 KB | **818 ms** | 304.84 MB/s (`58.01 ms`) | 292.66 MB/s (`30.21 ms`) | 83.77 MB/s (`521.51 ms`) | 0 |

```powershell
python benchmarks\projects\tamarin_grep\benchmark.py
```

---

## Flagship SIMD + Parallel ECS Physics (`benchmarks/projects/tamarin_ecs_physics/`)

32,768 bodies × 2,000 steps (**65.5M body-steps**), comparing Tamarin's safe first-class `float8` SIMD + race-free `parallel for` (`ThreadTaskPool`) against register-hoisted 8-wide **Clang C++20** and **safe Rust**, both using **pre-warmed persistent barrier thread pools** (Windows AMD64, 5 runs after warmup):

| Implementation | Binary Size | Compile Time | Median Elapsed | Throughput | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`float8` + `parallel for`)** | **46.5 KB** | **339 ms** | **6.31 ms** | **10,392.50 Mbody-steps/s** | **79** | **0 (safe)** |
| **Rust (pre-warmed `Barrier` pool)** | 196.0 KB | 421 ms | 14.44 ms | 4,537.06 Mbody-steps/s | 106 | 0 |
| **Clang C++20 (pre-warmed `std::barrier` pool)** | 176.5 KB | 938 ms | 17.44 ms | 3,757.20 Mbody-steps/s | 85 | manual |

*Fairness note:* Both `baselines/physics_cpp.cpp` (strided chunks, `std::barrier`) and `baselines/physics_rs.rs` (contiguous chunks, `std::sync::Barrier`, `0 unsafe`) use SoA arrays and 8-wide register arrays (`float[8]` / `[f32; 8]`). Tamarin uses explicit `float8` vectors while C++20/Rust rely on LLVM auto-vectorization over the `for j in 0..8` inner loops — explicit `__m256` intrinsics would narrow the gap.

*Result:* **2.29× faster than Rust**, **2.76× faster than Clang C++20**, **4.22× smaller binary** than Rust, **2.77× faster compile** than C++20, and fewest SLOC (`79` vs `85`/`106`).

---

## Flagship Binary Codec & Fuzz Gauntlet: `tamarin_qoi` (`benchmarks/projects/tamarin_qoi/`)

Spec-compliant QOI lossless image encoder/decoder (1024×1024 RGBA × 10 reps = **40 MB** raw pixels, full 64-bit FNV-1a parity `bytes=2212597 fnv1a=a79b4118563e639b`, **1,006/1,006** malformed-input + pseudorandom fuzz gauntlet, Windows AMD64, 5 runs after warmup):

| Implementation | Binary Size | Compile Time | Encode | Decode | Fuzz | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 -I lib`)** | **49.0 KB** | 835 ms | **40.00 ms (1,000.10 MB/s)** | 39.01 ms (1,025.25 MB/s) | **1006/1006** | 340 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 148.5 KB | 1,312 ms | 44.14 ms (906.25 MB/s) | 39.90 ms (1,002.59 MB/s) | — | 164 | manual |
| **Rust (`-C opt-level=3 -C target-cpu=native`)** | 160.5 KB | **781 ms** | 49.61 ms (806.34 MB/s) | **36.07 ms (1,109.04 MB/s)** | — | 192 | 0 |

*Result:* **Fastest encode** (**+10.4%** vs C++20, **+24.0%** vs Rust), **+2.3% faster decode** than C++20 (within **8%** of Rust), **3.28× smaller binary** than Rust (**3.03× smaller** than C++20), **1.57× faster compile** than C++20, and **genuinely 0 `unsafe` blocks** (enforced by compiler).

```powershell
python benchmarks\projects\tamarin_qoi\benchmark.py
```

---

## Flagship Physics Engine Rewrite: `tamarin_box2d` (`benchmarks/projects/tamarin_box2d/`)

Faithful zero-`unsafe` MIT **Box2D-lite** port (OBB SAT + Sutherland-Hodgman edge clipping + warm-started Sequential Impulse solver with Coulomb friction & Baumgarte bias), **16 × 10-row pyramids = 896 rigid bodies × 180 steps** (`403,648` contacts, exact parity, Windows AMD64, 5 runs after warmup, no `--fast-math`):

| Implementation | Binary Size | Compile Time | Single-Threaded | Parallel (16 islands) | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 --target-cpu native`)** | **77.0 KB** | 893 ms | 143.98 ms (138.68–150.13) | **22.22 ms** (21.53–23.28) | 682 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 195.5 KB | 1,595 ms | **141.91 ms** (138.12–147.02) | 23.52 ms (22.97–28.42) | 362 | manual |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 213.5 KB | **799 ms** | 146.53 ms (143.72–152.32) | 34.63 ms (34.17–36.85) | 382 | 0 |
| **Upstream `erincatto/box2d-lite` (unmodified)** | 196.0 KB | 2,380 ms | 239.30 ms (232.44–253.96) | — *(1T only)* | — | manual |

*Result:* **1.66× faster** (1T) / **10.77× faster** (PAR) than unmodified upstream Box2D-lite; beats safe Rust (1T & **1.56× faster** parallel); **5.8% faster** parallel than tuned C++20 (within **1.4%** 1T); **2.54×–2.77× smaller binary**; and **genuinely 0 `unsafe` blocks** (enforced by compiler).

```powershell
python benchmarks\projects\tamarin_box2d\benchmark.py
```

---

## Flagship PNG + zlib/DEFLATE Codec: `tamarin_png` (`benchmarks/projects/tamarin_png/`)

Zero-`unsafe`, spec-compliant PNG + zlib (RFC 1950) + DEFLATE (RFC 1951 BTYPE 0/1/2) encoder & decoder (512×512 RGBA × 5 reps = **5.24 MB** raw pixels, **39.2×** compression, bit-exact parity `bytes=26718 fnv1a=0cbc849715d0bac3`, **CPython `zlib.decompress` + `binascii.crc32` cross-validated**, **1,006/1,006** malformed-input + fuzz gauntlet, Windows AMD64, median of 5 runs after warmup):

| Implementation | Binary Size | Compile Time | Encode | Decode | Fuzz | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 --target-cpu native`)** | **77.5 KB** (`79,360 B`) | 1,652 ms | **6.56 ms (762.36 MB/s)** | 9.08 ms (550.44 MB/s) | **1006/1006** | 949 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 171.0 KB (`175,104 B`) | 1,822 ms | 7.27 ms (688.05 MB/s) | **8.41 ms (594.21 MB/s)** | — | 400 | manual |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 183.5 KB (`187,904 B`) | **1,095 ms** | 7.49 ms (667.52 MB/s) | 16.99 ms (294.29 MB/s) | — | 428 | 0 |

*Result:* **Fastest encode** (**+10.8%** vs C++20, **+14.2%** vs Rust), **1.87× faster decode** than safe Rust (within **8%** of manual/unchecked C++20), **2.21×–2.37× smaller binary**, and **genuinely 0 `unsafe` blocks** (enforced by compiler).

```powershell
python benchmarks\projects\tamarin_png\benchmark.py
```

---

## Running the Benchmarks

```powershell
# Standard 30-repetition run across all workloads and toolchains
python benchmarks/runner.py

# Include Rust LTO configuration
python benchmarks/runner.py --include-lto

# Customize repetitions and warmups
python benchmarks/runner.py --reps 50 --warmup 5 --startup-reps 100

# Run specific workloads
python benchmarks/runner.py --workloads 10_region_alloc,04_structures_aos,04_structures_soa

# Toolchain overrides
python benchmarks/runner.py --tamarin-exe build/Release/tamarin.exe --clang-exe "C:\Program Files\LLVM\bin\clang.exe"
```

Generated outputs:
- `benchmarks/results/benchmark_data.json` — Machine-readable raw measurements, per-repetition records, toolchain metadata, statistics, and 95% bootstrap confidence intervals.
- `benchmarks/results/benchmark_summary.md` — Formatted summary comparison tables and architectural analysis.
