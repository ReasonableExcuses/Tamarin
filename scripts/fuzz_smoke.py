#!/usr/bin/env python3
"""Deterministic smoke fuzzer for `tamarin check` (lexer -> parser -> sema).

Verifies that malformed, truncated, deeply nested, and random inputs produce
clean diagnostics (exit code 0 or 1) without crashing, aborting, or hanging.
"""

import argparse
from pathlib import Path
import random
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parent.parent

SEED_SNIPPETS = [
    "int main() { return 0; }",
    "struct S<T> { T x; void init(T v) { this.x = v; } }; int main() { S<int> s; s.init(1); return s.x; }",
    "unsafe int f(int a[]) { return __builtin_get_unchecked<int>(a, 0); } int main() { int a[2] = {1,2}; unsafe { return f(a); } }",
    "int main() { int a[8]; parallel for (int i = 0; i < 8; ++i) { a[i] = i; } return a[0]; }",
    "async int work(int x) { return x + 1; } int main() { return await work(41); }",
    "enum E { A, B(int) }; int main() { E e = E::B(3); match (e) { E::A => 0, E::B(v) => v }; return 0; }",
    "int main() { int x = 1; defer { x = 2; } switch (x) { case 1: break; default: break; } return x; }",
    "typedef int MyInt; extern \"C\" { int puts(*const u8 s); } int main() { MyInt x = sizeof(MyInt); return x; }",
    "int main() { auto f = (int x) => x + 1; return f(4); }",
    "region Arena { int a[4] = {1,2,3,4}; } int main() { return 0; }",
]

TOKENS = [
    "int", "u8", "u64", "float", "float8", "bool", "void", "char", "auto",
    "struct", "enum", "class", "unsafe", "parallel", "for", "while", "do",
    "if", "else", "switch", "case", "default", "match", "defer", "region",
    "async", "await", "move", "return", "break", "continue", "extern",
    "typedef", "sizeof", "const", "static", "public", "private", "import",
    "__builtin_alloc", "__builtin_free", "__builtin_get_unchecked",
    "__builtin_set_unchecked", "__builtin_memcpy", "len", "null", "true",
    "{", "}", "(", ")", "[", "]", "<", ">", ";", ",", ".", "::", "=>",
    "=", "==", "!=", "+", "-", "*", "/", "&", "|", "^", "~", "!", "?", ":",
    "\"str\"", "\"\\u12\"", "0", "-1", "0xFFFFFFFFFFFFFFFF", "999999999999999999999999",
    "1.5f", "x", "T", "main", "this", "@cfg(target_os = \"linux\")", "@export", "@c_layout",
]


def default_tamarin_bin() -> Path:
    candidates = [
        REPO_ROOT / "build" / "Release" / "tamarin.exe",
        REPO_ROOT / "build" / "tamarin",
        REPO_ROOT / "build" / "Debug" / "tamarin.exe",
    ]
    for c in candidates:
        if c.exists():
            return c
    return candidates[0]


def make_case(rng: random.Random, idx: int) -> bytes:
    mode = idx % 5
    if mode == 0:
        # Mutate a valid snippet (truncate, duplicate slice, byte flip).
        s = rng.choice(SEED_SNIPPETS)
        data = bytearray(s.encode("utf-8"))
        for _ in range(rng.randint(1, 5)):
            if not data:
                break
            op = rng.randint(0, 3)
            pos = rng.randrange(len(data))
            if op == 0:
                data[pos] = rng.randint(0, 127)
            elif op == 1:
                del data[pos : pos + rng.randint(1, 6)]
            elif op == 2:
                chunk = data[pos : pos + rng.randint(1, 8)]
                data[pos:pos] = chunk
            else:
                data.insert(pos, rng.choice(b"{}[]()<>;:,\"'\\/*\x00\xff"))
        return bytes(data)
    if mode == 1:
        # Token soup.
        return " ".join(rng.choice(TOKENS) for _ in range(rng.randint(1, 45))).encode("utf-8")
    if mode == 2:
        # Deep nesting stress.
        depth = rng.randint(40, 260)
        opener, closer = rng.choice([("(", ")"), ("{", "}"), ("[", "]"), ("S<", ">")])
        payload = f"int main() {{ {opener * depth} 1 {closer * depth}; return 0; }}"
        return payload.encode("utf-8")
    if mode == 3:
        # String/comment/escape edge cases.
        pieces = ["/*", "//", "\"", "\\", "\\x", "\\u", "\n", "\r", "\0", "int main(){}"]
        return "".join(rng.choice(pieces) for _ in range(rng.randint(1, 30))).encode("latin-1", "ignore")
    # Pure random bytes.
    return rng.randbytes(rng.randint(1, 128))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--tamarin", type=Path, default=default_tamarin_bin())
    parser.add_argument("--iters", type=int, default=200)
    parser.add_argument("--seed", type=int, default=1337)
    parser.add_argument("--timeout", type=float, default=5.0)
    args = parser.parse_args()

    if not args.tamarin.exists():
        print(f"[FAIL] tamarin binary not found: {args.tamarin}")
        return 2

    rng = random.Random(args.seed)
    crashes = []
    timeouts = []

    with tempfile.TemporaryDirectory(prefix="tamarin_fuzz_") as tmp:
        fuzz_file = Path(tmp) / "case.tmn"
        for i in range(args.iters):
            data = make_case(rng, i)
            fuzz_file.write_bytes(data)
            try:
                res = subprocess.run(
                    [str(args.tamarin), "check", "-I", str(REPO_ROOT / "lib"), str(fuzz_file)],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    timeout=args.timeout,
                )
            except subprocess.TimeoutExpired:
                timeouts.append((i, data))
                print(f"[TIMEOUT] iter={i} len={len(data)} sample={data[:120]!r}")
                continue
            if res.returncode not in (0, 1):
                crashes.append((i, res.returncode, data, res.stderr[:300]))
                print(f"[CRASH] iter={i} rc={res.returncode} sample={data[:120]!r}")

    if crashes or timeouts:
        print(f"[FAIL] fuzz_smoke: {len(crashes)} crash(es), {len(timeouts)} timeout(s) out of {args.iters} cases.")
        return 1

    print(f"[PASS] fuzz_smoke: {args.iters}/{args.iters} adversarial cases handled cleanly (0 crashes, 0 hangs).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
