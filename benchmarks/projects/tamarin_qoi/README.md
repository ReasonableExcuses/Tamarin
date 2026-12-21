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
| **Tamarin (`-O3 -I lib`)** | **50,688 B (49.5 KB)** | **636 ms** | 33.97 ms (**1,177.62 MB/s**) | **25.12 ms (1,592.58 MB/s)** | **1006/1006** | 368 | **0 (safe)** |
| **Rust (`-C opt-level=3 -C target-cpu=native`)** | 164,352 B (160.5 KB) | 268 ms | 36.48 ms (1,096.60 MB/s) | 26.50 ms (1,509.59 MB/s) | — | 192 | 0 |
| **Clang C++20 (`-O3 -march=native`)** | 152,064 B (148.5 KB) | 922 ms | **33.54 ms (1,192.61 MB/s)** | 31.31 ms (1,277.74 MB/s) | — | 164 | manual / unchecked |

*Key Takeaways:*
- **Fastest decode:** **1,592.58 MB/s** — **+5.5% faster than safe Rust** (`1,509.59 MB/s`) and **+24.6% faster than Clang C++20** (`1,277.74 MB/s`).
- **Encode:** **1,177.62 MB/s** — **+7.4% faster than safe Rust** (`1,096.60 MB/s`) and within **1.3%** of Clang C++20 (`1,192.61 MB/s`).
- **Smallest binary:** **49.5 KB** — **3.24× smaller than Rust** (`160.5 KB`) and **3.00× smaller than C++20** (`148.5 KB`).
- **31% faster compile** than Clang C++20 (`636 ms` vs `922 ms`), with **0 `unsafe` blocks**.
- *Compiler upgrade unlocked by this benchmark:* Removing hardcoded `-inline-threshold=2500`, `-unroll-threshold=800` (`-O3`) and `-inline-threshold=1000` (`-O2`) in `src/backend/llvm_codegen.cpp` eliminated I-cache/uop-cache bloat and sped up / shrank **all three** flagship benchmarks.

## Build & Run

```powershell
python benchmarks\projects\tamarin_qoi\benchmark.py
```
