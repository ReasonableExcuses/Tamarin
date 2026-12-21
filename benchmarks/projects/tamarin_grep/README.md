# tamarin-grep (`rg`-lite)

A zero-`unsafe`, bounds-checked recursive file-search CLI written in Tamarin, benchmarked head-to-head against equivalent **Clang C++20** and **safe Rust** implementations using the exact same Boyer-Moore-Horspool search algorithm and order-independent parity checksum.

## Features

- Iterative directory walking (skips `.git`, `build`, `node_modules`, `target`, `.vs`, `__pycache__`) via `std.fs::read_dir`, `is_dir`, `is_file`, and `metadata_size`.
- Binary file detection (NUL byte scan over first 1,024 bytes).
- Boyer-Moore-Horspool literal search with ASCII case-insensitive mode (`-i` / `--ignore-case`).
- Matching modes: `path:line:text`, `-c` / `--count`, `--bench`, `--reps N`.
- CLI argument parsing via `std.env::argc` / `std.env::arg`.
- Single reusable growable `ByteBuf` (RAII `~ByteBuf()`), **zero `unsafe` blocks**, 100% bounds-checked slice accesses.

## Reproducible Benchmark Results (Windows AMD64, 5 Runs, Warm Cache)

Run with `python benchmarks/projects/tamarin_grep/benchmark.py`:

| Implementation | Binary Size | Compile Time | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 -I lib`)** | **93,184 B (91.0 KB)** | **1,123 ms** | 397 | **0 (safe)** |
| **Rust (`rustc -C opt-level=3 -C target-cpu=native`)** | 200,704 B (196.0 KB) | 609 ms | 270 | 0 |
| **C++20 (`clang++ -std=c++20 -O3 -march=native`)** | 323,072 B (315.5 KB) | 1,585 ms | 202 | manual / unchecked |

| Workload | Parity `(files, bytes, matches, line_sum)` | Tamarin | Rust | Clang C++20 |
| :--- | :---: | :---: | :---: | :---: |
| `src` (`isReference`, 10 reps) | `(27, 1807196, 205, 943499)` | **465.06 MB/s** (`37.06 ms`) | 431.57 MB/s (`39.94 ms`) | 531.19 MB/s (`32.45 ms`) |
| `src` (`-i provenance`, 5 reps) | `(27, 1807196, 375, 1474714)` | **446.57 MB/s** (`19.30 ms`) | 444.30 MB/s (`19.40 ms`) | 537.17 MB/s (`16.04 ms`) |
| `.` full repo (`isReference`, 5 reps) | `(485, 8805733, 221, 949432)` | **132.39 MB/s** (`317.15 ms`) | 132.62 MB/s (`316.60 ms`) | 165.10 MB/s (`254.32 ms`) |

**Key Takeaways:**
- **2.15× smaller binary** than Rust (`91.0 KB` vs `196.0 KB`) and **3.47× smaller** than Clang C++20 (`315.5 KB`).
- **29% faster compile** than Clang C++20 (`1,123 ms` vs `1,585 ms`).
- **Matches/beats safe Rust** on all 3 workloads (+7.8% faster on `src` case-sensitive search, tied on the full 485-file repo) with **0 `unsafe` blocks** and exact parity.

## Build & Run

```powershell
# Run full parity benchmark (Tamarin vs Clang C++20 vs Rust)
python benchmarks\projects\tamarin_grep\benchmark.py

# Build standalone CLI
.\build\Release\tamarin.exe build -O3 -I lib benchmarks\projects\tamarin_grep\src\main.tmn -o tamarin-grep.exe
.\tamarin-grep.exe isReference src
.\tamarin-grep.exe provenance src -i -c
```
