#!/usr/bin/env python3
"""Verify flagship apps and safe benchmarks contain zero unsafe or unchecked built-ins."""

from pathlib import Path
import re
import sys

REPO_ROOT = Path(__file__).resolve().parent.parent

# User-level flagship programs and safe benchmarks that must remain strictly zero-unsafe.
ZERO_UNSAFE_FILES = [
    "benchmarks/projects/gui_test/tamarin/src/main.tmn",
    "benchmarks/projects/raytracer_sdl3/tamarin/src/main.tmn",
    "benchmarks/projects/tamarinjq/src/main.tmn",
    "benchmarks/projects/tamarin_box2d/src/main.tmn",
    "benchmarks/projects/tamarin_ecs_physics/src/main.tmn",
    "benchmarks/projects/tamarin_grep/src/main.tmn",
    "benchmarks/projects/tamarin_kv/src/main.tmn",
    "benchmarks/projects/tamarin_png/src/main.tmn",
    "benchmarks/projects/tamarin_qoi/src/main.tmn",
    "benchmarks/projects/tamarin_v120/src/main.tmn",
    "benchmarks/stdlib_bench/sort_tamarin.tmn",
    "examples/physics_sandbox/src/main.tmn",
]

FORBIDDEN_RE = re.compile(
    r"\bunsafe\b"
    r"|__builtin_(?:alloc|realloc|free|get_unchecked|set_unchecked)\b"
    r"|mem::(?:alloc|realloc|free|get_unchecked|set_unchecked)\b"
    r"|\.(?:get_unchecked|set_unchecked|push_unchecked)\b"
)


def strip_comments_and_strings(source: str) -> str:
    """Remove line/block comments and string/char literals while preserving newlines."""
    out = []
    i = 0
    n = len(source)
    while i < n:
        ch = source[i]
        nxt = source[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and source[i] != "\n":
                i += 1
        elif ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (source[i] == "*" and source[i + 1] == "/"):
                if source[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
        elif ch in ('"', "'"):
            quote = ch
            out.append(" ")
            i += 1
            while i < n:
                if source[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if source[i] == "\n":
                    out.append("\n")
                if source[i] == quote:
                    i += 1
                    break
                i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def main() -> int:
    violations = []
    checked = 0
    for rel in ZERO_UNSAFE_FILES:
        path = REPO_ROOT / rel
        if not path.exists():
            violations.append(f"{rel}: missing file")
            continue
        checked += 1
        cleaned = strip_comments_and_strings(path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(cleaned.splitlines(), start=1):
            m = FORBIDDEN_RE.search(line)
            if m:
                violations.append(f"{rel}:{lineno}: forbidden '{m.group(0)}'")

    if violations:
        print("[FAIL] Zero-unsafe guard violations found:")
        for v in violations:
            print(f"  {v}")
        return 1

    # Also enforce that every unsafe block in lib/std/ carries an adjacent // SAFETY: comment.
    std_dir = REPO_ROOT / "lib" / "std"
    std_blocks = 0
    std_violations = []
    unsafe_block_re = re.compile(r"\bunsafe\s*(?:\{|fn\b|extern\b)")
    for path in sorted(p for p in std_dir.rglob("*") if p.is_file() and p.suffix in {".tmn", ".tam"}):
        lines = path.read_text(encoding="utf-8").splitlines()
        rel = path.relative_to(REPO_ROOT).as_posix()
        for idx, line in enumerate(lines):
            if not unsafe_block_re.search(line):
                continue
            std_blocks += 1
            window = "\n".join(lines[max(0, idx - 2):idx + 1])
            if "SAFETY:" not in window:
                std_violations.append(f"{rel}:{idx + 1}: unsafe block missing adjacent '// SAFETY:' invariant")

    if std_violations:
        print("[FAIL] Standard library unsafe blocks missing '// SAFETY:' comments:")
        for v in std_violations:
            print(f"  {v}")
        return 1

    print(
        f"[PASS] All {checked} flagship/safe files contain zero unsafe blocks or unchecked built-ins; "
        f"all {std_blocks} lib/std unsafe blocks document '// SAFETY:' invariants."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
