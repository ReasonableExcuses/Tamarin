#!/usr/bin/env python3
"""Reproducible benchmark: tamarin-grep vs Clang C++20 vs safe Rust."""

import os
import re
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
PROJ = Path(__file__).resolve().parent


def sloc(path: Path) -> int:
    lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
    return sum(1 for ln in lines if ln.strip() and not ln.strip().startswith("//"))


def unsafe_count(path: Path) -> int:
    txt = path.read_text(encoding="utf-8", errors="ignore")
    return len(re.findall(r"\bunsafe\b", txt))


def run_and_parse(cmd: list[str]) -> dict:
    t0 = time.perf_counter()
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, check=True)
    t1 = time.perf_counter()
    out = p.stdout.strip()
    kv = dict(re.findall(r"(\w+)=([0-9.]+)", out))
    return {
        "raw": out,
        "files": int(kv["files"]),
        "bytes": int(kv["bytes"]),
        "matches": int(kv["matches"]),
        "line_sum": int(kv["line_sum"]),
        "elapsed_ms": float(kv["elapsed_ms"]),
        "throughput_MBs": float(kv["throughput_MBs"]),
        "wall_ms": (t1 - t0) * 1000.0,
    }


def main() -> int:
    tamarin_exe = ROOT / "build" / "Release" / ("tamarin.exe" if os.name == "nt" else "tamarin")
    if not tamarin_exe.exists():
        tamarin_exe = ROOT / "build" / "tamarin"

    with tempfile.TemporaryDirectory(prefix="tamarin_grep_bench_") as tmp:
        tmp_dir = Path(tmp)
        ext = ".exe" if os.name == "nt" else ""
        tam_bin = tmp_dir / f"tamarin_grep{ext}"
        cpp_bin = tmp_dir / f"cpp20_grep{ext}"
        rs_bin = tmp_dir / f"rust_grep{ext}"

        tam_src = PROJ / "src" / "main.tmn"
        cpp_src = PROJ / "baselines" / "grep_cpp.cpp"
        rs_src = PROJ / "baselines" / "grep_rs.rs"

        builds = {}
        for name, cmd, out_bin in [
            ("tamarin", [str(tamarin_exe), "build", "-O3", "--target-cpu", "native", "-I", str(ROOT / "lib"), str(tam_src), "-o", str(tam_bin)], tam_bin),
            ("cpp20", ["clang++", "-std=c++20", "-O3", "-march=native", str(cpp_src), "-o", str(cpp_bin)], cpp_bin),
            ("rust", ["rustc", "-C", "opt-level=3", "-C", "target-cpu=native", str(rs_src), "-o", str(rs_bin)], rs_bin),
        ]:
            t0 = time.perf_counter()
            subprocess.run(cmd, cwd=ROOT, check=True)
            ms = (time.perf_counter() - t0) * 1000.0
            builds[name] = {"bin": out_bin, "build_ms": ms, "size": out_bin.stat().st_size}

        suites = [
            ("src (isReference, 10 reps)", ["isReference", "src", "--bench", "--reps", "10"]),
            ("src (-i provenance, 5 reps)", ["provenance", "src", "-i", "--bench", "--reps", "5"]),
            ("repo . (isReference, 5 reps)", ["isReference", ".", "--bench", "--reps", "5"]),
        ]

        # Warm OS page cache
        for name in ("tamarin", "cpp20", "rust"):
            run_and_parse([str(builds[name]["bin"]), "isReference", ".", "--bench", "--reps", "1"])

        print("=== BUILD & FOOTPRINT ===")
        meta = [
            ("tamarin", tam_src, "0 (safe)"),
            ("cpp20", cpp_src, "manual/unchecked"),
            ("rust", rs_src, str(unsafe_count(rs_src))),
        ]
        for name, src, u_label in meta:
            b = builds[name]
            print(f"{name:8s} size={b['size']:7d} B  build={b['build_ms']:6.0f} ms  sloc={sloc(src):3d}  unsafe={u_label}")

        for title, args in suites:
            print(f"\n=== {title} ===")
            ref = None
            for name in ("tamarin", "cpp20", "rust"):
                runs = [run_and_parse([str(builds[name]["bin"])] + args) for _ in range(5)]
                key = (runs[0]["files"], runs[0]["bytes"], runs[0]["matches"], runs[0]["line_sum"])
                if ref is None:
                    ref = key
                elif key != ref:
                    print(f"PARITY MISMATCH for {name}: {key} != {ref}", file=sys.stderr)
                    return 1
                med_ms = statistics.median(r["elapsed_ms"] for r in runs)
                med_mbs = statistics.median(r["throughput_MBs"] for r in runs)
                lo_ms = min(r["elapsed_ms"] for r in runs)
                hi_ms = max(r["elapsed_ms"] for r in runs)
                print(
                    f"{name:8s} median={med_ms:7.2f} ms ({lo_ms:.2f}-{hi_ms:.2f})  "
                    f"throughput={med_mbs:7.2f} MB/s  parity={key}"
                )

        # Edge-case safety checks: empty pattern exits 1, missing path exits 0 cleanly
        r_empty = subprocess.run([str(tam_bin)], cwd=ROOT, capture_output=True, text=True)
        assert r_empty.returncode == 1, f"expected exit 1 on empty args, got {r_empty.returncode}"
        r_miss = subprocess.run([str(tam_bin), "abc", "does_not_exist_xyz", "--bench"], cwd=ROOT, capture_output=True, text=True)
        assert r_miss.returncode == 0 and "files=0" in r_miss.stdout, f"unexpected missing-path result: {r_miss.stdout}"
        print("\n[PASS] Exact parity + CLI edge-case checks passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
