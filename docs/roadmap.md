# Tamarin Technical Roadmap: Towards Version 1.0 GA

**Current Version:** 0.18.5 (v1.0.0 Feature-Complete — Ready for Release Candidate)  
**Target Milestone:** 1.0.0 General Availability  
**Document Classification:** Systems Engineering & Compiler Architecture Plan  

---

## 1. Strategic Direction

Tamarin **ships `v1.0.0` on its hardened C++23 compiler** — prioritizing real-world proof against C++20 and safe Rust, debuggability, complete standard library primitives, developer tooling, and frozen ABI/language compatibility. Full compiler self-hosting is explicitly deferred to **v2.0**.

### Platform Support Matrix
- **Tier 1 (Built & Verified on Every CI Push):** Windows (`x86_64`, MSVC), Linux (`x86_64`, Ubuntu 24.04), macOS (`arm64` Apple Silicon, macOS 15).
- **Future Packaging:** Linux `arm64` and Windows `arm64` (LLVM backend already supports AArch64 HFA / `-mcpu=`, but runners/archives are not yet enabled).

---

## 2. Completed Milestones

```text
  [ v0.16.0 ] ──────────► Cross-Platform Portability, @cfg, Multi-OS CI (Windows, Linux, macOS) [COMPLETED]
          │
          ▼
  [ v0.17.0 ] ──────────► Swiss Table HashMap, Zero-Alloc std.json, std.bits (440/440) [COMPLETED]
          │
          ▼
  [ v0.18.0 ] ──────────► tamarin-lsp (LSP 3.17), tamarin-bindgen, VS Code Ext (637/637) [COMPLETED]
          │
          ▼
  [ v0.18.5 ] ──────────► Raylib 5.5, SDL3 / SDL_GPU, Soundness Audit BUG-40..45 (856/856) [COMPLETED]
          │
          ▼
  [ Milestone A ] ──────► -g Debug Info (DWARF/CodeView), Slice .len/.ptr, No-Escape Libc [COMPLETED]
          │
          ▼
  [ Milestone B ] ──────► Contextual Keywords, std.path/time/env/fs/process/fmt, tamarinjq [COMPLETED]
          │
          ▼
  [ Milestone C ] ──────► std.net, std.bufio, fs_os/mmap, Collections Wave 1–2, Flagships [COMPLETED]
          │
          ▼
  [ Milestone D ] ──────► sizeof/defer/typedef/do-while/static/switch, tamarin fmt,
          │               tests/compat/, Release Workflow, Practical Guides [COMPLETED]
          ▼
  [ v1.0.0 GA ] ────────► v1.0.0-rc1 dry-run -> Version Sync -> Tag & Publish v1.0.0 [NEXT]
          │
          ▼
  [ v2.0 (Deferred) ] ──► Self-Hosting Compiler (Tamarin written in Tamarin)
```

---

## 3. Flagship Benchmark Proof (Zero `unsafe`, Verified Parity)

| Flagship | Workload | Tamarin Result | vs Clang C++20 | vs Safe Rust |
| :--- | :--- | :---: | :---: | :---: |
| **`tamarin_ecs_physics`** | 32,768 bodies × 2,000 steps (`float8` + `parallel for`) | **6.31 ms (10,392.5 M/s)**, **46.5 KB**, `339 ms` build | **2.76× faster**, 3.80× smaller | **2.29× faster**, 4.22× smaller |
| **`tamarin_qoi`** | 40 MB RGBA QOI encode/decode + **1,006/1,006** fuzz | **25.12 ms decode (1,592.6 MB/s)**, **49.5 KB**, `636 ms` build | **+24.6% decode**, 3.00× smaller | **+5.5% decode / +7.4% encode**, 3.24× smaller |
| **`tamarin_grep`** | Recursive Boyer-Moore-Horspool search (497-file repo) | **192.86 MB/s** repo, **651.31 MB/s** `-i`, **80.5 KB**, `949 ms` build | **+5.2% repo / +1.3% `-i`** (within 2.1% `src`) | **+28.2% to +36.3%** (3/3), 2.43× smaller |
| **`tamarin_kv`** | TCP loopback Redis-lite (`15,000` ops) | **66,588 ops/s (`15.02 µs/op`)** | — | 1.12× vs Python |
| **`tamarinjq`** | Zero-alloc JSON query (`5.65 MB`) | **478.84 MB/s (`11.26 ms`)**, **67.5 KB** | — | 4.12× vs Python `json.loads` |

*(See [benchmarks/README.md](../benchmarks/README.md) for full methodology and reproducibility scripts.)*

---

## 4. What Landed Across Milestones A–D

- **Debug & Formatting:** `-g` source-level debug info (DWARF / CodeView PDB), `tamarin fmt` (comment-preserving, idempotent, `--check`, `-w`, `--indent`).
- **Expected C/Systems Language Features:** `sizeof(Type)` / `sizeof(expr)`, `defer` (LIFO on exit/`return`/`break`/`continue`), `typedef` (top-level & block-local), `do { ... } while (cond);`, `static` internal linkage, safe non-fallthrough `switch`, contextual keywords (`tag`, `span`, `min`, `max`), slice `.len`/`.ptr`.
- **Standard Library:** `std.fs` (`read_dir_typed`, metadata, `sync_file`, `mmap_ro`), `std.bufio` (`BufReader`/`BufWriter`), `std.net` (TCP/UDP, non-blocking, `poll`), `std.path`, `std.time`, `std.env` (`cwd`/`set_cwd`/`argc`/`arg`), `std.process`, `std.fmt`, and `std.collections` (`Vec`, `HashMap`, `HashSet`, `Deque`, `BinaryHeap`, `MaxHeap`, `BitSet`, `BTreeMap`).
- **Compiler Optimization Wins:** Removed hardcoded LLVM `-inline-threshold=2500` / `-unroll-threshold=800` overrides (`src/backend/llvm_codegen.cpp`), fixed `@layout(scan)` SoA array capture in `parallel for`, fixed raw-pointer rvalue returns (`lowerReturn`), and eliminated cross-module `extern "C"` shadowing.
- **Release & Stability Infrastructure:** `tests/compat/` (`c_abi_freeze.tmn`, `lang_freeze.tmn`), `scripts/check_version_sync.py`, `.github/workflows/release.yml`, `scripts/install.sh` / `scripts/install.ps1`, and practical guides (`getting-started.md`, `migrating-from-cpp.md`, `migrating-from-rust.md`).

---

## 5. Remaining Steps to `v1.0.0 GA`

1. Tag `v1.0.0-rc1` to dry-run `.github/workflows/release.yml` (Linux `x86_64`, macOS `arm64`, Windows `x86_64` archives + SHA-256 checksums) and verify `install.sh` / `install.ps1`.
2. Bump synchronized versions from `0.18.5` → `1.0.0` across `CMakeLists.txt`, `troop/include/troop/version.h`, `tests/run_all.py`, and `editors/vscode/package.json`.
3. Tag & publish **`v1.0.0`**.

---

## 6. Deferred to `v2.0`
- Full compiler self-hosting (incremental Tamarin lexer/parser/compiler library).
- Linux `arm64` and Windows `arm64` CI runners & prebuilt release archives.
- Central package registry backend (Git + lockfiles + static index remain standard for `1.x`).
