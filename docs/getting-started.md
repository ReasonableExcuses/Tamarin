# Getting Started with Tamarin in 15 Minutes

This guide takes you from zero to a compiled, formatted, debuggable CLI app using Tamarin and `troop`.

---

## 1. Install Tamarin

### Prebuilt Release (Recommended)
**Linux (x86_64) / macOS (Apple Silicon arm64):**
```sh
curl -fsSL https://raw.githubusercontent.com/ReasonableExcuses/Tamarin/main/scripts/install.sh | sh
export PATH="$HOME/.tamarin/bin:$PATH"
```

> **ARM64 status:** Tamarin's LLVM backend supports AArch64 (including HFA C ABI lowering and `-mcpu=`), and **macOS arm64 (Apple Silicon)** is built and tested on every CI push. Linux arm64 and Windows arm64 are not yet packaged or CI-tested.

**Windows (PowerShell):**
```powershell
irm https://raw.githubusercontent.com/ReasonableExcuses/Tamarin/main/scripts/install.ps1 | iex
```

Verify installation:
```sh
tamarin --version
troop --version
```

> **Note:** Tamarin uses `clang` / LLVM for backend lowering and linking. Ensure `clang` is available on your `PATH`.

---

## 2. Create Your First Project

```sh
troop new wordstat --bin
cd wordstat
```

Replace `src/main.tmn` with a small CLI that reads a file, counts lines/bytes, and prints a summary:

```tamarin
import std.io;
import std.env;
import std.fs;
import std.fmt;

int main() {
    if (env::argc() < 2) {
        println("usage: wordstat <file>");
        return 1;
    }

    u8 pathBuf[512];
    int n = env::arg(1, pathBuf);
    if (n <= 0) {
        println("error: invalid path");
        return 1;
    }
    const char path[] = pathBuf[0..n];
    if (!fs::is_file(path)) {
        println("error: file not found");
        return 1;
    }

    long size = fs::metadata_size(path);
    fmt::println_str_int("bytes: {}", "", size);
    return 0;
}
```

---

## 3. Format, Check, Build, and Run

```sh
# Format your source code in place (4-space indent, comment-preserving)
tamarin fmt -w src/main.tmn

# Fast semantic + borrow/move check without linking
troop check

# Compile with -O3 native optimizations and run
troop run --release -- README.md
```

---

## 4. Debug With Source Lines (`-g`)

Compile standalone with debug metadata (DWARF on Linux/macOS, CodeView/PDB on Windows):

```sh
tamarin build -g -O0 -I path/to/lib src/main.tmn -o wordstat
```

Open `wordstat` in GDB, LLDB, or VS Code / WinDbg to set breakpoints directly on `.tmn` lines.

---

## 5. Next Steps

- [Migrating from C/C++](migrating-from-cpp.md)
- [Migrating from Rust](migrating-from-rust.md)
- [Language Reference](language-reference.md)
- [Memory Safety & Concurrency](memory-and-concurrency.md)
- [LSP & Editor Setup](lsp.md)
