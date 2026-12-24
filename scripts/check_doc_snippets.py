#!/usr/bin/env python3
"""Extract and type-check Tamarin code snippets in site/ so published docs cannot rot."""

from html import unescape
from pathlib import Path
import re
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parent.parent


def find_tamarin_bin() -> Path:
    candidates = [
        REPO_ROOT / "build" / "Release" / "tamarin.exe",
        REPO_ROOT / "build" / "tamarin.exe",
        REPO_ROOT / "build" / "tamarin",
    ]
    for c in candidates:
        if c.exists():
            return c
    raise FileNotFoundError("Could not locate compiled tamarin binary under build/.")


def main() -> int:
    tam = find_tamarin_bin()
    lib_dir = REPO_ROOT / "lib"
    site_dir = REPO_ROOT / "site"

    pattern = re.compile(
        r'<pre><code([^>]*\blanguage-tamarin\b[^>]*)>([\s\S]*?)</code></pre>'
    )
    checked = 0
    skipped = 0
    failures = []

    with tempfile.TemporaryDirectory(prefix="tamarin_doc_snippets_") as td:
        tmp = Path(td)
        for html_path in sorted(site_dir.glob("*.html")):
            html = html_path.read_text(encoding="utf-8")
            for idx, m in enumerate(pattern.finditer(html), start=1):
                attrs, raw = m.group(1), m.group(2)
                if 'data-snippet="fragment"' in attrs:
                    skipped += 1
                    continue
                src = unescape(raw).strip() + "\n"
                if "int main(" not in src:
                    # Wrap bare statements (no top-level decl) or append stub main for decl-only snippets.
                    if re.search(r"^\s*(?:float8|int|u\d+|i\d+|f\d+|bool|const)\s+[a-z_][a-zA-Z0-9_]*\s*=", src, re.M) and not re.search(
                        r"^\s*(?:import|struct|enum|typedef|@|\w+\s+\w+\s*\()", src, re.M
                    ):
                        src = "int main() {\n" + src + "return 0;\n}\n"
                    else:
                        src = src + "\nint main() { return 0; }\n"
                fp = tmp / f"{html_path.stem}_{idx}.tmn"
                fp.write_text(src, encoding="utf-8")
                res = subprocess.run(
                    [str(tam), "check", "-I", str(lib_dir), str(fp)],
                    capture_output=True,
                    text=True,
                    cwd=REPO_ROOT,
                )
                checked += 1
                if res.returncode != 0:
                    err = (res.stderr + "\n" + res.stdout).strip().splitlines()
                    detail = next((l for l in err if "error:" in l), err[0] if err else "unknown error")
                    failures.append(f"{html_path.relative_to(REPO_ROOT).as_posix()} (snippet #{idx}): {detail}")

    if failures:
        print("[FAIL] Broken Tamarin code snippets found in site/:")
        for f in failures:
            print(f"  {f}")
        return 1

    print(f"[PASS] All {checked} site Tamarin snippets passed 'tamarin check' ({skipped} marked fragments skipped).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
