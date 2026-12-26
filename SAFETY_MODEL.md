# Tamarin v1.2.0 Safety Model & Adversarial Soundness Audit

**Audited commit:** `c5bb0e11e23140e08858840793e7af15e2f79bfb` (`v1.2.0`)
**Compiler binary:** `Tamarin compiler version 1.2.0` (`x86_64-pc-windows-msvc`), Clang `23.1.5`
**Host limitations (honest):** WSL is **not** installed on this Windows host. All probes and grammar fuzzing ran as native Windows x86_64 `-O0` and `-O3` binaries **without** ASan/UBSan/LSan/TSan. Memory bugs that did not crash or change stdout/exit code (e.g., silent uncorrupted heap UAF or small races) may therefore be under-counted.

> **The Soundness Law:** Any program containing zero `unsafe`, zero `extern "C"`, and passing `tamarin check --strict-ffi -I lib` must never ICE/crash/hang, cause UAF, double-free, OOB, uninit read, raw null deref, leak, data race, or silent `-O0` vs `-O3` divergence.
>
> **Status after `v1.3.0` (`fab9dd1`, `26faac6`, `529ab85`):** **14 / 14 P0 soundness bugs from the `v1.2.0` audit are now CLOSED** structurally (`#6`, `#7`, `#9`, `#12`–`#14` in `v1.2.1`; `#1`–`#5`, `#8`, `#10`–`#11` in `v1.3.0`). `JsonDocument::parse_owned(move(str))` provides an owning borrow-free JSON API, and `Channel<T>` removes its `__builtin_memset` zeroed `buffer[0]` sentinel and supports owning payloads (`Channel<Vec<int>>`). Local expanded grammar fuzzing across **2,000 programs** (`seed=20261226` and `seed=771337`, 294 accepted) reports **0 ICEs, 0 crashes, 0 hangs, and 0 `-O0` vs `-O3` divergences**. Remaining `v2.0.0` Path B hardening items (breaking changes): banning safe `*T`/`null`, banning stored borrows in user structs outside `unsafe`, making `--strict-ffi` the default, gating `async`/`region`, and multi-level `o.inner.v.init()` (`5c`).

---

## 1. Current `v1.2.0` Safety Contract vs. Reality

| Class | Status in `v1.2.0` | Evidence / Exact Caveat |
| :--- | :--- | :--- |
| Fixed-array / slice spatial bounds | **Deterministic runtime trap** (with BCE when proven) | Negative const indices on fixed arrays (`&arr[-1]`, `4b`) rejected statically in `v1.2.1` (`3bec101`); dynamic OOB traps via `@__tamarin_bounds_error()`. |
| Integer divide-by-zero & `INT_MIN / -1` | **Deterministic runtime trap** | `7d` and `r3_div_by_zero_i32_min_neg1` both trap with `TAMARIN runtime error: arithmetic divide error` at `-O0` and `-O3`. |
| Shift-by-width (`1 << 32`) & signed overflow | **Defined / non-divergent in tested probes** | `7c` and `7e` matched at `-O0` and `-O3` (masking/two's complement). Needs formal spec + sanitizer check. |
| **`double`/`float` `NaN`/OOB → integer cast** | **FIXED in `v1.2.1` (`9ac3846`) — saturating** | Uses `@llvm.fptosi.sat` / `@llvm.fptoui.sat` (`NaN → 0`, OOB clamps to type min/max). `r3_nan_to_int_check`, `crash_0266.tmn`, `diverge_0067.tmn` match at `-O0`/`-O3`. |
| Literal `*null` & simple null `Load`/`Store` | **Deterministic runtime trap** | `*((int*)null)` rejected statically; direct null pointer `Load`/`Store` trapped in `v1.1.1`. |
| **Null deref via GEP (`p->b`, `p + 1`)** | **FIXED in `v1.2.1` (`9ac3846`) — deterministic trap** | Recursive `isProvenNonNull` + null checks before `GetFieldPtr` and non-slice `GetArrayElemPtr`. `r3_null_field_read`, `r3_null_field_write`, and `r3_null_ptr_arith_read` trap via `@__tamarin_null_error()` at `-O0`/`-O3`. |
| Integer-to-pointer laundering (`(int*)addr`) | **Guaranteed statically** | `7a`, `7b`, `r2_16`, `r2_17` rejected in safe mode. |
| Local stack reference return (direct, `match`, enum, identity helper) | **FIXED in `v1.3.0` (`fab9dd1`)** | `1g`, `r3_result_slice_escape`, `r2_11`–`r2_13`, and `struct View { const int& r; }` (Bug #5, `r3_return_struct_with_local_ref_via_method`) all rejected. |
| Stored-field borrows (`paramBorrowsStoredInThis` / `JsonDocument`) | **FIXED in `v1.3.0` (`fab9dd1`)** | Transitive fixed-point inference + `accumulate` borrow tracking + `move()` provenance propagation close Bugs #1–#4 (`1a`, `1b`, `1c`, `1e`, `r2_1`, `r2_2`). `JsonDocument::parse_owned(move(str))` returns cleanly with zero borrows. |
| `Vec::as_slice()` borrow tracking (`V1`/`V2`) | **FIXED in `v1.2.1`/`v1.3.0` (`3bec101`, `fab9dd1`)** | Direct `v.push()`/`v.release()`, field `h.v.push()` (`r2_19`), and indirect `h.hold(v.as_slice())` (`r2_2`) all rejected. |
| Aliasing & `swap(int&, int&)` disjointness | **FIXED in `v1.2.1`/`v1.3.0` (`3bec101`, `529ab85`)** | `&(*p)` (`2d`/`r2_3`), `s.bad_swap(s.x)` (`4e`), and transitive interprocedural `bounce(a, b)` (Bug #8, `4c`) all rejected. |
| Loop-aware NLL | **Best-effort — Bug #7 FIXED in `v1.2.1` (`3bec101`)** | `2a` passes; `2b`–`2e`, `2i`–`2m`, `r2_15` rejected. `&(*p)` pinned and traced to root `x` without breaking plain `*p` NLL expiry. |
| Affine `move()` & `Vec<Vec<T>>` drop flags | **Mostly sound in tested probes** | `3a`–`3g`, `3i` passed; `3b`, `3e`, `r2_14` rejected. Needs Linux ASan/LSan verification for `3a`/`3c`/`3f`/`3g`. |
| Scoped `h.v.init()` | **Best-effort (1-level; `5c` deferred)** | `5a`, `5b`, `5d`, `5e` rejected; `5f` safe. Nested `o.inner.v.init()` (`5c`) deferred to `v1.3`/`v2.0` (requires multi-level definite-init tracking). |
| `parallel for` data-race freedom | **FIXED in `v1.2.1`/`v1.3.0` (`3bec101`, `26faac6`)** | Non-reduction reads rejected; Pass 4.5 transitive fixed-point rejects helpers writing globals, calling unknown externs, writing non-disjoint slices, or reading written slices (Bugs #10–#11). Disjoint stride-`K` subslices (`tamarin_box2d`) stay allowed. |
| `Channel<T>` with owning `T` | **FIXED in `v1.3.0`** | Removed `__builtin_memset` and closed-empty `buffer[0]` sentinel; `Channel<Vec<int>>` works with `move()` and drops unconsumed slots on `release()`. |
| Closures capturing refs / slices | **Guaranteed statically in tested probes** | `r3_closure_captures_ref_then_mut` and `r3_closure_captures_slice_then_push` rejected. |
| `async` / `region` | **Experimental, enabled without flag** | `7g` compiles and runs in safe `--strict-ffi` mode with no experimental opt-in gate. |
| Raw `extern "C"` FFI | **Opt-in gated (`--strict-ffi`)** | Default mode allows plain `extern "C"` with scalars/`*T` without `unsafe`. 9/9 pure-std apps pass `--strict-ffi`; 3 GUI apps (`gui_test`: 59, `raytracer_sdl3`: 36, `physics_sandbox`: 133 errors) do not. |

---

## 2. Complete Trusted Computing Base (TCB)

### 2.1 Compiler Builtins (`src/sema/type_checker.cpp`)
- **`unsafe`-required builtins (7):** `__builtin_alloc` (`mem::alloc`), `__builtin_realloc` (`mem::realloc`), `__builtin_free` (`mem::free`), `__builtin_get_unchecked` (`mem::get_unchecked`), `__builtin_set_unchecked` (`mem::set_unchecked`), `__builtin_drop_at`, `__builtin_drop_slice`.
- **Safe memory builtins (bounds-checked):** `__builtin_memcpy` (`mem::copy`), `__builtin_memmove` (`mem::move`), `__builtin_memset` (`mem::set`).
- **Safe atomic builtins:** `__builtin_atomic_load`, `__builtin_atomic_store`, `__builtin_atomic_add`, `__builtin_atomic_sub`, `__builtin_atomic_cmpxchg`.
- **Safe scalar/SIMD/IO/hash builtins:** `ctz`/`__builtin_ctz`, `clz`/`__builtin_clz`, `popcount`/`popcnt`, `bitrev`/`bitreverse`, `bswap`, `__builtin_hash`/`hash`, `reduce_add`, `dot_product`, `sqrt`/`sqrtf`, `println`/`print`/`getInput`, `openFile`/`closeFile`/`readFile`/`writeFile`/`appendFile`/`fileExists`/`removeFile`/`fileRead`/`fileWrite`/`fileFlush`.

### 2.2 `kNoEscapeLibc` Allowlist (`src/sema/type_checker.cpp:24-39`)
Exempts 41 functions from unknown-`extern "C"` rejection (pointer-retention contract **only**; does **not** guard against shell execution, format-string UB, buffer-length lies, or file truncation):
`snprintf`, `vsnprintf`, `printf`, `puts`, `fputs`, `strlen`, `strnlen`, `strcmp`, `strncmp`, `memcmp`, `memset`, `fwrite`, `fread`, `fopen`, `fclose`, `fflush`, `remove`, `rename`, `popen`, `_popen`, `pclose`, `_pclose`, `system`, `access`, `_access`, `mkdir`, `_mkdir`, `tamarin_tcp_listen`, `tamarin_tcp_connect`, `tamarin_tcp_send`, `tamarin_tcp_recv`, `tamarin_udp_bind`, `tamarin_udp_send_to`, `tamarin_udp_recv_from`, `tamarin_fs_is_dir`, `tamarin_fs_is_file`, `tamarin_fs_file_size`, `tamarin_fs_mtime_sec`, `tamarin_fs_read_dir`, `tamarin_fs_read_dir_typed`, `tamarin_fs_sync`, `tamarin_fs_mmap_ro`, `tamarin_env_cwd`, `tamarin_env_set_cwd`, `tamarin_env_argv`, `atoi`, `atof`, `strtol`, `strtoul`, `strtoll`, `strtoull`, `strtod`.
*(Note: `sprintf`, `sscanf`, and `fprintf` were removed in `v1.1.1`.)*

### 2.3 `lib/std/` `unsafe` Surface (`scripts/check_zero_unsafe.py`: **149 blocks**, all with `// SAFETY:`)
Keyword occurrence counts per file (19 files):
`vec.tmn` (18), `math.tmn` (15), `bit_set.tmn` (14), `binary_heap.tmn` (13), `btree_map.tmn` (13), `deque.tmn` (12), `file.tmn` (10), `fs.tmn` (9), `net.tmn` (9), `string.tmn` (8), `json.tmn` (7), `sync.tmn` (7), `time.tmn` (6), `mem.tmn` (5), `env.tmn` (4), `hash_set.tmn` (3), `hash_map.tmn` (3), `process.tmn` (2), `algorithms.tmn` (1).

### 2.4 Safe-Looking APIs & Language Features with Hidden Hazards
- **`std.fs::mmap_ro` (`7f`):** Callable in safe `--strict-ffi` mode; returns a raw `*void` mapped file with no protection against concurrent external file truncation (SIGBUS) or forgotten `munmap`.
- **Plain `extern "C"` defaults:** Without `--strict-ffi`, any `extern "C"` taking scalars or `*T` is callable without `unsafe`.
- **Safe raw pointers `*T` & `null`:** Allowed in safe mode; GEP off `null` bypasses `@__tamarin_null_error()`.
- **`Channel::recv()` on closed empty channel:** Zero-initializes buffer and blocks owning `T` via `__builtin_memset`; returns zeroed sentinel for scalar `T` instead of `Option<T>`.
- **`async` & `region` (`7g`):** Accessible in safe mode with no experimental opt-in flag despite being labeled Experimental in docs.
- **Zero-length `__builtin_alloc<T>(0)`:** Fixed in `v1.2.0` (`cbf8b63`) to return `{ null, 0 }` without calling `malloc(0)`.

---

## 3. Confirmed Soundness Bugs (Parts 1 & 2)

### Summary of Confirmed Bugs

| # | Probe ID(s) | Severity | Class | Fix Type |
| :--- | :--- | :--- | :--- | :--- |
| 1 | `r2_1_return_doc_str_view_after_free`, `1e_return_local_jsondoc` | **P0** | Heap UAF + silent `-O0`/`-O3` divergence (`O0=0, O3=97`) | **Architectural** |
| 2 | `1b_indirect_store_via_local`, `r2_2_indirect_vec_reborrow_uaf` | **P0** | Stack & heap UAF bypassing `scanStored` | **Architectural** |
| 3 | `1c_store_via_helper_method` | **P0** | Stack UAF via helper method storing borrow | **Architectural** |
| 4 | `1a_cond_store_A_or_B` | **P0** | Aliasing mutation bypassing `scanStored` (conditional branch) | Local (Wait: symptom of #1–#3) |
| 5 | `r3_return_struct_with_local_ref_via_method` | **P0** | Dangling stack reference returned inside struct `{ const int& r; }` | **Architectural** |
| 6 | `r2_19_holder_as_slice_then_push` | **P0** | Heap UAF: `h.v.push()` bypasses `ActiveBorrow` on `FieldExpr` | Local patch |
| 7 | `2d_nll_addr_of_deref_reborrow`, `r2_3_double_reborrow_addr_deref_uaf` | **P0** | Aliasing/mutation while `&(*p)` borrow is live | Local patch |
| 8 | `4c_swap_via_overlapping_slice_params` | **P0** | Aliasing `&` params fed overlapping slice params across calls | **Architectural** |
| 9 | `4e_swap_this_field_and_alias_ref` | **P0** | `this.x` aliased by `&other` parameter in method call | Local patch |
| 10 | `r2_5_pfor_slice_alias_via_helper`, `r4_pfor_helper_reads_slice_written` | **P0** | Data race: `parallel for` helper writes shared slice | **Architectural** |
| 11 | `r2_22_pfor_write_global_var`, `r3_pfor_write_via_slice_of_global` | **P0** | Data race: `parallel for` helper mutates global scalar/array | **Architectural** |
| 12 | `r4_pfor_red_plus_non_atomic_read` | **P1/P0** | Data race / wrong reduction: direct read of reduction var in loop body | Local patch |
| 13 | `r3_null_field_read`, `r3_null_field_write`, `r3_null_ptr_arith_read` | **P0** | Raw `0xC0000005` segfault / timeout bypassing `@__tamarin_null_error()` | Local (or ban safe `*T`) |
| 14 | `r3_nan_to_int_check`, fuzzer `crash_0266.tmn`, `diverge_0067.tmn` | **P0** | LLVM `fptosi` UB on `NaN`: `O0=1` vs `O3=0x80000003`; `O0=41` vs `O3=0xcd493200` | Local patch (saturating/checked cast) |
| 15 | `4b_neg_oob_const_index_addr` | **P2** | Missed static OOB diagnostic on `&arr[-1]` (traps deterministically at runtime) | Local patch |
| 16 | `r2_8_holder_doc_release_order` | **P2** | False positive: `w.d.release()` on field does not clear `ActiveBorrow` | Local patch |
| 17 | `5c_nested_outer_inner_field_init` | **P2** | Ergonomic gap: `o.inner.v.init()` rejected (1-level only) | Local patch |
| 18 | `6f_channel_of_vec_send_recv_drop` | **P2** | Limitation: `Channel<Vec<int>>` rejected by `__builtin_memset` on owning `T` | Stdlib design |

### Minimal Repros & Root Causes (P0 Bugs)

#### Bug 1 — Returning local `JsonDocument` borrowing local `String` (`r2_1`, `1e`) — **P0 (LIVE UAF + `-O0 != -O3`)**
```tamarin
import std.json as json;
import std.string as str;
json::JsonDocument build_dangling() {
    str::String s;
    s.init_from("{\"msg\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}");
    json::JsonDocument doc;
    doc.init();
    doc.parse(s.view());
    return move(doc);
}
int main() {
    json::JsonDocument d = build_dangling();
    str::String spray;
    spray.init_from("BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB");
    int n = d.find_field(d.root(), "msg");
    if (n >= 0) { const char v[] = d.str_view(n); if (len(v) > 0) return (int)v[0]; }
    return 0;
}
```
- **Observed:** `tamarin check --strict-ffi` exits `0`. `-O0` exits **`0`**, `-O3` exits **`97` (`'a'`)** from freed heap memory.
- **Root cause:** `return move(doc);` drops `doc`'s `LocalStack("s")` provenance on `move()` / return escape check for owning record types.

#### Bug 2 & 3 — Indirect / helper-method `this.<field>` borrow stores (`1b`, `1c`, `r2_2`) — **P0 (UAF)**
```tamarin
struct Doc {
    const char source[];
    void attach(const char input[]) { const char tmp[] = input; this.source = tmp; }
    char first() const { return this.source[0]; }
};
int main() {
    Doc d;
    if (true) { char local[4] = {65, 66, 67, 68}; d.attach(local); }
    return (int)d.first(); // reads freed stack slot of `local` (65)
}
```
- **Observed:** `1b` passes (`run=65`), `1c` passes (`run=72`), `r2_2` passes (`run=42` after `realloc_vec(v); v.release();`).
- **Root cause:** `scanStored` in `src/sema/type_checker.cpp:480-529` only recognizes syntactic `this.<field> = <param>;` directly in the method body—not through locals (`tmp`), helper methods (`this.set_raw(input)`), or deeper dataflow.

#### Bug 4 — Conditional stored borrow (`1a`) — **P0**
```tamarin
struct Doc {
    const char source[];
    void pick(bool flag, const char a[], const char b[]) {
        if (flag) { this.source = a; } else { this.source = b; }
    }
    char first() const { return this.source[0]; }
};
int main() {
    char bufA[4] = {65, 66, 67, 68};
    char bufB[4] = {88, 89, 90, 87};
    Doc d;
    d.pick(true, bufA, bufB);
    bufA[0] = 33;
    return (int)d.first(); // 33 ('!')
}
```
- **Observed:** `CHECK_PASS`, `run=33`.
- **Root cause:** `checkMethodCall` / `scanStored` only handles `StmtKind::Expr` directly under `If`? Wait—`thenBlock` is a `BlockStmt` inside `IfStmt`, and `scanStored` failed to record both params or `d` didn't register borrows for both `a` and `b` via `registerBorrow(borrower, ...)` (which overwrites the previous entry for the same `borrower` `"d"` at line 2768!).

#### Bug 5 — Returning struct holding `const int&` to local (`r3_return_struct_with_local_ref_via_method`) — **P0 (Dangling ref)**
```tamarin
struct View { const int& r; };
View bad() { int x = 42; View v = { x }; return v; }
int main() { View v = bad(); return v.r; }
```
- **Observed:** `CHECK_PASS`, `O0=42`, `O3=42`.
- **Root cause:** Compound initializer `View v = { x };` does not tag `v` with `LocalStack("x")` provenance for `const int&` field `r`.

#### Bug 6 — `h.v.as_slice()` followed by `h.v.push()` (`r2_19`) — **FIXED in `v1.2.1` (`3bec101`)**
- *Previously P0 (Heap UAF); now rejected by `Sema.V121HolderFieldBorrowPush` and `bug6_r2_19_std`.*
```tamarin
import std.collections.vec as vec;
struct Holder { vec::Vec<int> v; };
int main() {
    Holder h; h.v.init(); h.v.push(1);
    int s[] = h.v.as_slice();
    for (int i = 0; i < 64; ++i) h.v.push(i);
    return s[0];
}
```
- **Observed:** `CHECK_PASS`, `run=1`.
- **Root cause:** `src/sema/type_checker.cpp:7486` only checks `ActiveBorrow` when `expr.object->kind == ExprKind::Identifier`, completely skipping `FieldExpr` (`h.v`).

#### Bug 7 — Reborrow through `&(*p)` (`2d`, `r2_3`) — **FIXED in `v1.2.1` (`3bec101`)**
- *Previously P0 (Aliasing violation); now rejected by `Sema.V121AddrOfDerefReborrow` and `bug7_2d`.*
```tamarin
int main() { int x = 1; int* p = &x; int* q = &(*p); x = 99; return *q; }
```
- **Observed:** `CHECK_PASS`, `run=99`.
- **Root cause:** `extractBorrowTargetImpl` / NLL pinning treats `q = &(*p)` differently from `q = p`, allowing `x = 99` before `*q` is read.

#### Bug 8 — `swap` fed overlapping slice parameters (`4c`) — **P0 (Aliasing violation)**
```tamarin
void swap_ref(int& a, int& b) { int t = a; a = b; b = t; }
void bounce(int x[], int y[]) { swap_ref(x[0], y[0]); }
int main() {
    int data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    int a[] = data[0..6]; int b[] = data[0..6];
    bounce(a, b);
    return data[0];
}
```
- **Observed:** `CHECK_PASS`, `run=1`.
- **Root cause:** `checkCallSiteBorrowSafety` assumes distinct slice parameters `x[]` and `y[]` have distinct base storage without interprocedural alias checking at call site `bounce(a, b)`.

#### Bug 9 — `this.x` aliased by `&other` param (`4e`) — **FIXED in `v1.2.1` (`3bec101`)**
- *Previously P0 (Aliasing violation); now rejected by `Sema.V121MethodThisAliasRef` and `bug9_4e`.*
```tamarin
struct S {
    int x;
    void bad_swap(int& other) { int t = this.x; this.x = other; other = t; }
};
int main() { S s = { 10 }; s.bad_swap(s.x); return s.x; }
```
- **Observed:** `CHECK_PASS`, `run=10`.
- **Root cause:** `checkMethodCall` passes `expr.args` to `checkCallSiteBorrowSafety` without including the implicit mutable `this` receiver in `callMutBorrows`.

#### Bug 10 & 11 — `parallel for` helper writing shared slice / global (`r2_5`, `r2_22`, `r3_pfor_write_via_slice_of_global`, `r4_pfor_helper_reads_slice_written`) — **P0 (Data races)**
```tamarin
int g_count = 0;
void bump_g() { g_count = g_count + 1; }
int main() {
    parallel for (int i = 0; i < 10000; ++i) { bump_g(); }
    return g_count;
}
```
- **Observed:** `r2_5`, `r2_22`, `r3_pfor_write_via_slice_of_global`, and `r4_pfor_helper_reads_slice_written` all pass `tamarin check --strict-ffi` with zero warnings or errors.
- **Root cause:** `parallel for` data-race checking is purely intraprocedural and does not summarize helper-function mutations of globals or slice parameters.

#### Bug 12 — Reduction variable read directly inside `parallel (reduction(+:total)) for` (`r4_pfor_red_plus_non_atomic_read`) — **FIXED in `v1.2.1` (`3bec101`)**
- *Previously P0/P1; now rejected by `Sema.V121ReductionVarRead` and `bug12_red_read`.*
- **Observed:** `PASS exit=48` (expected deterministic reduction, gets non-reduction value).
- **Root cause:** Reduction body checker does not reject arbitrary reads of `total` outside `total = total + expr`.

#### Bug 13 — Null deref via `GEP` (`r3_null_field_read`, `r3_null_field_write`, `r3_null_ptr_arith_read`) — **FIXED in `v1.2.1` (`9ac3846`)**
- *Previously P0 (Crash / hang); now traps deterministically via `@__tamarin_null_error()` at `-O0` and `-O3` (`CodeGen.V121NullGepTraps`).*
```tamarin
struct Pair { int a; int b; };
Pair* maybe_null() { return null; }
int main() { Pair* p = maybe_null(); return p->b; }
```
- **Observed:** `O0=0xC0000005`, `O3=0xC0000005` (raw access violation; `@__tamarin_null_error()` skipped). `p + 1` timed out at both `-O0` and `-O3`.
- **Root cause:** `src/backend/llvm_codegen.cpp:3531-3536` treats `GetFieldPtr` / `GetArrayElemPtr` as `knownNonNull = true` without verifying the base pointer was non-null.

#### Bug 14 — `NaN` to integer cast (`fptosi` UB) (`r3_nan_to_int_check`, fuzzer `crash_0266.tmn`, `diverge_0067.tmn`) — **FIXED in `v1.2.1` (`9ac3846`)**
- *Previously P0 (UB + `-O0 != -O3`); now emits `@llvm.fptosi.sat` / `@llvm.fptoui.sat` (`CodeGen.V121SaturatingFloatToIntCasts`).*
```tamarin
int main() {
    double z = 0.0;
    double nan = z / z;
    int i = (int)nan;
    return i == 0 ? 0 : 1;
}
```
- **Observed:** `O0=1`, `O3=0x80000003`. In the 1,000-program fuzzer: **42 divergences + 1 crash (`crash_0266.tmn`: `O0=41`, `O3=0xcd493200`)**.
- **Root cause:** Direct LLVM `fptosi` emission without `llvm.fptosi.sat` or NaN/range check.

---

## 4. Grammar Fuzzer Results (`scripts/fuzz_soundness.py`)

Run command:
```bash
python scripts/fuzz_soundness.py --count 1000 --seed 20261226
```
- **Generated:** `1,000` (zero `unsafe`, zero `extern "C"`)
- **Checker rejected:** `778`
- **Checker accepted (`--strict-ffi`):** `222`
- **Checker ICE / hang:** `0`
- **Build failed after accept:** `0`
- **Compiled both `-O0` and `-O3`:** `222`
- **Run OK (identical `-O0`/`-O3`):** `179`
- **Deterministic runtime trap:** `0`
- **Crash or hang:** **`1`** (`crash_0266.tmn`: `O0=41`, `O3=0xcd493200` — `fnan` `fptosi` UB)
- **`-O0` vs `-O3` divergence:** **`42`** (all **42/42** contained `fnan` `double -> int` cast: e.g., `diverge_0067.tmn`: `O0=55`, `O3=2`)
- **Sanitizer runs:** **`0`** (WSL unavailable on this Windows host; `--sanitize` flag is implemented for Linux/CI).

*(An earlier 600-program run with seed `20261225` predated the `parallel (reduction(...))` syntax fix and `nan_cast` generator: `600 generated, 111 accepted, 0 crashes, 0 divergences`.)*

### `v1.2.1` Post-Fix Re-Fuzz (Windows x86_64, `-O0` vs `-O3`)
- **Seed `20261226` (`--count 1000`):** `1,000` generated, `795` rejected, `205` accepted, **`205` run OK, `0` ICE/hang, `0` build fail, `0` crash/hang, `0` `-O0` vs `-O3` divergence** (down from `1` crash + `42` divergences on `v1.2.0`).
- **Seed `991337` (`--count 1000`, unseen):** `1,000` generated, `809` rejected, `191` accepted, **`191` run OK, `0` ICE/hang, `0` build fail, `0` crash/hang, `0` `-O0` vs `-O3` divergence**.
- **Linux ASan+UBSan+LSan:** Wired into `.github/workflows/sanitizers.yml` (`--sanitize --count 300 --seed 20261226`).

### `v1.3.0` Post-Fix Expanded Re-Fuzz (Windows x86_64, `-O0` vs `-O3`)
- **Seed `20261226` (`--count 1000`):** `1,000` generated, `851` rejected, `149` accepted, **`149` run OK, `0` ICE/hang, `0` build fail, `0` crash/hang, `0` `-O0` vs `-O3` divergence**.
- **Seed `771337` (`--count 1000`, unseen):** `1,000` generated, `855` rejected, `145` accepted, **`145` run OK, `0` ICE/hang, `0` build fail, `0` crash/hang, `0` `-O0` vs `-O3` divergence**.
- **Linux ASan+UBSan+LSan & TSan fuzzing:** Wired into `.github/workflows/sanitizers.yml` (`--sanitize --count 300 --seed 20261226` and `--tsan --count 200 --seed 20261227`).

### Remaining `v2.0.0` Path B Breaking Items
- Ban raw `*T` / `null` outside `unsafe`.
- Ban storing references/slices in user structs outside `unsafe` (prefer indices, `Handle<T>`, or owning types).
- Make `--strict-ffi` the default.
- Gate `async` / `region` behind an explicit opt-in flag until formally verified.
- Multi-level `o.inner.v.init()` (`5c`) deferred.

---

## 5. The Honest Architectural Fork: Path A vs. Path B

Every single architectural P0 bug above (#1, #2, #3, #4, #5, #8, #10, #11) exists for the same reason: **Tamarin currently allows arbitrary stored borrows, reference-containing structs, raw `*T`/`null`, and unannotated helper calls while trying to prove them safe with local syntactic heuristics.** That game is mathematically unwinnable.

### Path A — Rust-like Full Reference & Stored-Borrow System
- Keep arbitrary structs containing borrows (`JsonDocument`, `View { const int& r; }`), returning references/slices from functions, and aliasing parameters.
- **What it actually requires:** A real Polonius/borrowck-grade CFG constraint solver, explicit lifetime parameters (`<'a>`) on structs/functions/impls, effect annotations for `parallel for` helpers, and banning safe `*T`/`null`.
- **Cost & fit:** High complexity, breaks Tamarin's "no `'a` lifetime annotations / idiomatic C simplicity" wedge, and takes months before becoming fail-closed.

### Path B — Hylo-style Mutable Value Semantics (Recommended)
- Keep Tamarin's core wedge: **fast native C-syntax systems language, zero GC, zero `'a` annotations, `@layout(scan)` SoA, SIMD, `parallel for`, owned `Vec<Vec<T>>`, and C ABI.**
- Enforce strict fail-closed rules in safe mode:
  1. **No borrows stored in structs or returned from functions** (except explicitly scoped projections / indices / handles / owned `Vec` slices that cannot escape their owner or statement).
     - `JsonDocument` becomes purely index/handle-based (or owns its input buffer via `move(src)` or `copy`, eliminating Bugs #1–#4 forever!).
  2. **Strictly scoped `inout` (`&`) parameters** that cannot be captured, stored, or returned—only checked for exclusivity at the call site (including `this` receiver in `callMutBorrows` and interprocedural slice-alias rejection).
  3. **Pure / no-global-write effect requirement** on functions called inside `parallel for` (or explicit `@pure` / inferred transitive effect summary rejecting global & slice writes across calls—eliminating Bugs #10–#11 forever!).
  4. **Ban raw `*T` / `null` in safe code** (require `unsafe` for raw pointers; use `Option<T>` / `Handle<T>` / `T&` in safe code—eliminating Bug #13 forever!).
  5. **Make `--strict-ffi` the default** in safe mode (requiring `unsafe { ... }` at raw Raylib/SDL3 call sites instead of silently waiving safety).

### Recommended Ordered Roadmap
- **`v1.2.1` (Immediate non-breaking P0 patches):**
  1. Fix `fptosi` `NaN`/overflow UB using `llvm.fptosi.sat` (or deterministic trap) — kills **43/43 fuzzer hits** and Bug #14.
  2. Emit null check **before** `GetFieldPtr`/`GetArrayElemPtr` on non-proven pointers — kills Bug #13.
  3. Check `ActiveBorrow` on `FieldExpr` receivers (`h.v.push()`) — kills Bug #6.
  4. Include implicit `this` in `checkCallSiteBorrowSafety` — kills Bug #9.
  5. Track `&(*p)` as reborrow of `p` — kills Bug #7.
  6. Reject non-reduction reads of reduction var inside `parallel (reduction(...))` — kills Bug #12.
  7. Fix `w.d.release()` clearing field borrows (`r2_8`) and allow nested `o.inner.v.init()` (`5c`).
  8. Wire `scripts/fuzz_soundness.py --sanitize --count 300` into `.github/workflows/sanitizers.yml`.
- **`v1.3.0` (Transitive effect & provenance tightening, mostly non-breaking):**
  1. Transitive `parallel for` effect checker rejecting calls to helpers that mutate globals or write non-disjoint slice params (kills Bugs #10–#11).
  2. Reject returning structs containing `&`/`*T`/slice fields of locals (kills Bug #5) and reject `return move(doc)` when `doc` borrows a local (kills Bugs #1–#4).
  3. Reject calling methods that pass overlapping slice params to `swap`/mutating `&` callees without runtime check (kills Bug #8).
  4. Offer owning `JsonDocument::parse_owned(move(str))` and `Channel<T>` using `Option<T>` / slot-init flags instead of `__builtin_memset`.
- **`v2.0.0` (Breaking fail-closed safe mode — Path B):**
  1. Ban raw `*T` / `null` outside `unsafe`.
  2. Ban storing references/slices inside user structs outside `unsafe` (prefer indices, `Handle<T>`, or owned values).
  3. Make `--strict-ffi` the default (plain `extern "C"` requires `unsafe` unless audited no-escape/memory-safe).
  4. Gate `async`/`region` behind explicit opt-in until formally verified under TSan/ASan/LSan.
