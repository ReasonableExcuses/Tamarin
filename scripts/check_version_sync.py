#!/usr/bin/env python3
"""Verify that Tamarin version strings stay synchronized across repo manifests."""

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]

CHECKS = [
    (ROOT / "CMakeLists.txt", r"project\(Tamarin\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)"),
    (ROOT / "troop/include/troop/version.h", r'#define\s+TROOP_VERSION_STRING\s+"([0-9]+\.[0-9]+\.[0-9]+)"'),
    (ROOT / "editors/vscode/package.json", r'"version"\s*:\s*"([0-9]+\.[0-9]+\.[0-9]+)"'),
    (ROOT / "tests/run_all.py", r"Verification Orchestrator \(v([0-9]+\.[0-9]+\.[0-9]+)\)"),
]


def main() -> int:
    versions: dict[str, str] = {}
    errors: list[str] = []
    for path, pattern in CHECKS:
        text = path.read_text(encoding="utf-8")
        m = re.search(pattern, text, flags=re.MULTILINE)
        if not m:
            errors.append(f"Pattern not found in {path.relative_to(ROOT)}: {pattern}")
            continue
        versions[str(path.relative_to(ROOT))] = m.group(1)

    if errors:
        for e in errors:
            print(f"[FAIL] {e}", file=sys.stderr)
        return 1

    unique = set(versions.values())
    if len(unique) != 1:
        print("[FAIL] Version mismatch detected:", file=sys.stderr)
        for k, v in versions.items():
            print(f"  {k}: {v}", file=sys.stderr)
        return 1

    ver = next(iter(unique))
    print(f"[PASS] All {len(versions)} manifests synchronized at version {ver}.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
