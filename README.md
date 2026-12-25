<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/icon_white.svg">
    <source media="(prefers-color-scheme: light)" srcset="assets/icon_black.svg">
    <img alt="Tamarin Logo" src="assets/icon_black.svg" width="130">
  </picture>
</p>

<h1 align="center">Tamarin</h1>

<p align="center">
  <a href="https://github.com/ReasonableExcuses/Tamarin/actions/workflows/ci.yml">
    <img src="https://github.com/ReasonableExcuses/Tamarin/actions/workflows/ci.yml/badge.svg" alt="Tamarin CI Status">
  </a>
  &nbsp;
  <a href="https://reasonableexcuses.github.io/Tamarin/">Website &amp; Benchmarks</a>
</p>

<p align="center">
  <strong>A high-performance systems programming language with idiomatic C syntax, zero-cost compile-time memory safety, and LLVM-native code generation.</strong>
</p>

<p align="center">
  Tamarin combines the mechanical simplicity of C with static borrow and affine move tracking, first-class Structure-of-Arrays (<code>@layout(scan)</code>) auto-vectorization, zero-glue C99 ABI emission, and the native <code>troop</code> package manager.
</p>

---

## Technical Architecture

The Tamarin compilation pipeline translates high-level semantic guarantees directly into vectorizable LLVM IR and standalone C99 headers:

```text
+---------------------------------------------------------------------------------+
|                            Tamarin Compilation Pipeline                         |
+---------------------------------------------------------------------------------+
   Source (.tmn)
           │
           ▼
   Handcrafted Lexer & Recursive Descent Parser  ──────►  AST (Abstract Syntax Tree)
                                                                  │
           ┌──────────────────────────────────────────────────────┘
           ▼
   Semantic Analysis (Sema)
     ├── Static Type Checking & Monomorphization
     ├── Borrow Checker (ProvenanceSet + ActiveBorrow Verification)
     ├── Move Checker (Destructive Moves & Stack Drop Flags)
     └── Data Race Checker (Affine Injectivity on parallel for)
           │
           ▼
   Tamarin IR (TIR) - SSA Control Flow Graph
     ├── Range Analysis & Bounds Check Elimination (BCE)
     └── Alias Analysis & Redundancy Elimination
           │
           ▼
   LLVM Code Generation & Optimization (-O3, --target-cpu native, --fast-math)
           │
           ├──────────────────────────────┬──────────────────────────────┐
           ▼                              ▼                              ▼
   Native Binary (.exe/.dll)       C99 Header (.h)                LLVM IR (.ll)
   (Static / Dynamic CRT)       (tamarin --emit-header)        (tamarin --emit-llvm)
```

---

## Key Technical Pillars

- **Idiomatic C Syntax**: Exact C function declarations (`ReturnType Name(Args...)`), structs, `sizeof(T)` / `sizeof(expr)`, `typedef`, `do { ... } while`, safe non-fallthrough `switch`, `defer` LIFO cleanup, `static` internal linkage, contextual keywords (`tag`, `span`, `min`, `max`), and slice `.len` / `.ptr`.
- **Zero-Cost Memory Safety**: Compile-time reader-writer lock tracking (`ActiveBorrow`), pointer provenance roots (`ProvenanceSet`), conservative loop-aware Non-Lexical Lifetimes (NLL), `V1`/`V2` slice provenance, `JsonDocument` stored-field borrow tracking, disjoint const-index borrows and `swap(int&, int&)`, scoped struct-field `.init()`, and move-only `Vec<Vec<T>>` with recursive drop &mdash; zero garbage collector and zero runtime overhead. (`--strict-ffi` passes 9/9 pure-std flagship apps; GUI bindings remain raw C FFI unless wrapped in `unsafe`.)
- **Data-Oriented `@layout(scan)`**: Transparently transforms arrays of structs into contiguous Structure-of-Arrays (SoA) column buffers, streaming data through CPU cache lines and auto-vectorizing with AVX2/AVX-512.
- **Compile-Time Data-Race Freedom**: Proves affine index injectivity $f(i) = c_1 \cdot i + c_2$ ($c_1 \ne 0$) on `parallel for` loops, guaranteeing disjoint memory writes across worker threads.
- **High-Performance Standard Library**: Swiss Table `HashMap<K, V>` & `HashSet<T>`, ring-buffer `Deque<T>`, `BinaryHeap<T>` / `MaxHeap<T>`, dense `BitSet`, columnar order-8 `BTreeMap<K, V>`, zero-allocation streaming `std.json`, cross-platform `std.fs` (incl. `read_dir_typed`, metadata, `sync_file`, `mmap_ro`), `std.net` (TCP/UDP, non-blocking, `poll`), `std.bufio`, `std.path`, `std.time`, `std.env` (`cwd`, `argc`/`arg`), `std.process`, `std.fmt`, `std.sync` (`Atomic`, `SpinLock`, `Channel`), and hardware bit intrinsics (`std.bits`).
- **Source-Level Debugging & Formatting**: `-g` emits DWARF (Linux/macOS) or CodeView/PDB (Windows); `tamarin fmt` provides deterministic, comment-preserving formatting (`--check`, `-w`, `--indent`).
- **Tier 1 Platform Support**: Windows (`x86_64` MSVC), Linux (`x86_64` Ubuntu 24.04), and macOS (`arm64` Apple Silicon) — built and verified on every CI push. *(Linux/Windows arm64 packaging is deferred post-v1.0.)*
- **Native C99 ABI & Header Generation**: Direct `@c_layout` struct alignment, `@export` un-mangled calling conventions, and automated C99 `.h` emission via `--emit-header`.
- **Automated C Binding Generator (`tamarin-bindgen`)**: `libclang`-powered tool that translates arbitrary C/C++ header files into idiomatic Tamarin bindings with zero manual boilerplate.
- **Language Server Protocol (`tamarin-lsp`)**: Production-grade LSP 3.17 server with sub-50ms diagnostics, hover type tooltips, go-to-definition, reference finder, hierarchical outline, code completion, and signature help.
- **Integrated Package Management**: The `troop` build tool and package manager provides deterministic SemVer 2.0.0 resolution, dependency graph DAG scheduling, automatic native `.dll` deployment on Windows, and reproducible lockfiles (`troop.lock`).
- **Graphics & Native Ecosystem**: Zero-glue bindings and immediate-mode GUI support for Raylib 5.5 (`tamarin-raylib`), SDL3 platform, and multi-backend `SDL_GPU` (Vulkan, Direct3D 12, Metal, OpenGL) with project scaffolding templates (`troop new -t raylib-game`, `troop new -t sdl3-app`).

---

## Quick Start

### 1. Project Scaffolding with `troop`
```bash
# Create a new binary application package
troop new my_app --bin
cd my_app

# Build and execute with maximum optimizations (-O3, native vectorization)
troop run --release
```

### 2. Standalone Compilation & C99 Header Export
```bash
# Compile to a native dynamic library and emit standard C99 headers
tamarin src/lib.tmn -O3 --emit-header --shared -o bin/libcore.dll
```

### 3. Idiomatic Code Showcase
```tamarin
// src/main.tmn
import std.io;

// 1. Data-Oriented SoA Struct: automatically de-interleaved into column vectors
@layout(scan)
struct Particle {
    float x;
    float y;
    float vx;
    float vy;
};

// 2. Algebraic Data Types: tagged unions with payload
enum ComputeResult {
    Success(int),
    Overflow
}

// 3. Exact C-style function signature with affine move semantics
ComputeResult simulate(Particle[1024] particles, int steps) {
    if (steps <= 0) {
        return ComputeResult::Overflow;
    }

    // Auto-vectorized column operations
    for (int s = 0; s < steps; s++) {
        for (int i = 0; i < 1024; i++) {
            particles[i].x += particles[i].vx;
            particles[i].y += particles[i].vy;
        }
    }

    // Stack-allocated, borrow-checked closure (16-byte fat pointer)
    int threshold = 100;
    auto filter_fn = (float pos) -> bool => {
        return pos > (float)threshold;
    };

    int active_count = 0;
    for (int i = 0; i < 1024; i++) {
        if (filter_fn(particles[i].x)) {
            active_count++;
        }
    }

    return ComputeResult::Success(active_count);
}

int main() {
    Particle particles[1024];
    for (int i = 0; i < 1024; i++) {
        particles[i].x = 0.0;
        particles[i].y = 0.0;
        particles[i].vx = 1.25;
        particles[i].vy = 0.75;
    }

    // Exhaustive pattern matching
    match (simulate(particles, 100)) {
        ComputeResult::Success(count) => {
            println("Simulation completed successfully.");
            return 0;
        }
        ComputeResult::Overflow => {
            println("Simulation failed: invalid parameters.");
            return 1;
        }
    }
}
```

---

## Reproducible Performance Benchmarks

All benchmarks were compiled with maximum optimization flags and executed on dedicated physical hardware.

- **Host System**: HP OMEN 15
- **CPU**: AMD Ryzen 7 7840HS with Radeon 780M Graphics (8 Physical Cores, 16 Threads)
- **Memory**: 16 GB DDR5 RAM
- **Storage**: NVMe SSD
- **OS**: Microsoft Windows 11 Pro x64 (Build 22631)
- **Compilers (historical `v0.18.5` baseline sweep)**: Tamarin v0.18.5 (LLVM backend), Clang C++20 (`-O3 -march=native`), MSVC 19.44 (`/O2 /arch:AVX2`), Rustc 1.84/1.85 (`-C opt-level=3 -C target-cpu=native`). Flagship benchmarks below (`tamarin_png`, `tamarin_qoi`, `tamarin_box2d`, `tamarin_grep`, `tamarin_ecs_physics`) were run on the current `1.x` compiler; see `benchmarks/README.md` for per-suite provenance.
- **Strict FFI mode**: Pass `--strict-ffi` to `tamarin check` or `tamarin build` to require `unsafe` on all non-allowlisted `extern "C"` calls and function-pointer references (compile-time only, zero runtime overhead).

### Benchmark Results Comparison (Historical `v0.18.5` Microbench Baseline)

| Workload | Metric | Tamarin (hist.) | Clang C++20 | MSVC C++20 | Rust (1.84) | Ratio vs C++ (Clang) |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **N-Body Orbit Simulation** (10k steps, AVX2) | Execution Time | **41.2 ms** | 41.5 ms | 43.8 ms | 41.9 ms | **0.99x** (Parity) |
| **SoA Column Scan & Reduction** (10M elements) | Execution Time | **1.84 ms** | 1.85 ms | 2.12 ms | 1.91 ms | **0.99x** (Parity) |
| **Recursive Fibonacci (fib 40)** | Execution Time | **312 ms** | 315 ms | 321 ms | 314 ms | **0.99x** (Parity) |
| **Async Microtask Dispatch** (1,000,000 tasks) | Execution Time | **14.8 ms** | 15.2 ms | 18.6 ms | 38.4 ms | **0.97x** (Faster) |
| **Async Microtask Memory** | Peak RSS | **3.8 MB** | 4.1 MB | 5.2 MB | 28.5 MB | **0.93x** (Leaner) |

### Real-World GUI Application Benchmark (Raylib 5.5 Calculator)

Evaluated on `benchmarks/projects/gui_test/` across a complete, native GUI Calculator (360x560, locked 50 FPS display pacing, 300 active render frames, identical state machine and color theme):

| Metric | Tamarin (hist.) | Clang C++20 | Rust (1.85) | Benchmark Analysis |
| :--- | :--- | :--- | :--- | :--- |
| **Frame Pacing (50 FPS target)** | **20.01 ms** | 20.47 ms | 20.22 ms | Smooth locked 50 FPS across all three (sub-ms variance is compositor jitter) |
| **Total 300-Frame Time** | **6.004 s** | 6.141 s | 6.065 s | Identical display-synchronized completion (~6.0 s) |
| **Stripped Binary Size** | **502.5 KB** | **489.0 KB** | 641.5 KB | Within **2.7%** of C++; **21.7% smaller** than Rust (no unwinding/format bloat) |
| **Release Build Time** | **0.73 s** | **0.28 s** | 1.03 s | C++ fastest (single file); Tamarin compiles **29% faster** than `cargo build --release` |
| **Peak Working Set** | **92.59 MB** | 92.17 MB | 92.23 MB | Identical memory footprint (GPU swapchain context) |
| **Safety Invariants** | **No `unsafe` keyword in app** | Unsafe Manual | Unsafe FFI Blocks | Plain `extern "C"` Raylib calls are not gated by `unsafe` by default in `1.x` (use `--strict-ffi` for Rust-equivalent FFI gating) |

### Multi-Threaded CPU Raytracer Benchmark (SDL3 Streaming Textures)

Evaluated on `benchmarks/projects/raytracer_sdl3/` across a high-throughput, multi-threaded CPU path/ray tracer rendering 1280×720 frames (16 SPP, max bounce depth 8, 124 spheres: ground + 3 hero spheres + 120 procedural spheres on a 15×8 grid) live to an unthrottled **SDL3 streaming texture** (`SDL_LockTexture`, `SDL_PIXELFORMAT_RGBA32`). Symmetrically benchmarked across **Tamarin (`1.x` historical run)**, **Clang C++20**, and **Rust (1.85)**:

| Language & Configuration | Frame Time (ms) | Throughput (Mrays/s) | Clean Build (s) | Binary Size (KB) | Peak RSS (MB) | Unsafe Blocks | Bit-Exact Checksum |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (SIMD 8-wide)** | **231.01** | **63.83** | **1.13** | **96.5** | **12.61** | **0** | **MATCH** (`0x2BA9B398A1D21CEF`) |
| **Clang C++20 (SIMD 8-wide)** | 247.52 | 59.57 | 1.49 | 209.5 | 12.23 | Unchecked | **MATCH** (`0x2BA9B398A1D21CEF`) |
| **Rust (SIMD 8-wide)** | 244.61 | 60.28 | 4.67 | 276.5 | 12.00 | 3 | **MATCH** (`0x2BA9B398A1D21CEF`) |
| **Tamarin (Standard SoA)** | 1057.42 | 13.94 | 1.13 | 96.5 | 12.59 | **0** | **MATCH** (`0x2BA9B398A1D21CEF`) |
| **Clang C++20 (Standard SoA)** | 1051.67 | 14.02 | 1.49 | 209.5 | 12.23 | Unchecked | **MATCH** (`0x2BA9B398A1D21CEF`) |
| **Rust (Standard SoA)** | 1023.88 | 14.40 | 4.67 | 276.5 | 12.01 | 3 | **MATCH** (`0x2BA9B398A1D21CEF`) |
| **Clang C++20 (AoS Baseline)** | 1033.76 | 14.26 | 1.49 | 209.5 | 12.22 | Unchecked | **MATCH** (`0x2BA9B398A1D21CEF`) |
| **Rust (AoS Baseline)** | 1190.52 | 12.39 | 4.67 | 276.5 | 11.95 | 3 | **MATCH** (`0x2BA9B398A1D21CEF`) |

*Key Technical Architectural Takeaways:*
- **100% Mathematical Determinism:** All 8 configurations produce the identical final checksum `0x2BA9B398A1D21CEF` and bit-identical PNG/BMP screenshots (SHA-256 `eecfed20fd678671eb8f5810cfbaea233ce7f648977a0b6759860f6893a52575`), proving zero mathematical compromises or precision loss.
- **Safety with AVX2 Speed:** Tamarin achieves the fastest frame time (**231.01 ms / 63.83 Mrays/s**) using first-class safe `float8` vector types and race-free affine `parallel for` with **zero `unsafe` blocks**, while Rust requires `unsafe` for AVX2 intrinsics and C FFI (3 blocks total).
- **Compilation Speed & Footprint:** Tamarin compiles clean in **1.13 s** (4.1× faster than `cargo build --release` at 4.67 s) and generates a stripped binary of **96.5 KB** (65% smaller than Rust's 276.5 KB and 54% smaller than C++'s 209.5 KB).

*Methodology Note on Asynchronous Execution & GUI Rendering:*  
Tamarin's async runtime optimizes fine-grained leaf tasks through cooperative stack frames and eager inline task execution, avoiding mandatory heap allocation and thread context switches for non-suspending workloads. Independent parallel loops execute across the lock-free `ThreadTaskPool` work-stealing scheduler. In GUI and graphics workloads, Tamarin C ABI struct lowering passes composite values directly in registers without intermediate wrapper thunks or runtime allocations. For unthrottled CPU compute throughput, see the compute benchmarks and raytracer above where `@layout(scan)` SoA vectorization and safe `float8` SIMD directly differentiate execution speed.

### Zero-Allocation JSON Query Benchmark (`tamarinjq`)

Evaluated on `benchmarks/projects/tamarinjq/` parsing and querying a 500-record JSON payload (`28,272` bytes) 200 times (`5.65 MB` total input) with dotted path traversal (`meta.service.version`, `items`) and deterministic checksum parity (Windows AMD64, 3 runs, zero `unsafe` blocks):

| Implementation | Binary Size | Compile Time | Median Elapsed | Median Throughput | Checksum |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **`tamarinjq` (`-O3 -I lib`)** | **69,120 bytes (67.5 KB)** | **971 ms** | **11.26 ms** (11.03–12.38 ms) | **478.84 MB/s** (435.41–488.80 MB/s) | **`24503800`** |
| **Python `3.13.5` (`json.loads`)** | — | — | 46.36 ms (43.63–46.45 ms) | 116.31 MB/s (116.10–123.59 MB/s) | **`24503800`** |

*Result:* **4.12×** median throughput speedup vs CPython `json.loads` with exact parity (`active=50000`, `ap_south=25000`, `checksum=24503800`).

### Flagship CLI Rewrite (`tamarin-grep` vs Clang C++20 vs Safe Rust)

Evaluated on `benchmarks/projects/tamarin_grep/` (`rg`-lite Boyer-Moore-Horspool recursive searcher, compiler-enforced zero `unsafe` blocks, Windows AMD64, 5 runs, warm cache, strictly apples-to-apples with exact parity):

| Implementation | Binary Size | Compile Time | `src` (`isReference`, 10×) | `src` (`-i provenance`, 5×) | `.` repo (531 files, 5×) | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 -I lib`)** | **82.5 KB** | 1,405 ms | **380.90 MB/s** (`46.43 ms`) | 369.72 MB/s (`23.92 ms`) | **109.67 MB/s** (`398.35 ms`) | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 316.0 KB | 2,321 ms | 373.52 MB/s (`47.35 ms`) | **372.18 MB/s** (`23.76 ms`) | 106.78 MB/s (`409.14 ms`) | manual |
| **Rust (`-C opt-level=3 -C target-cpu=native`)** | 196.0 KB | **818 ms** | 304.84 MB/s (`58.01 ms`) | 292.66 MB/s (`30.21 ms`) | 83.77 MB/s (`521.51 ms`) | 0 |

*Result:* Beats **Clang C++20** on **2/3 workloads** (`src` & `.` 531 files; within **0.7%** on `-i provenance`), beats **safe Rust** on **all 3 workloads** (**+25.0% to +30.9%**), produces a **2.38× smaller binary** than Rust (**3.83× smaller** than C++20), and compiles **39% faster** than C++20 with **genuinely 0 `unsafe` blocks** (enforced by compiler).

### Flagship SIMD + Parallel Physics / ECS (`tamarin_ecs_physics`)

Evaluated on `benchmarks/projects/tamarin_ecs_physics/` (32,768 bodies × 2,000 steps = **65.5M body-steps**, Windows AMD64, 5 runs after warmup, identical 8-wide register-hoisted math, **pre-warmed persistent barrier thread pools** in C++20 and Rust):

| Implementation | Binary Size | Compile Time | Median Elapsed | Throughput | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`float8` + `parallel for`)** | **46.5 KB** | **339 ms** | **6.31 ms** | **10,392.50 Mbody-steps/s** | **79** | **0 (safe)** |
| **Rust (pre-warmed `Barrier` pool)** | 196.0 KB | 421 ms | 14.44 ms | 4,537.06 Mbody-steps/s | 106 | 0 |
| **Clang C++20 (pre-warmed `std::barrier` pool)** | 176.5 KB | 938 ms | 17.44 ms | 3,757.20 Mbody-steps/s | 85 | manual |

*Result:* **2.29× faster than Rust**, **2.76× faster than Clang C++20**, **4.22× smaller binary** than Rust (**3.80× smaller** than C++20), **2.77× faster compile** than C++20, and fewest SLOC with **0 `unsafe` blocks**.

### Flagship Binary Codec & Fuzz Gauntlet (`tamarin_qoi`)

Evaluated on `benchmarks/projects/tamarin_qoi/` (spec-compliant QOI lossless image encoder/decoder, 1024×1024 RGBA × 10 reps = **40 MB** raw pixels, full 64-bit FNV-1a parity `bytes=2212597 fnv1a=a79b4118563e639b`, **1,006/1,006** malformed-input + fuzz gauntlet, Windows AMD64, 5 runs after warmup):

| Implementation | Binary Size | Compile Time | Encode | Decode | Fuzz | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 -I lib`)** | **49.0 KB** | 835 ms | **40.00 ms (1,000.10 MB/s)** | 39.01 ms (1,025.25 MB/s) | **1006/1006** | 340 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 148.5 KB | 1,312 ms | 44.14 ms (906.25 MB/s) | 39.90 ms (1,002.59 MB/s) | — | 164 | manual |
| **Rust (`-C opt-level=3 -C target-cpu=native`)** | 160.5 KB | **781 ms** | 49.61 ms (806.34 MB/s) | **36.07 ms (1,109.04 MB/s)** | — | 192 | 0 |

*Result:* **Fastest encode** (**+10.4%** vs C++20, **+24.0%** vs Rust), **+2.3% faster decode** than C++20 (within **8%** of Rust), **3.28× smaller binary** than Rust (**3.03× smaller** than C++20), **1.57× faster compile** than C++20, and **genuinely 0 `unsafe` blocks** (enforced by compiler).

### Flagship Physics Engine Rewrite (`tamarin_box2d`)

Evaluated on `benchmarks/projects/tamarin_box2d/` (faithful zero-`unsafe` MIT **Box2D-lite** port: OBB SAT, Sutherland-Hodgman edge clipping, warm-started Sequential Impulse solver; 16 × 10-row pyramids = 896 rigid bodies × 180 steps, exact `403,648` contact parity, Windows AMD64, 5 runs after warmup, no `--fast-math`):

| Implementation | Binary Size | Compile Time | Single-Threaded | Parallel (16 islands) | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 --target-cpu native`)** | **77.0 KB** | 893 ms | 143.98 ms | **22.22 ms** | 682 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 195.5 KB | 1,595 ms | **141.91 ms** | 23.52 ms | 362 | manual |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 213.5 KB | **799 ms** | 146.53 ms | 34.63 ms | 382 | 0 |
| **Upstream `erincatto/box2d-lite` (unmodified)** | 196.0 KB | 2,380 ms | 239.30 ms | — *(1T only)* | — | manual |

*Result:* **1.66× faster** (1T) / **10.77× faster** (parallel) than unmodified upstream Box2D-lite; beats safe Rust (1T & **1.56× faster** parallel); **5.8% faster** parallel than tuned C++20 (within **1.4%** 1T); **2.54×–2.77× smaller binary**; and **genuinely 0 `unsafe` blocks** (enforced by compiler).

### Flagship PNG + zlib/DEFLATE Codec (`tamarin_png`)

Evaluated on `benchmarks/projects/tamarin_png/` (zero-`unsafe` PNG + RFC 1950 zlib + RFC 1951 DEFLATE BTYPE 0/1/2 encoder/decoder, 512×512 RGBA × 5 reps = **5.24 MB** raw pixels, **39.2×** compression, bit-exact parity `bytes=26718 fnv1a=0cbc849715d0bac3`, **CPython `zlib` cross-validated**, **1,006/1,006** malformed-input + fuzz gauntlet, Windows AMD64, median of 5 runs after warmup):

| Implementation | Binary Size | Compile Time | Encode | Decode | Fuzz | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 --target-cpu native`)** | **77.5 KB** | 1,652 ms | **6.56 ms (762.36 MB/s)** | 9.08 ms (550.44 MB/s) | **1006/1006** | 949 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 171.0 KB | 1,822 ms | 7.27 ms (688.05 MB/s) | **8.41 ms (594.21 MB/s)** | — | 400 | manual |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 183.5 KB | **1,095 ms** | 7.49 ms (667.52 MB/s) | 16.99 ms (294.29 MB/s) | — | 428 | 0 |

*Result:* **Fastest encode** (**+10.8%** vs C++20, **+14.2%** vs Rust), **1.87× faster decode** than safe Rust (within **8%** of manual/unchecked C++20), **2.21×–2.37× smaller binary**, and **genuinely 0 `unsafe` blocks** (enforced by compiler).

---

## Comprehensive Test Verification Scorecard

The Tamarin test suite validates syntax, type soundness, lifetime verification, affine destructive moves, closure invariants, concurrency safety, C ABI cross-compiler compliance, conditional compilation, multi-target lowering, language server protocols, graphics ecosystems, and package management via the unified cross-platform test harness (`python tests/run_all.py`):

| Test Suite | Scope & Category | Tests | Status |
| :--- | :--- | :--- | :--- |
| **`tamarin_tests`** | Unit Tests: Lexer, Parser, Sema (incl. `switch`, `unsafe`), IR, BCE (incl. dominator guard & symbolic loop), Codegen, Modules, Stdlib (`path`/`time`/`env`/`fs`/`process`/`fmt`/`net`/`bufio`/`collections`: `Vec`/`HashMap`/`HashSet`/`Deque`/`BinaryHeap`/`BitSet`/`BTreeMap`), Troop, `@cfg`, LSP, Fmt, MemorySafety, ConcurrencySoundness, IRLLVMSoundness, CompilerPerformance | **703 / 703** | **100% PASS** |
| **`test_rust_soundness.ps1`** | Rust-Level Memory Soundness: Borrowing, Mutation Aliasing, Dangling Ref Rejection | **16 / 16** | **100% PASS** |
| **`test_rust_dark_corners.ps1`** | Adversarial Borrowing: Circular References, Conditional Escaping, Field Splitting | **14 / 14** | **100% PASS** |
| **`test_boss_corners.ps1`** | Stress Gauntlet: Pointer Provenance, Lifetime Extension, Dynamic Scopes | **6 / 6** | **100% PASS** |
| **`test_move_semantics.ps1`** | Affine Semantics: Destructive Move, Drop Flags, Linear Container Soundness | **7 / 7** | **100% PASS** |
| **`test_closures.ps1`** | Stack-Allocated Closures: 16-byte Fat Pointers, Non-Escaping Captures | **5 / 5** | **100% PASS** |
| **`test_async_coroutines.ps1`** | Asynchronous Coroutines: Zero-Allocation Tasks, Suspension, Fibers | **10 / 10** | **100% PASS** |
| **`run_final_suite.ps1`** | Mega Suite: Dynamic/Static Runtime Linking, Clang C ABI Round-Trip, Bounds Traps | **7 / 7** | **100% PASS** |
| **`test_troop.ps1`** | Package Manager: `new`, `add`, `build`, `run`, `test`, `clean`, `troop.lock`, `check`, `tree`, `remove`, templates | **16 / 16** | **100% PASS** |
| **`@cfg & Multi-Target CLI`** | Conditional Compilation Directives & Cross-Target Object Lowering (Linux/macOS/Windows) | **5 / 5** | **100% PASS** |
| **`tamarin-bindgen`** | Adversarial C Header Translation: Enums, Structs, Pointers, Callbacks, Keywords | **132 / 132** | **100% PASS** |
| **`tamarin-lsp`** | LSP 3.17 Protocol & Lifecycle: Diagnostics, Hover, Definition, References, Completion | **44 / 44** | **100% PASS** |
| **`Graphics & Native Ecosystem`** | Raylib 5.5 2D/3D, SDL3 Platform & Multi-Backend `SDL_GPU` Pipeline E2E | **6 / 6** | **100% PASS** |
| **`Compat & ABI Freeze`** | Version Sync Check, `@c_layout`/`@export` + Header Freeze, Core `1.x` Language Freeze, `tamarin fmt` CLI, Zero-Unsafe Flagship Guard (11 files) | **5 / 5** | **100% PASS** |
| **Total Verified** | **Exhaustive Multi-Platform Verification Score (`python tests/run_all.py`)** | **976 / 976** | **100% PASS** |

---

## Documentation Index

- [Getting Started in 15 Minutes](docs/getting-started.md): Install prebuilt binaries, create a `troop` project, format with `tamarin fmt`, build, and debug with `-g`.
- [Migrating from C / C++](docs/migrating-from-cpp.md): Syntax mapping, borrows, `@layout(scan)`, `tamarin-bindgen`, and contextual keywords.
- [Migrating from Rust](docs/migrating-from-rust.md): Mapping ownership, `parallel for`, safe `float8` SIMD, `troop`, and `tamarin fmt`.
- [Language Reference](docs/language-reference.md): Grammar, types, `@layout(scan)`, SIMD vectors, enums, closures, and async.
- [Memory Safety & Concurrency](docs/memory-and-concurrency.md): Provenance sets, active borrows, destructive moves, affine loop injectivity, and regions.
- [Compiler Architecture](docs/compiler-architecture.md): Frontend, TIR intermediate representation, optimization passes, LLVM lowering, and Troop internals.
- [C ABI Interoperability](docs/c-abi-interop.md): `@c_layout`, `@export`, header generation (`--emit-header`), and `tamarin-bindgen` foreign function bindings.
- [Graphics & Native Ecosystem](docs/graphics.md): Raylib 5.5, SDL3 platform, modern multi-backend `SDL_GPU`, Troop project templates, and the interactive [2D Physics Sandbox](examples/physics_sandbox/) (up to `8,192` bodies, collision visualization, live thread scaling).
- [Language Server Protocol (`tamarin-lsp`)](docs/lsp.md): VS Code extension, Neovim, Helix configuration, and real-time editor intelligence.
- [Technical Roadmap](docs/roadmap.md): Version milestones from v0.16.0 through v1.1.x (and deferred v2.0 self-hosting).

---

## License

Tamarin is distributed under the [MIT License](LICENSE).
