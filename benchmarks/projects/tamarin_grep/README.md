# tamarin-grep (`rg`-lite)

A zero-`unsafe`, bounds-checked recursive file-search CLI written in Tamarin, benchmarked head-to-head against equivalent **Clang C++20** and **safe Rust** implementations using the exact same Boyer-Moore-Horspool search algorithm and order-independent parity checksum.

## Features

- Iterative directory walking (skips `.git`, `build`, `node_modules`, `target`, `.vs`, `__pycache__`) via `std.fs::read_dir`, `is_dir`, `is_file`, and `metadata_size`.
- Binary file detection (NUL byte scan over first 1,024 bytes).
- Boyer-Moore-Horspool literal search with ASCII case-insensitive mode (`-i` / `--ignore-case`).
- Matching modes: `path:line:text`, `-c` / `--count`, `--bench`, `--reps N`.
- CLI argument parsing via `std.env::argc` / `std.env::arg`.
- Single reusable growable `ByteBuf` (RAII `~ByteBuf()`), **zero `unsafe` blocks**, 100% bounds-checked slice accesses.

## Reproducible Benchmark Results (Windows AMD64, 5 Runs, Warm Cache, Strictly Apples-to-Apples)

Run with `python benchmarks/projects/tamarin_grep/benchmark.py` (all 3 implementations use Boyer-Moore-Horspool, reusable scratch buffers, and cached directory-entry file sizes):

| Implementation | Binary Size | Compile Time | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 -I lib`)** | **84,480 B (82.5 KB)** | 1,405 ms | 438 | **0 (safe)** |
| **Rust (`rustc -C opt-level=3 -C target-cpu=native`)** | 200,704 B (196.0 KB) | **818 ms** | 270 | 0 |
| **C++20 (`clang++ -std=c++20 -O3 -march=native`)** | 323,584 B (316.0 KB) | 2,321 ms | 203 | manual / unchecked |

| Workload | Parity `(files, bytes, matches, line_sum)` | Tamarin | Clang C++20 | Rust |
| :--- | :---: | :---: | :---: | :---: |
| `src` (`isReference`, 10 reps) | `(28, 1854393, 206, 964960)` | **380.90 MB/s** (`46.43 ms`) | 373.52 MB/s (`47.35 ms`) | 304.84 MB/s (`58.01 ms`) |
| `src` (`-i provenance`, 5 reps) | `(28, 1854393, 379, 1497542)` | 369.72 MB/s (`23.92 ms`) | **372.18 MB/s** (`23.76 ms`) | 292.66 MB/s (`30.21 ms`) |
| `.` full repo (`isReference`, 5 reps) | `(531, 9161934, 229, 971696)` | **109.67 MB/s** (`398.35 ms`) | 106.78 MB/s (`409.14 ms`) | 83.77 MB/s (`521.51 ms`) |

**Key Takeaways (Compiler-Enforced Zero-`unsafe`, `std.collections.vec` Storage):**
- **Beats Clang C++20 on 2/3 workloads** (`src` & `.` 531 files; within **0.7%** on `-i provenance`).
- **Beats safe Rust on all 3 workloads:** **+25.0%** on `src`, **+26.3%** on `-i provenance`, **+30.9%** on `.` (531 files).
- **2.38× smaller binary** than Rust (`82.5 KB` vs `196.0 KB`) and **3.83× smaller** than Clang C++20 (`316.0 KB`).
- **39% faster compile** than Clang C++20 (`1,405 ms` vs `2,321 ms`), with **genuinely 0 `unsafe` blocks**.
- Driven by real, permanent improvements: `std.fs::read_dir_typed` (reusing OS `WIN32_FIND_DATAA` / `directory_entry` metadata instead of redundant per-file stat syscalls), an explicit outer bounds proof in `horspool_find`, a branchless 256-byte `lowerTab` lookup table for `-i`, and removing hardcoded `-inline-threshold=2500` / `-unroll-threshold=800` overrides in `src/backend/llvm_codegen.cpp`.

## Build & Run

```powershell
# Run full parity benchmark (Tamarin vs Clang C++20 vs Rust)
python benchmarks\projects\tamarin_grep\benchmark.py

# Build standalone CLI
.\build\Release\tamarin.exe build -O3 -I lib benchmarks\projects\tamarin_grep\src\main.tmn -o tamarin-grep.exe
.\tamarin-grep.exe isReference src
.\tamarin-grep.exe provenance src -i -c
```
