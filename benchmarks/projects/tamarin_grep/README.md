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
| **Tamarin (`-O3 -I lib`)** | **82,432 B (80.5 KB)** | **949 ms** | 435 | **0 (safe)** |
| **Rust (`rustc -C opt-level=3 -C target-cpu=native`)** | 200,704 B (196.0 KB) | 380 ms | 270 | 0 |
| **C++20 (`clang++ -std=c++20 -O3 -march=native`)** | 323,584 B (316.0 KB) | 1,382 ms | 203 | manual / unchecked |

| Workload | Parity `(files, bytes, matches, line_sum)` | Tamarin | Clang C++20 | Rust |
| :--- | :---: | :---: | :---: | :---: |
| `src` (`isReference`, 10 reps) | `(27, 1810685, 205, 943589)` | 670.83 MB/s (`25.74 ms`) | **684.96 MB/s** (`25.21 ms`) | 513.20 MB/s (`33.65 ms`) |
| `src` (`-i provenance`, 5 reps) | `(27, 1810685, 375, 1474714)` | **651.31 MB/s** (`13.26 ms`) | 642.79 MB/s (`13.43 ms`) | 508.19 MB/s (`16.99 ms`) |
| `.` full repo (`isReference`, 5 reps) | `(497, 8876960, 226, 949973)` | **192.86 MB/s** (`219.48 ms`) | 183.28 MB/s (`230.95 ms`) | 141.54 MB/s (`299.05 ms`) |

**Key Takeaways (After `-O3` LLVM Inline/Unroll Heuristic Fix):**
- **Beats Clang C++20 on 2/3 workloads** (**+1.3%** on `-i provenance`, **+5.2%** on `.` 497 files) and within **2.1%** on `src` (`isReference`).
- **Beats safe Rust on all 3 workloads:** **+30.7%** on `src`, **+28.2%** on `-i provenance`, **+36.3%** on `.` (497 files).
- **2.43× smaller binary** than Rust (`80.5 KB` vs `196.0 KB`) and **3.93× smaller** than Clang C++20 (`316.0 KB`).
- **31% faster compile** than Clang C++20 (`949 ms` vs `1,382 ms`).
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
