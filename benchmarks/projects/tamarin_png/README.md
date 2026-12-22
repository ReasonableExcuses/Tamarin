# `tamarin_png` — Zero-`unsafe` PNG + zlib/DEFLATE Codec Benchmark

A **zero-`unsafe`**, spec-compliant PNG and zlib/DEFLATE encoder & decoder written in Tamarin (`871` SLOC, zero external dependencies), benchmarked strictly apples-to-apples against equivalent **Clang C++20** and **safe Rust** implementations with full 64-bit FNV-1a parity and a **1,006-case malformed-input + fuzz gauntlet**.

## Implemented Spec Surface
- **PNG container:** 8-byte signature, `IHDR`, `IDAT`, `IEND`, IEEE 802.3 **CRC-32** validation on every chunk, overflow-safe `u64` dimension checks.
- **All 5 PNG scanline filters:** `None` (0), `Sub` (1), `Up` (2), `Average` (3), and `Paeth` (4) on decode; `Sub`/`Paeth` on encode.
- **zlib (RFC 1950):** `CMF`/`FLG`/`FCHECK` validation and chunked **Adler-32** checksum verification.
- **DEFLATE (RFC 1951):**
  - Decode supports **all 3 block types**: `BTYPE=00` (stored), `BTYPE=01` (fixed Huffman), and `BTYPE=10` (dynamic Huffman with code-length alphabet, RLE codes 16/17/18, and over-subscription rejection).
  - Encode uses hash-chain **LZ77 + fixed Huffman** (`39.2×` compression on the synthetic 512×512 RGBA test image: `1,048,576 B → 26,718 B`).
- **Malformed-input & fuzz gauntlet (`1,006/1,006`):** truncated header, bad signature, corrupt `IHDR` CRC, corrupt `IDAT` Adler-32/CRC, `0xFFFFFFFF × 0xFFFFFFFF` overflow dimensions, corrupt tail, and 1,000 deterministic pseudorandom streams.

## Results (Windows 11, AMD64, 512×512 RGBA × 5 reps, 5 runs after warmup)

Identical algorithm across all 3 implementations, exact bit-for-byte PNG output (`bytes=26718`, `fnv1a=0cbc849715d0bac3`):

| Implementation | Binary Size | Build Time | Encode | Decode | Fuzz | SLOC | `unsafe` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Tamarin (`-O3 --target-cpu native`)** | **73.5 KB** (`75,264 B`) | 1,325 ms | 7.19 ms (`695.48 MB/s`) | 16.39 ms (`305.02 MB/s`) | **1006/1006** | 871 | **0 (safe)** |
| **Safe Rust (`-C opt-level=3 -C target-cpu=native`)** | 184.0 KB (`188,416 B`) | **935 ms** | 6.19 ms (`807.59 MB/s`) | 14.96 ms (`334.26 MB/s`) | — | 384 | 0 |
| **Clang C++20 (`-O3 -march=native`)** | 172.0 KB (`176,128 B`) | 1,347 ms | **5.23 ms** (`956.06 MB/s`) | **12.37 ms** (`404.06 MB/s`) | — | 362 | manual |

### Honest Takeaways
- **Smallest binary:** **73.5 KB** — **2.50× smaller** than safe Rust and **2.34× smaller** than Clang C++20.
- **Fast compile:** Slightly faster than Clang C++20 (`1,325 ms` vs `1,347 ms`).
- **Within 9.5% of safe Rust on decode** (`16.39 ms` vs `14.96 ms`) and **16% on encode** (`7.19 ms` vs `6.19 ms`) with **zero `unsafe`**, before Phase 3.2 cross-block BCE optimizations (`filter_image_rgba`, `unfilter_image_rgba`, `inflate_codes`, and `zlib_deflate_fixed` currently retain `8` / `18` / `13` / `23` runtime bounds checks).
- **1,006/1,006** malformed-input and fuzz cases cleanly rejected with zero crashes or out-of-bounds reads.

## Run

```powershell
python benchmarks/projects/tamarin_png/benchmark.py
```
