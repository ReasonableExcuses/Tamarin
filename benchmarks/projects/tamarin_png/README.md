# `tamarin_png` — Zero-`unsafe` PNG + zlib/DEFLATE Codec Benchmark

A **zero-`unsafe`**, spec-compliant PNG and zlib/DEFLATE encoder & decoder written in Tamarin (`949` SLOC, zero external dependencies), benchmarked strictly apples-to-apples against equivalent **Clang C++20** and **safe Rust** implementations with full 64-bit FNV-1a parity, **CPython `zlib.decompress` + `binascii.crc32` cross-validation**, and a **1,006-case malformed-input + fuzz gauntlet**.

## Implemented Spec Surface
- **PNG container:** 8-byte signature, `IHDR`, `IDAT`, `IEND`, IEEE 802.3 **CRC-32** validation on every chunk, overflow-safe `u64` dimension checks.
- **All 5 PNG scanline filters:** `None` (0), `Sub` (1), `Up` (2), `Average` (3), and `Paeth` (4) on decode; `Sub`/`Paeth` on encode. Both encode and decode peel `x < 4` / `y == 0` boundaries and use the algebraic Paeth identity (`pa = b - c; pb = a - c; pc = pa + pb`), and decode carries 4 RGBA channels in registers identically across Tamarin, C++20, and Rust.
- **zlib (RFC 1950):** `CMF`/`FLG`/`FCHECK` validation and chunked **Adler-32** checksum verification.
- **DEFLATE (RFC 1951):**
  - Decode supports **all 3 block types**: `BTYPE=00` (stored), `BTYPE=01` (fixed Huffman), and `BTYPE=10` (dynamic Huffman with code-length alphabet, RLE codes 16/17/18, and over-subscription rejection).
  - Encode uses hash-chain **LZ77 + fixed Huffman** (`39.2×` compression on the synthetic 512×512 RGBA test image: `1,048,576 B → 26,718 B`).
- **Malformed-input & fuzz gauntlet (`1,006/1,006`):** truncated header, bad signature, corrupt `IHDR` CRC, corrupt `IDAT` Adler-32/CRC, `0xFFFFFFFF × 0xFFFFFFFF` overflow dimensions, corrupt tail, and 1,000 deterministic pseudorandom streams.

## Results (Windows 11, AMD64, 512×512 RGBA × 5 reps, median of 5 runs after warmup)

Identical algorithm across all 3 implementations, exact bit-for-byte PNG output (`bytes=26718`, `fnv1a=0cbc849715d0bac3`), cross-validated with CPython's C `zlib`:

| Implementation | Binary Size | Build Time | Encode | Decode | Fuzz | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 --target-cpu native`)** | **77.5 KB** (`79,360 B`) | 1,652 ms | **6.56 ms** (`762.36 MB/s`) | 9.08 ms (`550.44 MB/s`) | **1006/1006** | 949 | **0 (safe)** |
| **Clang C++20 (`-O3 -march=native`)** | 171.0 KB (`175,104 B`) | 1,822 ms | 7.27 ms (`688.05 MB/s`) | **8.41 ms** (`594.21 MB/s`) | — | 400 | manual |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 183.5 KB (`187,904 B`) | **1,095 ms** | 7.49 ms (`667.52 MB/s`) | 16.99 ms (`294.29 MB/s`) | — | 428 | 0 |

### What Closed the Gap (Compiler + Fair Parity)
- **Compiler upgrades (general, sound, zero `unsafe`):**
  1. `src/ir/opt/range_analysis.cpp`: propagated non-negative `IConst` values across widening casts (`0u64`/`1u64` in canonical `u64` loops) and enabled dynamic upper-bound loop induction variables (`k < n`).
  2. `src/ir/opt/bounds_check_elimination.cpp`: added dominator-based early-return guard propagation (including De Morgan `||` / `&&` chains), multi-store non-escaped alloca interval unions, and wrap-free symbolic `base + k < len(arr)` elimination.
  3. Surviving `@__tamarin_bounds_error` counts dropped across the board: `zlib_deflate_fixed` `23 → 7`, `inflate_codes` `13 → 2`, `huff_decode` `2 → 1`, `filter_image_rgba` `8 → 6` (zero inside the Paeth inner loop).
- **Identical algorithmic polish across all 3 baselines:**
  - 1-bit fast refill with local `BitReader` scalars in `huff_decode`.
  - Local `op` offset in `inflate_codes`.
  - 4-channel register carry on `Paeth` unfilter, `x < 4` peeling on `Paeth` filter, and the algebraic `pa = b - c; pb = a - c; pc = pa + pb` Paeth identity.

### Verified Takeaways
- **#1 Encode:** **6.56 ms (`762.36 MB/s`)** — beats both **Clang C++20** (`7.27 ms`) and **safe Rust** (`7.49 ms`).
- **Decode:** **9.08 ms (`550.44 MB/s`)** — **1.87× faster** than safe Rust (`16.99 ms`) and within **8%** of manual/unchecked Clang C++20 (`8.41 ms`).
- **Smallest binary:** **77.5 KB** — **2.37× smaller** than safe Rust and **2.21× smaller** than Clang C++20.
- **1,006/1,006** malformed-input/fuzz checks passed, plus full **CPython `zlib.decompress` + `binascii.crc32`** validation.

## Run

```powershell
python benchmarks/projects/tamarin_png/benchmark.py
```
