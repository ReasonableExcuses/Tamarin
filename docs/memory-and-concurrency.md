# Tamarin Memory Safety and Concurrency Model

**Version:** 1.2.0  
**Classification:** Formal Semantic Safety Specification  

---

## 1. Overview and Design Invariants

Tamarin achieves memory safety and data-race freedom at compile time with **zero garbage collector** and **zero runtime reference counting**. It combines:
1. **Borrow & Provenance Verification** (`ProvenanceSet`, `ActiveBorrow`).
2. **Affine Destructive Moves, Drop Flags, and `defer` LIFO Cleanup**.
3. **Affine Injectivity Analysis** on `parallel for` loops.
4. **Spatial Bounds Checking** with automatic Bounds Check Elimination (BCE) and verified no-escape libc contracts.

---

## 2. Borrow Verification and Provenance Tracking

### 2.1 Pointer Provenance (`ProvenanceSet`)
Every reference (`T&` or `const T&`) is statically assigned a provenance set $P \subseteq \mathcal{R}$ over abstract memory roots (`StackSlots`, `HeapAllocations`, `RegionRoots`, `ParameterBases`):
- References derived from the same root share provenance and may alias.
- References derived from disjoint roots are proven non-aliasing ($P_1 \cap P_2 = \emptyset$).

### 2.2 The Active Borrow Invariant
At every program point in the CFG:
- **Multiple Readers:** Any number of immutable borrows (`const T&`) may coexist for root $r$.
- **Exclusive Writer:** A mutable borrow (`T&`) requires exclusivity — no other active borrow of root $r$ may coexist.

### 2.3 Non-Escaping Lifetime Rules
1. **Local Stack Reference Escape Prevention:** Returning a pointer/reference to a local stack variable — directly or via struct fields (`b.data`), array elements (`arr[0]`), or integer-to-pointer laundering — is rejected at compile time.
2. **Struct & Closure Containment:** Closures capturing local stack variables cannot escape their enclosing frame.
3. **Conservative Loop-Aware NLL:** Pure local pointer/reference/slice borrows expire after their last use within their declaration block; borrows that are unused, aliased/copied, address-taken, captured in closures/`defer`, owned by structs with destructors (e.g., `JsonDocument`), or declared in an outer frame relative to a loop remain pinned until `release()` or lexical scope exit.

---

## 3. Move Semantics, Drop Flags, and `defer`

### 3.1 Destructive Moves (`move(x)`)
Owning resources (`Vec<T>`, `String`, `HashMap<K, V>`, `BTreeMap<K, V>`, `File`, etc.) follow affine move semantics:
<!-- snippet: fragment -->
```tamarin
Vec<int> v1;
v1.init();
v1.push(42);

Vec<int> v2 = move(v1); // v1 is now consumed
// Compile error: use of moved variable 'v1'
```

### 3.2 Conditional Moves and Stack Drop Flags
When a resource is moved on only one branch, Tamarin synthesizes a 1-byte boolean drop flag (`i1`) on the stack frame, clearing it on move and checking it at scope exit. Unconditional moves eliminate the drop flag completely (zero runtime cost).

### 3.3 Nested Scopes, Loops, and `defer`
1. **Scope Isolation:** Variables moved inside nested blocks remain moved after the block exits.
2. **Loop Soundness:** Moving an outer variable inside a loop without reassigning it on the same iteration is rejected.
3. **`defer` LIFO Execution:** Deferred statements (`defer stmt;` / `defer { ... }`) share the exact same `IRBuilder::cleanupScopes_` stack as RAII destructors, guaranteeing strict LIFO execution on normal scope exit, early `return`, `break`, and `continue`.

---

## 4. Affine Injectivity and Data-Race Freedom

Inside `parallel for`, writes `A[f(i)]` must be proven injective ($f(i) = c_1 \cdot i + c_2$, $c_1 \ne 0$):
<!-- snippet: fragment -->
```tamarin
parallel for (int i = 0; i < N; i++) {
    output[i] = input[i] * 2; // Proven disjoint
}
```
- Non-injective writes (`arr[i & 3]`, `arr[i / 2]`), scatter writes (`arr[idx[i]] = i`), unsynchronized outer mutations, and helper-aliased mutations inside `parallel for` are rejected at compile time.
- Shared synchronization primitives live in `std.sync`: `Atomic<T>`, `SpinLock`, and lock-free bounded MPMC `Channel<T>`.
- Active worker threads for `parallel for` can be queried and tuned at runtime via `tamarin_concurrency_get_num_threads()`, `tamarin_concurrency_get_max_threads()`, and `tamarin_concurrency_set_num_threads(n)` (clamped to `[1, max]` without respawning OS threads; `1` executes inline on the calling thread).

---

## 5. Verified No-Escape FFI Contracts

Passing safe stack buffers to strictly non-escaping, non-aliasing libc and Tamarin runtime shims (`snprintf`, `memcpy`, `memmove`, `memset`, `strlen`, `memcmp`, `tamarin_fs_*`, `tamarin_tcp_*`, `tamarin_udp_*`, `tamarin_env_*`) is allowed via `isKnownNoEscapeLibcFn` in `src/sema/type_checker.cpp`. Arbitrary unchecked `extern "C"` functions still reject escaping safe stack pointers, references, and arrays.

*Current FFI boundary note:* FFI authors can opt into strict `unsafe` gating with `unsafe extern "C" { ... }`, `unsafe extern "C" Ret fn(...);`, or `extern "C" { unsafe Ret fn(...); }` — calls and function-pointer references to those declarations are rejected outside `unsafe { ... }`. Passing `--strict-ffi` enforces the same `unsafe` requirement on all non-allowlisted `extern "C"` calls and function-pointer references at compile time with zero runtime overhead. Unbounded/format-string libc calls (`sprintf`, `sscanf`, `fprintf`) are excluded from `kNoEscapeLibc`. Plain `extern "C"` functions that take only scalars or raw pointers (`*T` / `*const T`, e.g., Raylib/SDL3 bindings) remain callable without `unsafe` by default for `1.x` backwards compatibility while safe stack pointers/references/arrays remain blocked from escaping into unchecked externals.

---

## 6. Region Arenas (`region`)

Scoped page-backed bump arenas (`region Arena { ... }`) provide O(1) bump allocation and bulk page reclamation on scope exit, with escape checks preventing arena pointers from outliving the `region` block.

---

## 7. Explicit `unsafe` Safety Boundary

Low-level unchecked and manual-allocation primitives cannot be called in safe code and require an explicit `unsafe { ... }` block or `unsafe` function/method qualifier:
- Raw heap allocation/deallocation: `__builtin_alloc` (`mem::alloc`), `__builtin_realloc` (`mem::realloc`), `__builtin_free` (`mem::free`).
- Unchecked slice access: `__builtin_get_unchecked` (`mem::get_unchecked`, `Vec::get_unchecked`, `String::get_unchecked`), `__builtin_set_unchecked` (`mem::set_unchecked`, `Vec::push_unchecked`, `Vec::set_unchecked`, `String::set_unchecked`).
- Calling an `unsafe` function/method or referencing an `unsafe` function pointer.

Standard library containers (`Vec<T>`, `String`, `HashMap<K, V>`, `BTreeMap<K, V>`, `Deque<T>`, `BinaryHeap<T>`, `BitSet`, `Channel<T>`, `JsonDocument`) encapsulate narrow internal `unsafe` blocks while keeping their public APIs safe (including zero-initialized `Vec::init_filled` and `Vec::resize`).

Bounds-checked bulk memory operations (`__builtin_memcpy`, `__builtin_memmove`, `__builtin_memset`) remain **safe**. Inside `unsafe { ... }`, borrow checking, lifetime escape checks, definite initialization, and `parallel for` data-race restrictions remain **strictly enforced**; lambdas cannot smuggle an outer `unsafe` scope.
