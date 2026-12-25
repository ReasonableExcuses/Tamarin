# `tamarin_v120`

A small, messy non-particle ergonomics app exercising Tamarin `v1.2.0` features under `--strict-ffi` with zero `unsafe`:

- `Vec<Vec<int>>` with move-only `push(move(row))`, growth across reallocations, `get_ref()`, and recursive drop
- `swap_int(int&, int&)` across distinct struct fields (`b.left`, `b.right`) and disjoint constant array indices (`pair[0]`, `pair[1]`)
- Scoped struct-field `.init()` (`b.items.init()`) with automatic member destruction
- Loop-aware NLL (mutating `bonus` after last use of `*p`)
- `HashMap<int, int>` aggregation
- `JsonDocument` with source-lifetime provenance (`doc.release()` before `payload.release()`)
- Nested tagged error enums (`ParseOutcome` / `ParseErr`) with exhaustive `match`

Expected output: `tamarin_v120: sum=136` (exit code `0`).
