# tamarin_v120

Non-particle ergonomics test app for the `v1.2.0` roadmap.

- **`src/main.tmn`** (passes `tamarin check --strict-ffi` and runs today): exercises `HashMap<int, int>`, `Vec<int>`, `std.json::JsonDocument`, `std.string::String`, nested tagged error enums + exhaustive `match`.
- **Phase B targets (not yet compiling — tracked in design note before editing `type_checker.cpp`):**
  - `Vec<Vec<T>>` (move-only generic elements inside `Vec::push`)
  - `swap(int&, int&)` (alias assumptions for distinct `&` params)
  - Disjoint array element mutable borrows (`&arr[0]`, `&arr[1]`)
  - `struct Holder { Vec<int> v; }; h.v.init();`
  - Full CFG Non-Lexical Lifetimes (`FP5_nll`)
  - `V1` (`return v.as_slice()` of local `Vec`), `V2` (mutating helper `grow(v)` while slice is live), and `JsonDocument` source-lifetime tracking
