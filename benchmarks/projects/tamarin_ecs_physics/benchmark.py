#!/usr/bin/env python3
"""Reproducible benchmark: tamarin_ecs_physics (SoA + parallel for) vs Clang C++20 vs safe Rust."""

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
    return len(re.findall(r"\bunsafe\b", path.read_text(encoding="utf-8", errors="ignore")))


def run_once(cmd: list[str]) -> dict:
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, check=True)
    out = p.stdout.strip()
    kv = dict(re.findall(r"(\w+)=([0-9.\-]+)", out))
    return {
        "raw": out,
        "bodies": int(kv["bodies"]),
        "steps": int(kv["steps"]),
        "sum_x": float(kv["sum_x"]),
        "sum_y": float(kv["sum_y"]),
        "elapsed_ms": float(kv["elapsed_ms"]),
        "mps": float(kv["mbody_steps_per_sec"]),
    }


def main() -> int:
    tamarin_exe = ROOT / "build" / "Release" / ("tamarin.exe" if os.name == "nt" else "tamarin")
    if not tamarin_exe.exists():
        tamarin_exe = ROOT / "build" / "tamarin"

    with tempfile.TemporaryDirectory(prefix="tamarin_ecs_bench_") as tmp:
        tmp_dir = Path(tmp)
        ext = ".exe" if os.name == "nt" else ""
        tam_bin = tmp_dir / f"tamarin_ecs{ext}"
        cpp_bin = tmp_dir / f"cpp20_ecs{ext}"
        rs_bin = tmp_dir / f"rust_ecs{ext}"

        tam_src = PROJ / "src" / "main.tmn"
        cpp_src = PROJ / "baselines" / "physics_cpp.cpp"
        rs_src = PROJ / "baselines" / "physics_rs.rs"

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

        print("=== BUILD & FOOTPRINT ===")
        for name, src, u in [("tamarin", tam_src, "0 (safe)"), ("cpp20", cpp_src, "manual/unchecked"), ("rust", rs_src, str(unsafe_count(rs_src)))]:
            b = builds[name]
            print(f"{name:8s} size={b['size']:7d} B  build={b['build_ms']:6.0f} ms  sloc={sloc(src):3d}  unsafe={u}")

        print("\n=== 32,768 BODIES x 2,000 STEPS (65.5M body-steps, 5 runs after warmup) ===")
        ref = None
        for name in ("tamarin", "cpp20", "rust"):
            run_once([str(builds[name]["bin"])])  # warmup
            runs = [run_once([str(builds[name]["bin"])]) for _ in range(5)]
            sx, sy = runs[0]["sum_x"], runs[0]["sum_y"]
            if ref is None:
                ref = (sx, sy)
            elif abs(sx - ref[0]) > 1e-1 or abs(sy - ref[1]) > 1e-1:
                print(f"PARITY MISMATCH for {name}: ({sx}, {sy}) != {ref}", file=sys.stderr)
                return 1
            med_ms = statistics.median(r["elapsed_ms"] for r in runs)
            med_mps = statistics.median(r["mps"] for r in runs)
            lo_ms = min(r["elapsed_ms"] for r in runs)
            hi_ms = max(r["elapsed_ms"] for r in runs)
            print(
                f"{name:8s} median={med_ms:6.2f} ms ({lo_ms:.2f}-{hi_ms:.2f})  "
                f"throughput={med_mps:8.2f} Mbody-steps/s  sum_x={sx:.3f} sum_y={sy:.3f}"
            )
        print("\n[PASS] Parity verified across Tamarin, Clang C++20, and Rust.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
