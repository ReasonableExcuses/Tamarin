# Tamarin Forward Plan (`fowardPlan.md`)

> A pragmatic, execution-first plan for taking Tamarin from **v0.18.5** to a battle-tested **v1.0.0** — prioritizing real-world proof, developer experience, and stdlib completeness over premature self-hosting or speculative language churn.
>
> **Status (2026-12-21):** Milestone A (`64b2cc6`) and Milestone B stdlib wave 1 (`std.path`, `std.time`, `std.env`, `std.fs` incl. `path_exists`/`create_dir_all`, `std.process`, `std.fmt`, contextual `tag`/`span`/`min`/`max`, `tamarinjq` benchmark at `478.84 MB/s` vs Python `116.31 MB/s`, cross-module symbol shadowing fix, expanded `kNoEscapeLibc`) are complete (**956/956** tests passing). Remaining Milestone B polish: `read_dir` and `metadata` (mtime) if needed by Milestone C's next rewrite.

---

## 1. Honest Current Snapshot

What Tamarin already has working today (as of `v0.18.5` on `main`):
- **Core compiler & safety model:** Lexer, parser, sema (`ProvenanceSet`, `ActiveBorrow`, affine `move(x)`, definite-init, `parallel for` data-race checks), TIR + optimizer, LLVM backend, `@cfg(...)` cross-platform compilation, and C header generation.
- **Cross-platform CI:** Windows (`windows-2025`), Linux (`ubuntu-24.04`), and macOS (`macos-15` arm64) wired in `.github/workflows/ci.yml` with `952/952` local Windows tests passing and recent CI portability fixes (`9e6499c`, `93fc1ce`, `86117ca`).
- **Tooling & ecosystem foundations:** `troop` package manager, `tamarin-lsp` (LSP 3.17) + VS Code extension (`editors/vscode/tamarin-vscode-0.18.5.vsix`), `tamarin-bindgen` (`libclang` C header bindings), Raylib 5.5, SDL3, and `SDL_GPU`.
- **Standard library (`lib/std/`, 11 files):** `algorithms.tmn`, `bits.tmn`, `file.tmn`, `io.tmn`, `json.tmn`, `math.tmn`, `mem.tmn`, `string.tmn`, `sync.tmn`, `collections/hash_map.tmn`, `collections/vec.tmn`.
- **Real app benchmarks (`benchmarks/projects/`):** `gui_test` (Raylib 5.5 calculator) and `raytracer_sdl3` (multi-threaded CPU raytracer).

Concrete gaps observed directly in the repository:
- **No source-level debug info (`-g`):** `src/main.cpp` and `src/backend/llvm_codegen.cpp` have no DWARF/CodeView (`llvm.dbg`) emission yet — users cannot step through `.tmn` lines in GDB, LLDB, WinDbg, or VS Code.
- **Thin systems stdlib:** No `std.os`, `std.env`, `std.process`, `std.time`, `std.path`, `std.fs` directory/metadata APIs, `std.net` (TCP/UDP/DNS), `StringBuilder` / formatting layer, `HashSet`, `Deque`, or sorted map.
- **Ergonomic friction points seen while writing real Tamarin code:**
  - Slice / `ArrayView` (`const u8[]`) does not expose `.len` or `.ptr` (member access fails).
  - High-collision reserved keywords (see `bindgen/src/c_parser.cpp`): `tag`, `type`, `span`, `min`, `max`, `in`, `let`, `mut`, `pub`, `Handle`, `Slab` — several of these (`tag`, `min`, `max`, `type`, `span`) collide constantly when porting C/C++/Rust code.
  - FFI buffer ergonomics: passing local stack byte buffers (e.g., `&buf[0]`) to known libc functions like `snprintf` triggers unchecked-escape errors without workarounds.
  - `import std.math;` exposes `math::PI` rather than `std.math::PI` (should either support full qualification or be documented and guided clearly by LSP diagnostics).
  - Remaining compiler build warnings on Clang `-Wall -Wextra` (`-Wmissing-field-initializers` in `include/tamarin/sema/types.h` and `src/ir/ir_builder.cpp`, `-Wsign-compare` in `src/sema/type_checker.cpp` and `src/ir/ir_builder.cpp`, unused `extractBorrowTarget`).
- **Premature roadmap goal:** `docs/roadmap.md` puts full self-hosting on the critical path to `v1.0.0`.

---

## 2. Core Strategic Recommendation

**Ship `v1.0.0` on the C++23 compiler. Defer self-hosting to `v2.0` (or an optional side-track).**

Why:
1. You already have a fast, tested C++23 compiler with broad coverage. Rewriting it in Tamarin now doubles maintenance cost and slows down every bugfix and stdlib addition.
2. What earns trust for a systems language isn't self-hosting — it's **real programs that compile fast, run fast, produce small binaries, have clean debuggable crashes, and are genuinely pleasant to write without fighting the compiler**.
3. Let **dogfooding** dictate what goes into `std` and what syntax gets polished, rather than guessing in a vacuum.

### What to Defer (Not Now)
- Full compiler self-hosting (`tamarin/src/`).
- Broad syntax redesigns or new paradigm features (macros, async streams, traits overhaul, borrow-checker redesign).
- Running a custom decentralized central registry from scratch (Git + local path + lockfiles + static mirror/index is plenty through `v1.0`).

---

## 3. Recommended Execution Order

### Milestone A — Debuggability & Quick-Win DX (`v0.19`)
*Goal: Make Tamarin pleasant to debug and port C/C++/Rust code into before writing bigger apps.*

1. **Add `-g` source-level debug info (highest pure-tooling ROI):**
   - Emit LLVM debug metadata (`!DICompileUnit`, `!DIFile`, `!DISubprogram`, `!DILocation`, `!DILocalVariable` / `llvm.dbg.declare` or modern debug records depending on Clang major version).
   - Emit DWARF on Linux/macOS and CodeView/PDB on Windows (`/DEBUG` / `-gcodeview` via `clang`).
   - Add a CI smoke test verifying a breakpoint/symbol exists in the compiled artifact on each OS.
2. **Fix the concrete ergonomics papercuts:**
   - Expose `.len` (and safe `.ptr` where allowed) on `ArrayView` / slices (`T[]`, `const T[]`).
   - Audit reserved keywords: demote unnecessary reserved words (`min`, `max`, `tag`, `span`, `type`, etc.) to **contextual keywords** wherever the grammar allows, and confirm `tamarin-bindgen` stays aligned.
   - Add verified no-escape contracts for standard non-escaping libc functions (e.g., `snprintf`, `memcpy`, `memmove`, `memset`, `strlen`, `strcmp`, `memcmp`) so safe code doesn't hit spurious FFI errors on local buffers.
   - Make `import std.math;` resolution rules unambiguous in diagnostics and `tamarin-lsp`.
3. **Repository & warning hygiene:**
   - Clean up Clang `-Wall -Wextra` warnings from CI (`types.h` `TypeContext` initializers, `ir_builder.cpp`, `type_checker.cpp`, `bindgen/src/c_parser.cpp`) so all 3 OSes build warning-clean.
   - Keep `CMakeLists.txt` version, `troop/include/troop/version.h`, `tests/run_all.py`, and VS Code extension version synchronized from one release checklist (or CMake-generated version).
   - Ensure compiled outputs (`examples/*.exe`, `examples/hello.ll`) are not left behind in source directories.

**Exit criteria:** You can step through a `.tmn` program line-by-line in a debugger on Windows/macOS/Linux, `const u8[]` has `.len`, CI builds cleanly with zero `types.h` warning spam, and `run_all.py` passes on all 3 OSes.

---

### Milestone B — First Flagship Rewrite & Stdlib Wave 1 (`v0.20`)
*Goal: Prove Tamarin beats or matches C/C++/Rust on a recognizable CLI/systems program — and build only the stdlib it genuinely needs.*

1. **Pick 1 recognizable CLI/systems rewrite (keep scope tight, 1–3k SLOC):**
   - Best options:
     - **`rg`-lite / fast file searcher** (walks directories, reads files/mmap, parallel search, prints line/column matches).
     - **SQLite-lite / LSM or B-tree KV store** (disk format, compaction, crash safety, benchmarks vs. C/Rust).
     - **Small bytecode VM / Lisp / Scheme / JSON query CLI (`jq`-lite)** (uses `std.json`, arena/`region` allocation, `enum` + `match`).
   - Run side-by-side against a clean C/C++20 and/or Rust implementation measuring:
     - Wall-clock runtime & peak RSS memory
     - Cold & incremental compile time
     - Stripped binary size
     - SLOC and count of `unsafe` blocks
2. **Build Stdlib Wave 1 driven by that port:**
   - `std.os` / `std.env`: `args()`, `getenv()`, `current_dir()`, `set_current_dir()`, `exit()`.
   - `std.path`: cross-platform join, normalize, extension, parent, filename.
   - `std.fs`: `exists()`, `is_file()`, `is_dir()`, `read_dir()`, `create_dir_all()`, `remove()`, `metadata()` (size, mtime), `rename()`.
   - `std.time`: monotonic `Instant` / `Duration`, `sleep_ms()`, wall clock timestamp.
   - `std.process`: run subprocess, capture stdout/stderr, exit code.
   - **Formatting & `StringBuilder`:** ergonomic `format(...)` / `println_fmt(...)` and growable UTF-8 string builder so printing stops being chained `print()` calls.
3. **Log every compiler/borrow-checker/codegen friction point** encountered during the rewrite as an issue, and fix the root causes rather than working around them.

**Exit criteria:** Published benchmark write-up + reproducible script in `benchmarks/projects/<name>/`, Stdlib Wave 1 tested on Windows/Linux/macOS.

---

### Milestone C — Concurrency & Real-Time Showcases + Stdlib Wave 2 (`v0.21`)
*Goal: Showcase Tamarin's two differentiators — `async`/`await` + `task_scope` networking and `@layout(scan)` SoA + `parallel for` + SIMD compute.*

1. **Rewrite #2 — Networked service (e.g., minimal HTTP/1.1 or Redis-compatible server):**
   - Requires **Stdlib Wave 2:**
     - `std.net`: cross-platform TCP listener/stream, UDP socket, DNS lookup (Winsock on Windows, POSIX sockets on Linux/macOS).
     - `std.collections`: `HashSet<T>`, `Deque<T>` (ring buffer), sorted map (`BTreeMap<K, V>` or equivalent), slice utilities.
     - Proper UTF-8 validation/iteration helpers in `std.string`.
   - Benchmark throughput (req/s), tail latency (p99), memory footprint, and code clarity against C++/Rust.
2. **Rewrite #3 — Data-oriented / real-time port:**
   - Extend your existing `raytracer_sdl3` or port a focused physics/ECS/voxel/retro-game kernel using `@layout(scan)` SoA, `parallel for`, SIMD, and Raylib/SDL3 bindings.
   - Highlight Tamarin's sweet spot: C-like simplicity + predictable memory layout + data-race freedom with zero `unsafe`.
3. **Optional community packages (keep `std` lean!):**
   - Ship `tamarin-imgui` (already noted in docs), `tamarin-sqlite`, `tamarin-http`, and `tamarin-rand`/`tamarin-crypto` as `troop` packages rather than bloating `lib/std/`.

**Exit criteria:** 3+ recognizable Tamarin ports with reproducible C/C++/Rust comparisons, `std.net` + core collections working cross-platform.

---

### Milestone D — Polish, Packaging & Stability Freeze (`v1.0.0` on C++)
*Goal: Make Tamarin effortless to install, learn, and depend on.*

1. **Language & ABI Freeze:**
   - Write down a formal spec for `@c_layout`, `@export`, `@layout(scan)`, slice ABI, integer overflow/bounds-trap semantics, and `std` APIs.
   - Add a `tests/compat/` regression suite that locks down backward compatibility for `1.x`.
   - Finish keyword cleanup *before* freezing (breaking keywords after `1.0` hurts).
2. **Diagnostics & Editor Polish:**
   - Upgrade compiler errors with clear spans, multi-line context, and actionable "did you mean..." / fix-it hints for borrow/move/FFI errors.
   - Verify `tamarin-lsp` works smoothly across real multi-file projects (the Milestone B/C ports), including jump-to-definition into `lib/std/`, rename symbol, and formatting (`tamarin fmt`).
   - Add a `tamarin fmt` formatter (small, high-impact win for community code consistency).
   - Publish the VS Code extension and prebuilt release tarballs/zips (Windows/Linux/macOS arm64 + x64) with a one-command installer script.
3. **Lightweight Package Distribution:**
   - Start with a Git-backed static JSON/TOML index + SHA-256 lockfile verification in `troop` before ever running a custom backend registry server.
4. **Targeted Documentation (replacing marketing prose with runnable guides):**
   - A short *Getting Started in 15 Minutes* tutorial built around a real CLI app.
   - A *C/C++ to Tamarin* and *Rust to Tamarin* migration guide covering `@layout(scan)`, `move(x)`, borrows, `extern "C"`, and `troop`.
5. **Release `v1.0.0`!**

---

### Future Track — Self-Hosting (`v2.0` / Side Project)
Once `v1.0.0` is frozen and stable:
1. Build a Tamarin lexer/parser/AST library (which is also useful for tooling, linters, and formatters in the ecosystem!).
2. Use it to replace pieces of the compiler incrementally only if it delivers clear benefits (dogfooding, contributor accessibility, or speed) — never as a blocker to shipping `1.0`.

---

## 4. What I Would Do *Next Week*

If picking a single concrete sprint right now:
1. **Confirm all 3 CI jobs (Windows, Linux, macOS) are green** after pushing `86117ca`.
2. **Implement `-g` debug info + `ArrayView.len` + contextual-keyword audit (`min`/`max`/`tag`/`span`).**
3. **Pick Rewrite #1** (I'd start with a `jq`-lite or `rg`-lite CLI — small enough to finish in a sprint, rich enough to stress `std.fs`, `std.os`, `std.string`, `format()`, `parallel for`, and real benchmarking vs. Rust/C).
4. **Capture every friction point** in a single tracking doc and fold the fixes into Milestone B.
