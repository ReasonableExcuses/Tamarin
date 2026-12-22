# tamarin_qoi

A zero-`unsafe`, bounds-checked, spec-compliant [QOI (Quite OK Image Format)](https://qoiformat.org/) encoder and decoder written in Tamarin, benchmarked head-to-head against equivalent **Clang C++20** and **safe Rust** implementations with full 64-bit FNV-1a parity verification and a **1,006-case malformed-input + pseudorandom fuzz gauntlet**.

## Features

- Full QOI wire format: 14-byte `qoif` header (big-endian width/height, channels, colorspace), `OP_INDEX`, `OP_DIFF`, `OP_LUMA`, `OP_RUN`, `OP_RGB`, `OP_RGBA`, and 8-byte end marker.
- Overflow-safe `u64` dimension validation (`width * height * channels`) and strict bounds checking across header, op stream, and pixel buffer.
- **1,006-case malformed-input + fuzz gauntlet** (truncated headers, bad magic, zero/overflow dimensions, bad channels/colorspace, truncated ops, invalid end markers, and 1,000 deterministic pseudorandom corrupted streams).
- Range-ordered decode dispatch (`b1 < 64` / `< 128` / `< 192`), `u8` arithmetic, and zero `unsafe` blocks.

## Reproducible Benchmark Results (Windows AMD64, 5 Runs After Warmup)

Run with `python benchmarks/projects/tamarin_qoi/benchmark.py` (1024×1024 RGBA × 10 reps = **40 MB** raw pixels, identical encoded output `bytes=2212597`, `fnv1a=a79b4118563e639b`):

| Implementation | Binary Size | Compile Time | Encode | Decode | Fuzz | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 -I lib`)** | **50,176 B (49.0 KB)** | 835 ms | **40.00 ms (1,000.10 MB/s)** | 39.01 ms (1,025.25 MB/s) | **1006/1006** | 340 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 152,064 B (148.5 KB) | 1,312 ms | 44.14 ms (906.25 MB/s) | 39.90 ms (1,002.59 MB/s) | — | 164 | manual / unchecked |
| **Rust (`-C opt-level=3 -C target-cpu=native`)** | 164,352 B (160.5 KB) | **781 ms** | 49.61 ms (806.34 MB/s) | **36.07 ms (1,109.04 MB/s)** | — | 192 | 0 |

*Key Takeaways (compiler-enforced zero-`unsafe`):*
- **Fastest encode:** **1,000.10 MB/s** — **+10.4% faster than Clang C++20** (`906.25 MB/s`) and **+24.0% faster than safe Rust** (`806.34 MB/s`).
- **Decode:** **1,025.25 MB/s** — **+2.3% faster than Clang C++20** (`1,002.59 MB/s`) and within **8%** of safe Rust (`1,109.04 MB/s`).
- **Smallest binary:** **49.0 KB** — **3.28× smaller than Rust** (`160.5 KB`) and **3.03× smaller than C++20** (`148.5 KB`).
- **1.57× faster compile** than Clang C++20 (`835 ms` vs `1,312 ms`), with **genuinely 0 `unsafe` blocks** (enforced by compiler).
- *Compiler upgrade unlocked by this benchmark:* Removing hardcoded `-inline-threshold=2500`, `-unroll-threshold=800` (`-O3`) and `-inline-threshold=1000` (`-O2`) in `src/backend/llvm_codegen.cpp` eliminated I-cache/uop-cache bloat and sped up / shrank **all three** flagship benchmarks.

## Build & Run

```powershell
python benchmarks\projects\tamarin_qoi\benchmark.py
```
