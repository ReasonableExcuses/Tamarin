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
| **Tamarin (`-O3 -I lib`)** | **95,744 B (93.5 KB)** | **1,885 ms** | 435 | **0 (safe)** |
| **Rust (`rustc -C opt-level=3 -C target-cpu=native`)** | 200,704 B (196.0 KB) | 814 ms | 270 | 0 |
| **C++20 (`clang++ -std=c++20 -O3 -march=native`)** | 323,584 B (316.0 KB) | 2,283 ms | 203 | manual / unchecked |

| Workload | Parity `(files, bytes, matches, line_sum)` | Tamarin | Clang C++20 | Rust |
| :--- | :---: | :---: | :---: | :---: |
| `src` (`isReference`, 10 reps) | `(27, 1810650, 205, 943499)` | **361.82 MB/s** (`47.72 ms`) | 345.46 MB/s (`49.98 ms`) | 295.01 MB/s (`58.53 ms`) |
| `src` (`-i provenance`, 5 reps) | `(27, 1810650, 375, 1474714)` | **352.80 MB/s** (`24.47 ms`) | 333.50 MB/s (`25.89 ms`) | 293.34 MB/s (`29.43 ms`) |
| `.` full repo (`isReference`, 5 reps) | `(486, 8818338, 226, 949881)` | **102.45 MB/s** (`410.43 ms`) | 96.89 MB/s (`434.00 ms`) | 75.04 MB/s (`560.37 ms`) |

**Key Takeaways (Clean Sweep — 3/3 Workloads):**
- **Faster than Clang C++20 on all 3 workloads:** **+4.7%** on `src`, **+5.8%** on `-i provenance`, **+5.7%** on `.` (486 files).
- **Faster than safe Rust on all 3 workloads:** **+22.6%** on `src`, **+20.3%** on `-i provenance`, **+36.5%** on `.` (486 files).
- **2.10× smaller binary** than Rust (`93.5 KB` vs `196.0 KB`) and **3.38× smaller** than Clang C++20 (`316.0 KB`).
- **17% faster compile** than Clang C++20 (`1,885 ms` vs `2,283 ms`).
- Driven by real, permanent improvements: `std.fs::read_dir_typed` (reusing OS `WIN32_FIND_DATAA` / `directory_entry` metadata instead of redundant per-file stat syscalls), an explicit outer bounds proof in `horspool_find`, and a branchless 256-byte `lowerTab` lookup table for `-i`.

## Build & Run

```powershell
# Run full parity benchmark (Tamarin vs Clang C++20 vs Rust)
python benchmarks\projects\tamarin_grep\benchmark.py

# Build standalone CLI
.\build\Release\tamarin.exe build -O3 -I lib benchmarks\projects\tamarin_grep\src\main.tmn -o tamarin-grep.exe
.\tamarin-grep.exe isReference src
.\tamarin-grep.exe provenance src -i -c
```
