# Tamarin 1.x Compatibility & ABI Freeze Suite

This directory locks down Tamarin's backward-compatibility guarantees for `1.x`:

- **`c_abi_freeze.tmn`**: Locks `@c_layout` struct alignment/field ordering, `@export` unmangled C99 symbol emission, and `--emit-header` compatibility.
- **`lang_freeze.tmn`**: Locks core language syntax and semantics:
  - Idiomatic C-style function declarations and control flow
  - Contextual keywords (`tag`, `span`, `min`, `max`) usable as identifiers
  - Slice/array `.len` and `.ptr` properties
  - Tagged `enum` + exhaustive `match`
  - `@layout(scan)` Structure-of-Arrays layouts
  - First-class `float8` SIMD and race-free `parallel for`
  - Affine `move(x)` semantics on resource containers
  - Spatial bounds checks and defined integer wrapping/trap contracts
- **`scripts/check_version_sync.py`**: Verifies that version strings match across `CMakeLists.txt`, `troop/include/troop/version.h`, `tests/run_all.py`, and `editors/vscode/package.json`.

These checks execute automatically in `python tests/run_all.py` under the `Compat & ABI Freeze` suite.
