#!/usr/bin/env python3
"""Extract and type-check Tamarin code snippets in site/*.html and docs/*.md."""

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


def wrap_if_needed(src: str) -> str:
    src = src.strip() + "\n"
    if "int main(" in src:
        return src
    if re.search(r"^\s*(?:float8|int|u\d+|i\d+|f\d+|bool|const)\s+[a-z_][a-zA-Z0-9_]*\s*=", src, re.M) and not re.search(
        r"^\s*(?:import|struct|enum|typedef|@|public\s|\w+\s+\w+\s*\()", src, re.M
    ):
        return "int main() {\n" + src + "return 0;\n}\n"
    return src + "\nint main() { return 0; }\n"


def check_snippet(tam: Path, lib_dir: Path, tmp: Path, label: str, tag: str, src: str) -> str | None:
    fp = tmp / f"{tag}.tmn"
    fp.write_text(wrap_if_needed(src), encoding="utf-8")
    res = subprocess.run(
        [str(tam), "check", "-I", str(lib_dir), str(fp)],
        capture_output=True,
        text=True,
        cwd=REPO_ROOT,
    )
    if res.returncode == 0:
        return None
    err = (res.stderr + "\n" + res.stdout).strip().splitlines()
    detail = next((l for l in err if "error:" in l), err[0] if err else "unknown error")
    return f"{label}: {detail}"


def main() -> int:
    tam = find_tamarin_bin()
    lib_dir = REPO_ROOT / "lib"
    site_dir = REPO_ROOT / "site"
    docs_dir = REPO_ROOT / "docs"

    html_pattern = re.compile(
        r'<pre><code([^>]*\blanguage-tamarin\b[^>]*)>([\s\S]*?)</code></pre>'
    )
    md_pattern = re.compile(
        r'(<!--\s*snippet:\s*fragment\s*-->\s*\r?\n)?```(?:tamarin|tam)[ \t]*\r?\n([\s\S]*?)```'
    )

    checked_site = 0
    skipped_site = 0
    checked_docs = 0
    skipped_docs = 0
    failures = []

    with tempfile.TemporaryDirectory(prefix="tamarin_doc_snippets_") as td:
        tmp = Path(td)
        for html_path in sorted(site_dir.glob("*.html")):
            html = html_path.read_text(encoding="utf-8")
            rel = html_path.relative_to(REPO_ROOT).as_posix()
            for idx, m in enumerate(html_pattern.finditer(html), start=1):
                attrs, raw = m.group(1), m.group(2)
                if 'data-snippet="fragment"' in attrs:
                    skipped_site += 1
                    continue
                checked_site += 1
                err = check_snippet(tam, lib_dir, tmp, f"{rel} (snippet #{idx})", f"site_{html_path.stem}_{idx}", unescape(raw))
                if err:
                    failures.append(err)

        for md_path in sorted(docs_dir.glob("*.md")):
            md = md_path.read_text(encoding="utf-8")
            rel = md_path.relative_to(REPO_ROOT).as_posix()
            for idx, m in enumerate(md_pattern.finditer(md), start=1):
                marker, raw = m.group(1), m.group(2)
                if marker:
                    skipped_docs += 1
                    continue
                checked_docs += 1
                err = check_snippet(tam, lib_dir, tmp, f"{rel} (snippet #{idx})", f"docs_{md_path.stem}_{idx}", raw)
                if err:
                    failures.append(err)

    if failures:
        print("[FAIL] Broken Tamarin code snippets found:")
        for f in failures:
            print(f"  {f}")
        return 1

    print(
        f"[PASS] Checked {checked_site} site snippets ({skipped_site} fragments skipped) "
        f"and {checked_docs} docs/*.md snippets ({skipped_docs} fragments skipped)."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
